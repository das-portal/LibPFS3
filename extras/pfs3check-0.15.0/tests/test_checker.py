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


def main() -> None:
    if not CHECKER.exists():
        raise SystemExit("build/pfs3check is missing; run make first")
    temp_parent = ROOT / "build"
    temp_parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pfs3check-", dir=temp_parent) as temporary:
        work = Path(temporary)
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
