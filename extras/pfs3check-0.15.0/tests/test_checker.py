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


def check_indexed_volume(work: Path) -> None:
    from make_fixture import (
        ANODE_BLOCK, DATA_START, ROOT_DIRECTORY, ROOT_EXTENSION,
        be16, be32, entry, make_raw, set_free_bit, wrap_rdb,
    )

    root = 2 * FS_BLOCK
    extension = ROOT_EXTENSION * FS_BLOCK
    directory = ROOT_DIRECTORY * FS_BLOCK
    anodes = ANODE_BLOCK * FS_BLOCK

    def fixture(split: bool, large: bool) -> bytearray:
        image = make_raw(large)
        be32(image, root, 0x50465303)
        mode = struct.unpack_from(">I", image, root + 4)[0]
        be32(image, root + 4, mode | 0x2020 | (0x804 if large else 0))
        be32(image, root + 8, 17)
        be32(image, root + 88, ROOT_EXTENSION)
        be16(image, extension, 0x4558)
        be32(image, extension + 8, 17)
        be32(image, extension + 340, 12)
        be32(image, directory + 8, 8)

        def record(name: str, kind: int, anode: int, size: int = 0) -> bytes:
            if not large:
                return entry(name, kind, anode, size)
            raw = bytearray(entry(name, kind, anode, size))
            raw[0] += 2
            return bytes(raw) + b"\0\0"

        def add_node(anode: int, block: int, next_node: int, tag: int,
                     items: tuple[tuple[int, int], ...] = (), records: bytes = b"") -> None:
            offset = block * FS_BLOCK
            struct.pack_into(">HH4I", image, offset, 0x4442, tag, 15, anode, 5, 0)
            if tag >= 0xfffe:
                be16(image, offset + 22, len(items))
                for slot, (key, child) in enumerate(items):
                    struct.pack_into(">II", image, offset + 24 + 8 * slot, key, child)
            else:
                image[offset + 20 : offset + 20 + len(records)] = records
            struct.pack_into(">III", image, anodes + 16 + anode * 12, 1, block, next_node)
            set_free_bit(image, root + 524, (block - 2) // 2, False)

        head_records = record("hello.txt", -3, 7, 12) + record("empty", 2, 6) + b"\0"
        image[directory + 20 : directory + 20 + len(head_records)] = head_records
        be32(image, anodes + 16 + 5 * 12 + 8, 8)
        be32(image, anodes + 16 + 7 * 12 + 4, DATA_START)
        for anode in (14, 15, 16):
            be32(image, anodes + 16 + anode * 12 + 4, 0xffffffff)

        zz_hash = ord("Z") * 34
        if split:
            add_node(8, 24, 9, 0xfffe, ((0, 9), (zz_hash, 10)))
            add_node(9, 26, 10, 0xffff, ((0, 11),))
            add_node(10, 28, 11, 0xffff, ((zz_hash, 12),))
        else:
            add_node(8, 24, 11, 0xffff, ((0, 11), (zz_hash, 12)))
        # AB and B! have equal hashes after international uppercasing.
        add_node(11, 30, 12, 0xfffd, records=record("ab", -3, 14) + record("B!", -3, 15))
        add_node(12, 32, 13, 0xfffd, records=record("zz", -3, 16))
        add_node(13, 34, 0, 0)
        set_free_bit(image, root + 524, (ROOT_EXTENSION - 2) // 2, False)
        used = 9 + (2 if large else 1) + (6 if split else 4)
        be32(image, root + 60, 63 - used)
        return image

    for split in (False, True):
        for large in (False, True):
            image = fixture(split, large)
            raw = work / f"indexed-{split}-{large}.raw"
            raw.write_bytes(image)
            assert "Files:              4" in run(str(raw), expected=0).stdout
            rdb = work / f"indexed-{split}-{large}.hdf"
            rdb.write_bytes(wrap_rdb(image))
            run(str(rdb), expected=0)

    normal = work / "indexed-False-False.raw"
    split = work / "indexed-True-False.raw"
    changed = work / "indexed-mutated.raw"
    for source, offset, fmt, value, diagnostic in (
        (normal, root, "I", 0x50465301, "MODE_INDEXING disagree"),
        (normal, root + 4, "I", 0x471, "MODE_INDEXING disagree"),
        (normal, extension + 340, "I", 18, "index epoch"),
        (normal, directory + 8, "I", 6, "invalid index anchor"),
        (normal, directory + 2, "H", 0xfffd, "invalid index tag"),
        (normal, 24 * FS_BLOCK + 20, "H", 1, "invalid index node layout"),
        (normal, 24 * FS_BLOCK + 22, "H", 126, "invalid index node layout"),
        (normal, 24 * FS_BLOCK + 32, "I", 0, "invalid index key ranges"),
        (normal, 24 * FS_BLOCK + 36, "I", 11, "repeated index reference"),
        (normal, 24 * FS_BLOCK + 36, "I", 7, "invalid or repeated index reference"),
        (normal, 30 * FS_BLOCK + 12, "I", 6, "records owner anode"),
        (normal, 30 * FS_BLOCK + 38, "H", 0x4143, "out-of-order or out-of-range"),
        (normal, 30 * FS_BLOCK + 38, "H", 0x5a5b, "out-of-order or out-of-range"),
        (normal, 32 * FS_BLOCK + 2, "H", 0, "invalid or repeated index reference"),
        (normal, 24 * FS_BLOCK + 4, "I", 18, "invalid index tag or datestamp"),
        (split, 24 * FS_BLOCK + 22, "H", 0, "invalid index node layout"),
        (split, 28 * FS_BLOCK + 4, "I", 9, "invalid or repeated index reference"),
        (split, 28 * FS_BLOCK + 24, "I", 2211, "out-of-range child index"),
    ):
        mutate(source, changed, offset, struct.pack(">" + fmt, value))
        result = run(str(changed), expected=1)
        assert diagnostic in result.stderr, (offset, value, result.stderr)

    # A committed index is never the source of reachability information.
    image = fixture(False, False)
    set_free_bit(image, root + 524, (32 - 2) // 2, True)
    changed.write_bytes(image)
    assert "referenced reserved cluster 32 is marked free" in run(str(changed), expected=1).stderr

    # Native reindex can persist a complete shadow tree alongside ordinary entries.
    image = fixture(False, False)
    be32(image, directory + 8, 0)
    be32(image, anodes + 16 + 17 * 12 + 4, 0xffffffff)
    ordinary = entry("unmoved", -3, 17)
    image[34 * FS_BLOCK + 20 : 34 * FS_BLOCK + 20 + len(ordinary)] = ordinary
    changed.write_bytes(image)
    assert "Files:              5" in run(str(changed), expected=0).stdout

    # At the new epoch all old references are inactive, while entries stay accessible.
    be32(image, directory + 8, 8)
    be32(image, extension + 340, 16)
    be32(image, 24 * FS_BLOCK + 36, 17)
    be32(image, 32 * FS_BLOCK + 4, 17)  # an indexed-era edit can touch an old leaf
    changed.write_bytes(image)
    assert "Files:              5" in run(str(changed), expected=0).stdout

    # A dropped directory may retain an empty former metadata block in its chain.
    be32(image, directory + 8, 0)
    for block in (24, 30, 32):
        be16(image, block * FS_BLOCK + 2, 0)
    changed.write_bytes(image)
    assert "Files:              5" in run(str(changed), expected=0).stdout


def main() -> None:
    if not CHECKER.exists():
        raise SystemExit("build/pfs3check is missing; run make first")
    temp_parent = ROOT / "build"
    temp_parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pfs3check-", dir=temp_parent) as temporary:
        work = Path(temporary)
        check_large_volume(work)
        check_indexed_volume(work)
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
