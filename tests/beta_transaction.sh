#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=${TMPDIR:-/dev/shm}/libpfs3-beta-transaction-$$
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
mkdir -p "$TMP"

python3 "$ROOT/tests/make_test_image.py" "$TMP/base.img" >/dev/null
cp "$TMP/base.img" "$TMP/work.img"
python3 - "$TMP" <<'PY'
from pathlib import Path
import sys
root = Path(sys.argv[1])
root.joinpath("host-a.bin").write_bytes(bytes((i * 37 + 11) & 0xff for i in range(180_000)))
root.joinpath("host-b.bin").write_bytes(bytes((i * 71 + 3) & 0xff for i in range(327_777)))
PY

before=$(sha256sum "$TMP/work.img" | awk '{print $1}')
"$ROOT/pfs3beta" put "$TMP/work.img" "$TMP/host-a.bin" IMPORT.BIN --raw
backup=$(find "$TMP/.libpfs3-backups" -type f -name 'work.img.*.bak' | sort | tail -n 1)
[ -n "$backup" ]
[ "$(sha256sum "$backup" | awk '{print $1}')" = "$before" ]
"$ROOT/pfs3tool" extract "$TMP/work.img" IMPORT.BIN "$TMP/extract-a.bin" --raw >/dev/null
cmp "$TMP/host-a.bin" "$TMP/extract-a.bin"

"$ROOT/pfs3beta" put "$TMP/work.img" "$TMP/host-b.bin" IMPORT.BIN --raw
"$ROOT/pfs3tool" extract "$TMP/work.img" IMPORT.BIN "$TMP/extract-b.bin" --raw >/dev/null
cmp "$TMP/host-b.bin" "$TMP/extract-b.bin"
"$ROOT/pfs3beta" rename "$TMP/work.img" IMPORT.BIN RENAMED.BIN --raw
"$ROOT/pfs3tool" extract "$TMP/work.img" RENAMED.BIN "$TMP/extract-c.bin" --raw >/dev/null
cmp "$TMP/host-b.bin" "$TMP/extract-c.bin"
"$ROOT/pfs3beta" delete "$TMP/work.img" RENAMED.BIN --raw
"$ROOT/pfs3beta" verify "$TMP/work.img" --raw
if "$ROOT/pfs3tool" ls "$TMP/work.img" / --raw | grep -q RENAMED.BIN; then
    echo "ERROR: deleted beta file remains present" >&2
    exit 1
fi

echo "Testing clean disk-full refusal..."
mkdir -p "$TMP/disk-full"
cp "$TMP/base.img" "$TMP/disk-full/work.img"
dd if=/dev/zero of="$TMP/too-large.bin" bs=1M count=2 status=none
full_hash=$(sha256sum "$TMP/disk-full/work.img" | awk '{print $1}')
if "$ROOT/pfs3beta" put "$TMP/disk-full/work.img" "$TMP/too-large.bin" HUGE.BIN --raw >/dev/null 2>&1; then
    echo "ERROR: disk-full transaction unexpectedly succeeded" >&2
    exit 1
fi
[ "$(sha256sum "$TMP/disk-full/work.img" | awk '{print $1}')" = "$full_hash" ]
"$ROOT/pfs3beta" verify "$TMP/disk-full/work.img" --raw >/dev/null
echo "PASS disk-full failure left original image unchanged"

echo "Testing cooperative image lock..."
mkdir -p "$TMP/locked"
cp "$TMP/base.img" "$TMP/locked/work.img"
python3 - "$TMP/locked/work.img" "$TMP/lock-ready" <<'PYLOCK' &
import fcntl, pathlib, sys, time
with open(sys.argv[1], 'rb') as image:
    fcntl.flock(image, fcntl.LOCK_EX)
    pathlib.Path(sys.argv[2]).touch()
    time.sleep(5)
PYLOCK
lock_pid=$!
while [ ! -e "$TMP/lock-ready" ]; do sleep 0.05; done
if "$ROOT/pfs3beta" put "$TMP/locked/work.img" "$TMP/host-a.bin" LOCKED.BIN --raw >/dev/null 2>&1; then
    kill "$lock_pid" 2>/dev/null || true
    wait "$lock_pid" 2>/dev/null || true
    echo "ERROR: cooperating lock was not honoured" >&2
    exit 1
fi
kill "$lock_pid" 2>/dev/null || true
wait "$lock_pid" 2>/dev/null || true
echo "PASS cooperating image lock refused a second writer"

echo "Testing pre-commit crash points..."
for point in after-copy after-verify after-backup; do
    dir="$TMP/crash-$point"
    mkdir -p "$dir"
    cp "$TMP/base.img" "$dir/work.img"
    hash=$(sha256sum "$dir/work.img" | awk '{print $1}')
    set +e
    PFS3_BETA_CRASH_POINT=$point "$ROOT/pfs3beta" put \
        "$dir/work.img" "$TMP/host-a.bin" CRASH.BIN --raw >/dev/null 2>&1
    status=$?
    set -e
    [ "$status" -ne 0 ]
    [ "$(sha256sum "$dir/work.img" | awk '{print $1}')" = "$hash" ]
    "$ROOT/pfs3beta" verify "$dir/work.img" --raw >/dev/null
    echo "PASS crash point $point left original image unchanged"
done

echo "PASS: transactional writes, backup, refusal and pre-commit crash tests"
