#!/usr/bin/env python3
"""Create a tiny read-only parser fixture using PFS3 on-disk layouts.

It is intentionally only a test fixture for pfs3tool. It is not presented as a
complete, format-tool-compatible PFS3 volume and must not be used as an example
of safe PFS3 formatting or writing.
"""

from pathlib import Path
import struct
import sys

BLOCK = 512
RESERVED = 1024
TOTAL_BLOCKS = 2048
PFS1 = 0x50465301
MODE_HARDDISK = 1
MODE_SIZEFIELD = 16
IB = 0x4942
AB = 0x4142
DB = 0x4442
MI = 0x4D49
BM = 0x424D

README = b"PFS3 Linux proof-of-concept test file.\n"
INNER = b"Hello from a nested PFS3 directory.\n"


def be16(buf: bytearray, off: int, value: int) -> None:
    struct.pack_into(">H", buf, off, value)


def be32(buf: bytearray, off: int, value: int) -> None:
    struct.pack_into(">I", buf, off, value)


def bstr(buf: bytearray, off: int, size: int, value: str) -> None:
    data = value.encode("latin-1")[: size - 1]
    buf[off] = len(data)
    buf[off + 1 : off + 1 + len(data)] = data


def dir_entry(name: str, kind: int, anode: int, size: int) -> bytes:
    encoded = name.encode("latin-1")
    entry_size = (20 + len(encoded)) & ~1
    out = bytearray(entry_size)
    out[0] = entry_size
    out[1] = kind & 0xFF
    be32(out, 2, anode)
    be32(out, 6, size)
    be16(out, 10, 17000)
    be16(out, 12, 720)
    be16(out, 14, 0)
    out[16] = 0
    out[17] = len(encoded)
    out[18 : 18 + len(encoded)] = encoded
    out[18 + len(encoded)] = 0  # empty comment
    return bytes(out)



def checksum_block(block: bytearray, summed_longs: int) -> None:
    be32(block, 4, summed_longs)
    be32(block, 8, 0)
    total = sum(struct.unpack_from(">I", block, i * 4)[0] for i in range(summed_longs)) & 0xFFFFFFFF
    be32(block, 8, (-total) & 0xFFFFFFFF)


def make_rdb(path: Path, raw_image: bytes) -> None:
    blocks_per_cylinder = 32
    low_cyl = 2
    partition_cylinders = len(raw_image) // (blocks_per_cylinder * BLOCK)
    assert partition_cylinders * blocks_per_cylinder * BLOCK == len(raw_image)
    high_cyl = low_cyl + partition_cylinders - 1
    total_cylinders = high_cyl + 1
    image = bytearray(total_cylinders * blocks_per_cylinder * BLOCK)

    rdb = memoryview(image)[0:BLOCK]
    be32(rdb, 0, 0x5244534B)  # RDSK
    be32(rdb, 12, 7)
    be32(rdb, 16, BLOCK)
    be32(rdb, 28, 1)
    be32(rdb, 64, total_cylinders)
    be32(rdb, 68, blocks_per_cylinder)
    be32(rdb, 72, 1)
    be32(rdb, 144, blocks_per_cylinder)
    rdb_bytes = bytearray(rdb)
    checksum_block(rdb_bytes, 64)
    rdb[:] = rdb_bytes

    part = memoryview(image)[BLOCK:2 * BLOCK]
    be32(part, 0, 0x50415254)  # PART
    be32(part, 12, 7)
    be32(part, 16, 0xFFFFFFFF)
    part[36] = 3
    part[37:40] = b"DH0"
    env = [0] * 17
    env[0] = 16
    env[1] = BLOCK // 4
    env[3] = 1
    env[4] = 1
    env[5] = blocks_per_cylinder
    env[6] = 2
    env[9] = low_cyl
    env[10] = high_cyl
    env[11] = 150
    env[13] = 0x1FE00
    env[14] = 0x7FFFFFFE
    env[15] = 0
    env[16] = 0x50465303  # PFS\3 RDB DosType
    for i, value in enumerate(env):
        be32(part, 128 + i * 4, value)
    part_bytes = bytearray(part)
    checksum_block(part_bytes, 64)
    part[:] = part_bytes

    start = low_cyl * blocks_per_cylinder * BLOCK
    image[start:start + len(raw_image)] = raw_image
    path.write_bytes(image)


