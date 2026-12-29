#!/usr/bin/env python3
"""Regression and corruption-detection tests for pfs3check."""

from __future__ import annotations

import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
CHECKER = Path(os.environ.get("PFS3CHECK", ROOT / "build" / "pfs3check"))
MAKE_FIXTURE = HERE / "make_fixture.py"
FS_BLOCK = 512


def run(*args: str, expected: int) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        [str(CHECKER), *args], text=True, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, check=False
    )
    if result.returncode != expected:
        raise AssertionError(
            f"expected exit {expected}, got {result.returncode}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    return result


def mutate(source: Path, target: Path, offset: int, value: bytes) -> None:
    shutil.copyfile(source, target)
    with target.open("r+b") as stream:
        stream.seek(offset)
        stream.write(value)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_large_volume(work: Path) -> None:
    """Sparse 512/4096 RDB with one 4 GiB + 1 file and no free data."""
    from make_fixture import checksum, entry

    image = work / "large.hdf"
    count = (1 << 20) + 1
    total = count + 66
    env = (16, 128, 0, 1, 8, 8, 2, 0, 0, 1, total, 0, 0, 0, 0, 0, 0x50465303)
    with image.open("w+b") as f:
        f.truncate((total + 1) * 4096)

        def write(block: int, offset: int, fmt: str, *values: object) -> None:
            f.seek((block + 1) * 4096 + offset)
            f.write(struct.pack(">" + fmt, *values))

        disk = bytearray(512)
        struct.pack_into(">4s12xI8xI", disk, 0, b"RDSK", 512, 1)
        checksum(disk)
        part = bytearray(512)
        struct.pack_into(">4s12xI", part, 0, b"PART", 0xffffffff)
        struct.pack_into(">17I", part, 128, *env)
        checksum(part)
        f.write(disk + part)
        write(0, 0, "I", 0x50465301)
        write(2, 0, "II", 0x50465302, 0x18b7)
        write(2, 52, "IIIHH", 65, 2, 24, 4096, 1)
        write(2, 84, "II4xI", total * 8, 3, 8)
        write(2, 512, "2s10xQ", b"BM", 0xffffff)
        write(3, 0, "2s62xI", b"EX", 4)
        write(3, 272, "17I", *env)
        write(4, 0, "2s10xI", b"SB", 5)
        write(5, 0, "2s10xI", b"IB", 6)
        write(6, 0, "2s74x6I", b"AB", 1, 7, 0, count, 66, 0)
        write(7, 0, "2s10xI", b"DB", 5)
        record = bytearray(entry("big", -3, 6, 1))
        record[0] += 6
        write(7, 20, f"{len(record)}s3H", record, 1, 23, 0x404)
        write(8, 0, "2s10x33I", b"MI", *range(9, 42))
        for i in range(33):
            write(9+i, 0, "2s6xI", b"BM", i)
        f.flush()
        assert "4294967297 bytes" in run("--metadata-only", str(image), expected=0).stdout
        for block, offset, fmt, value, original in (
            (7, 20 + len(record), "H", 0, 1),          # lost high word
            (7, 24 + len(record), "H", 0x407, 0x404),  # truncated fields
            (2, 84, "I", total, total * 8),            # wrong sector count
            (3, 288, "I", 1, 8),                       # saved geometry mismatch
        ):
            write(block, offset, fmt, value)
            f.flush()
            run("--metadata-only", str(image), expected=1)
            write(block, offset, fmt, original)


def main() -> None:
    if not CHECKER.exists():
        raise SystemExit("build/pfs3check is missing; run make first")
    temp_parent = ROOT / "build"
    temp_parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pfs3check-", dir=temp_parent) as temporary:
        work = Path(temporary)
        check_large_volume(work)
        raw = work / "clean.raw"
        rdb = work / "clean.hdf"
        superindex = work / "superindex.raw"
        subprocess.run([sys.executable, str(MAKE_FIXTURE), str(raw)], check=True)
        subprocess.run([sys.executable, str(MAKE_FIXTURE), "--rdb", str(rdb)], check=True)
        subprocess.run(
            [sys.executable, str(MAKE_FIXTURE), "--superindex", str(superindex)],
            check=True,
        )

        before = sha256(raw)
        clean = run("--raw", str(raw), expected=0)
        assert "RESULT: CLEAN" in clean.stdout
        assert sha256(raw) == before, "checker modified the input image"
        run("--raw", "--metadata-only", str(raw), expected=0)
        run(str(rdb), expected=0)
        run("--partition", "1", str(rdb), expected=0)
        run("--partition-name", "DH0", str(rdb), expected=0)
        run("--raw", str(superindex), expected=0)

        bad = work / "bad-free-count.raw"
        mutate(raw, bad, 2 * FS_BLOCK + 68, struct.pack(">I", 16256))
        assert "data-free count" in run("--raw", str(bad), expected=1).stderr

        bad = work / "reachable-data-free.raw"
        mutate(raw, bad, 6 * FS_BLOCK + 12, struct.pack(">I", 0xFFFFFFFF))
        assert "referenced data block" in run("--raw", str(bad), expected=1).stderr

        bad = work / "orphan-data.raw"
        mutate(raw, bad, 6 * FS_BLOCK + 12, struct.pack(">I", 0x3FFFFFFF))
        assert "allocated data block" in run("--raw", str(bad), expected=1).stderr

        bad = work / "orphan-reserved.raw"
        # Clear reserved bitmap bit 9 while leaving cluster 20 unreferenced.
        mutate(raw, bad, 2 * FS_BLOCK + 524, struct.pack(">I", 0x003FFFFF))
        assert "allocated reserved cluster" in run("--raw", str(bad), expected=1).stderr

        bad = work / "bad-directory-id.raw"
        mutate(raw, bad, 16 * FS_BLOCK, struct.pack(">H", 0x0000))
        assert "instead of DB" in run("--raw", str(bad), expected=1).stderr

        bad = work / "orphan-anode.raw"
        mutate(raw, bad, 14 * FS_BLOCK + 16 + 8 * 12 + 4,
               struct.pack(">I", 0xFFFFFFFF))
        assert "allocated anode 8 is unreachable" in run("--raw", str(bad), expected=1).stderr

        bad = work / "cycle.raw"
        mutate(raw, bad, 14 * FS_BLOCK + 16 + 5 * 12 + 8, struct.pack(">I", 5))
        assert "cyclic" in run("--raw", str(bad), expected=1).stderr

        bad = work / "truncated.raw"
        bad.write_bytes(raw.read_bytes()[: 1024 * 1024])
        run("--raw", str(bad), expected=1)

    print("PASS: pfs3check clean-image and corruption regression suite")


if __name__ == "__main__":
    main()
