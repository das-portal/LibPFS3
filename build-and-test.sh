#!/bin/bash
# Builds and tests only. No system installation, emulator changes or user HDF input.
set -Eeuo pipefail
cd -- "$(dirname -- "$0")"
ROOT=$PWD
OUT=$(mktemp -d "$ROOT/diagnostics-0.20.0-dev1-gtk4-XXXXXX")
exec > >(tee "$OUT/session.log") 2>&1
finish() {
    status=$?
    trap - EXIT
    printf '%s\n' "$status" > "$OUT/exit-status.txt"
    python3 - "$OUT" <<'PY'
import pathlib,sys,zipfile
p=pathlib.Path(sys.argv[1])
with zipfile.ZipFile(str(p)+'.zip','w',zipfile.ZIP_DEFLATED) as z:
    for f in sorted(p.rglob('*')):
        if f.is_file(): z.write(f,p.name+'/'+str(f.relative_to(p)))
print('Diagnostic bundle:',str(p)+'.zip')
PY
    exit "$status"
}
trap finish EXIT
uname -srmo
cat /etc/os-release
command -v cc
cc --version | head -1
if ! pkg-config --exists fuse3; then
    echo 'Missing real libfuse3 development files. Install dependencies, then rerun:'
    echo 'sudo apt install build-essential pkgconf libfuse3-dev fuse3 python3'
    exit 2
fi
pkg-config --modversion fuse3
make clean
make -j"$(getconf _NPROCESSORS_ONLN)" all
make test-core | tee "$OUT/core-regression.log"
make safety-test | tee "$OUT/safety-regression.log"
make -C extras/pfs3check-0.15.0 test | tee "$OUT/independent-checker.log"
python3 tests/image_creation.py | tee "$OUT/image-creation.log"
python3 tests/legacy_writer_guard.py | tee "$OUT/legacy-writer-guard.log"
python3 tests/profile_operations.py | tee "$OUT/profile-operations.log"
make large-test | tee "$OUT/large-regression.log"
set +e
python3 tests/mounted_regression.py | tee "$OUT/mounted-regression.log"
mounted=${PIPESTATUS[0]}
set -e
if [ "$mounted" = 77 ]; then
    echo 'Mount test SKIPPED. This is NOT mounted-filesystem qualification.'
elif [ "$mounted" != 0 ]; then
    echo 'Mount test FAILED; no Debian package will be produced.'
    exit "$mounted"
fi
./scripts/build-deb.sh
sha256sum dist/*.deb | tee "$OUT/package-sha256.txt"
python3 - "$ROOT" "$OUT" <<'PY'
import hashlib,json,pathlib,sys
r=pathlib.Path(sys.argv[1]);o=pathlib.Path(sys.argv[2])
items={str(f.relative_to(r)):hashlib.sha256(f.read_bytes()).hexdigest() for base in ('src','tests','extras') for f in sorted((r/base).rglob('*')) if f.is_file() and f.suffix in ('.c','.h','.py','.sh')}
(o/'tested-source-sha256.json').write_text(json.dumps(items,indent=2)+'\n')
PY
printf '\nBuild and automated tests finished. Mount-test exit code: %s\n' "$mounted"
printf 'Nothing was installed. The locally-built package is in %s/dist.\n' "$ROOT"