def make(path: Path) -> None:
    image = bytearray(TOTAL_BLOCKS * BLOCK)
    be32(image, 0, PFS1)

    root_off = 2 * BLOCK
    root = memoryview(image)[root_off : root_off + RESERVED]
    be32(root, 0, PFS1)
    be32(root, 4, MODE_HARDDISK | MODE_SIZEFIELD)
    be32(root, 8, 1)
    be16(root, 12, 17000)
    be16(root, 14, 720)
    be16(root, 16, 0)
    be16(root, 18, 0)
    bstr(root, 20, 32, "PFS3TEST")
    be32(root, 52, 40)
    be32(root, 56, 10)
    be32(root, 60, 10)
    be16(root, 64, RESERVED)
    be16(root, 66, RESERVED // BLOCK)
    be32(root, 68, (TOTAL_BLOCKS - 41) - 2)
    be32(root, 72, 16)
    be32(root, 84, TOTAL_BLOCKS)
    be32(root, 88, 0)
    # small.bitmapindex[0] then small.indexblocks[0]
    be32(root, 96, 18)
    be32(root, 116, 10)

    # Complete reserved-area bitmap directly behind the 512-byte root block.
    # Reserved clusters are 10,12,...,40. Blocks 10..20 are occupied by the
    # fixture metadata; 22..40 are available for directory-growth tests.
    reserved_bitmap = root[512:RESERVED]
    be16(reserved_bitmap, 0, BM)
    be32(reserved_bitmap, 8, 0)
    reserved_total = ((40 - 10) // (RESERVED // BLOCK)) + 1
    for index_value in range(reserved_total):
        off = 12 + (index_value // 32) * 4
        value = struct.unpack_from(">I", reserved_bitmap, off)[0]
        value |= 0x80000000 >> (index_value % 32)
        be32(reserved_bitmap, off, value)
    for index_value in range(6):
        off = 12 + (index_value // 32) * 4
        value = struct.unpack_from(">I", reserved_bitmap, off)[0]
        value &= ~(0x80000000 >> (index_value % 32))
        be32(reserved_bitmap, off, value)

    index = memoryview(image)[10 * BLOCK : 10 * BLOCK + RESERVED]
    be16(index, 0, IB)
    be32(index, 8, 0)
    be32(index, 12, 12)

    anodes = memoryview(image)[12 * BLOCK : 12 * BLOCK + RESERVED]
    be16(anodes, 0, AB)
    be32(anodes, 8, 0)

    def anode(number: int, clusters: int, block: int, nxt: int = 0) -> None:
        off = 16 + number * 12
        be32(anodes, off, clusters)
        be32(anodes, off + 4, block)
        be32(anodes, off + 8, nxt)

    anode(5, 1, 14)  # root directory
    anode(6, 1, 50)  # README.TXT
    anode(7, 1, 16)  # Docs directory
    anode(8, 1, 51)  # nested file

    root_dir = memoryview(image)[14 * BLOCK : 14 * BLOCK + RESERVED]
    be16(root_dir, 0, DB)
    be32(root_dir, 12, 5)
    pos = 20
    for entry in (
        dir_entry("README.TXT", -3, 6, len(README)),
        dir_entry("Docs", 2, 7, 0),
    ):
        root_dir[pos : pos + len(entry)] = entry
        pos += len(entry)
    root_dir[pos] = 0

    docs_dir = memoryview(image)[16 * BLOCK : 16 * BLOCK + RESERVED]
    be16(docs_dir, 0, DB)
    be32(docs_dir, 12, 7)
    be32(docs_dir, 16, 5)
    entry = dir_entry("HELLO.TXT", -3, 8, len(INNER))
    docs_dir[20 : 20 + len(entry)] = entry
    docs_dir[20 + len(entry)] = 0

    # Bitmap index and bitmap. Bits are 1 for free blocks, MSB first.
    bmi = memoryview(image)[18 * BLOCK : 18 * BLOCK + RESERVED]
    be16(bmi, 0, MI)
    be32(bmi, 8, 0)
    be32(bmi, 12, 20)

    bm = memoryview(image)[20 * BLOCK : 20 * BLOCK + RESERVED]
    be16(bm, 0, BM)
    be32(bm, 8, 0)
    start = 41
    for block in range(start, TOTAL_BLOCKS):
        rel = block - start
        off = 12 + (rel // 32) * 4
        value = struct.unpack_from(">I", bm, off)[0]
        value |= 0x80000000 >> (rel % 32)
        be32(bm, off, value)
    for block in (50, 51):
        rel = block - start
        off = 12 + (rel // 32) * 4
        value = struct.unpack_from(">I", bm, off)[0]
        value &= ~(0x80000000 >> (rel % 32))
        be32(bm, off, value)

    image[50 * BLOCK : 50 * BLOCK + len(README)] = README
    image[51 * BLOCK : 51 * BLOCK + len(INNER)] = INNER

    path.write_bytes(image)
    make_rdb(path.with_name("test-pfs3-rdb.hdf"), bytes(image))
    Path(__file__).with_name("expected-readme.txt").write_bytes(README)


if __name__ == "__main__":
    target = Path(sys.argv[1] if len(sys.argv) > 1 else "test-pfs3.img")
    make(target)
    print(target)
