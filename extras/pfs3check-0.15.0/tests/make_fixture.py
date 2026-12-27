#!/usr/bin/env python3
"""Create small deterministic PFS3 fixtures containing no third-party data."""

from __future__ import annotations

import argparse
import struct
from pathlib import Path

FS_BLOCK = 512
RES_BLOCK = 1024
RES_CLUSTER = 2
FIRST_RESERVED = 2
LAST_RESERVED = 127
TOTAL_BLOCKS = 16384
DATA_START = LAST_RESERVED + 1
DATA_BLOCKS = TOTAL_BLOCKS - DATA_START
BITMAP_INDEX = 4
BITMAP_BLOCKS = (6, 8, 10)
ANODE_INDEX = 12
ANODE_BLOCK = 14
ROOT_DIRECTORY = 16
SUB_DIRECTORY = 18
ROOT_EXTENSION = 20
SUPER_INDEX = 22


def be16(buffer: bytearray, offset: int, value: int) -> None:
    struct.pack_into(">H", buffer, offset, value)


def be32(buffer: bytearray, offset: int, value: int) -> None:
    struct.pack_into(">I", buffer, offset, value)


def set_free_bit(buffer: bytearray, base: int, index: int, free: bool) -> None:
    offset = base + (index // 32) * 4
    value = struct.unpack_from(">I", buffer, offset)[0]
    mask = 0x80000000 >> (index % 32)
    be32(buffer, offset, value | mask if free else value & ~mask)


def entry(name: str, object_type: int, anode: int, size: int = 0) -> bytes:
    encoded = name.encode("ascii")
    length = (20 + len(encoded)) & ~1
    result = bytearray(length)
    result[0] = length
    result[1] = object_type & 0xFF
    be32(result, 2, anode)
    be32(result, 6, size)
    result[17] = len(encoded)
    result[18 : 18 + len(encoded)] = encoded
    result[18 + len(encoded)] = 0
    return bytes(result)


def make_raw(superindex: bool = False) -> bytearray:
    image = bytearray(TOTAL_BLOCKS * FS_BLOCK)
    be32(image, 0, 0x50465301)  # PFS\1 boot identifier

    root = bytearray(RES_BLOCK)
    be32(root, 0, 0x50465301)
    mode = 0x00000451  # harddisk, sizefield, datestamp, long names
    if superindex:
        mode |= 0x000000A0  # extension and super-index
    be32(root, 4, mode)
    root[20] = 8
    root[21:29] = b"CHECKVOL"
    be32(root, 52, LAST_RESERVED)
    be32(root, 56, FIRST_RESERVED)
    be16(root, 64, RES_BLOCK)
    be16(root, 66, RES_CLUSTER)
    be32(root, 68, DATA_BLOCKS - 1)
    be32(root, 72, DATA_BLOCKS // 20)
    be32(root, 84, TOTAL_BLOCKS)
    be32(root, 96, BITMAP_INDEX)
    if superindex:
        be32(root, 88, ROOT_EXTENSION)
    else:
        be32(root, 116, ANODE_INDEX)
    be16(root, 512, 0x424D)  # embedded reserved bitmap
    for index in range(63):
        set_free_bit(root, 524, index, True)
    used_reserved = {0, 1, 2, 3, 4, 5, 6, 7, 8}
    if superindex:
        used_reserved |= {9, 10}
    for index in used_reserved:
        set_free_bit(root, 524, index, False)
    be32(root, 60, 63 - len(used_reserved))
    image[ROOT_DIRECTORY * 0 + 2 * FS_BLOCK : 2 * FS_BLOCK + RES_BLOCK] = root

    bitmap_index = bytearray(RES_BLOCK)
    be16(bitmap_index, 0, 0x4D49)
    for index, block in enumerate(BITMAP_BLOCKS):
        be32(bitmap_index, 12 + index * 4, block)
    image[BITMAP_INDEX * FS_BLOCK : BITMAP_INDEX * FS_BLOCK + RES_BLOCK] = bitmap_index

    bits_per = ((RES_BLOCK - 12) // 4) * 32
    for sequence, block in enumerate(BITMAP_BLOCKS):
        bitmap = bytearray(RES_BLOCK)
        be16(bitmap, 0, 0x424D)
        be32(bitmap, 8, sequence)
        first = sequence * bits_per
        count = min(bits_per, DATA_BLOCKS - first)
        for local in range(count):
            set_free_bit(bitmap, 12, local, True)
        if sequence == 0:
            set_free_bit(bitmap, 12, 0, False)
        image[block * FS_BLOCK : block * FS_BLOCK + RES_BLOCK] = bitmap

    index = bytearray(RES_BLOCK)
    be16(index, 0, 0x4942)
    be32(index, 12, ANODE_BLOCK)
    image[ANODE_INDEX * FS_BLOCK : ANODE_INDEX * FS_BLOCK + RES_BLOCK] = index

    anodes = bytearray(RES_BLOCK)
    be16(anodes, 0, 0x4142)
    for number, block in ((5, ROOT_DIRECTORY), (6, SUB_DIRECTORY)):
        offset = 16 + number * 12
        be32(anodes, offset, 1)
        be32(anodes, offset + 4, block)
    offset = 16 + 7 * 12
    be32(anodes, offset, 1)
    be32(anodes, offset + 4, DATA_START)
    image[ANODE_BLOCK * FS_BLOCK : ANODE_BLOCK * FS_BLOCK + RES_BLOCK] = anodes

    if superindex:
        extension = bytearray(RES_BLOCK)
        be16(extension, 0, 0x4558)
        be32(extension, 64, SUPER_INDEX)
        image[ROOT_EXTENSION * FS_BLOCK : ROOT_EXTENSION * FS_BLOCK + RES_BLOCK] = extension
        super_block = bytearray(RES_BLOCK)
        be16(super_block, 0, 0x5342)
        be32(super_block, 12, ANODE_INDEX)
        image[SUPER_INDEX * FS_BLOCK : SUPER_INDEX * FS_BLOCK + RES_BLOCK] = super_block

    root_directory = bytearray(RES_BLOCK)
    be16(root_directory, 0, 0x4442)
    be32(root_directory, 12, 5)
    position = 20
    for record in (entry("hello.txt", -3, 7, 12), entry("empty", 2, 6)):
        root_directory[position : position + len(record)] = record
        position += len(record)
    image[ROOT_DIRECTORY * FS_BLOCK : ROOT_DIRECTORY * FS_BLOCK + RES_BLOCK] = root_directory

    sub_directory = bytearray(RES_BLOCK)
    be16(sub_directory, 0, 0x4442)
    be32(sub_directory, 12, 6)
    be32(sub_directory, 16, 5)
    image[SUB_DIRECTORY * FS_BLOCK : SUB_DIRECTORY * FS_BLOCK + RES_BLOCK] = sub_directory
    image[DATA_START * FS_BLOCK : DATA_START * FS_BLOCK + 12] = b"hello pfs3!\n"
    return image


def checksum(block: bytearray, longs: int = 64) -> None:
    be32(block, 4, longs)
    be32(block, 8, 0)
    total = sum(struct.unpack_from(">I", block, offset)[0]
                for offset in range(0, longs * 4, 4)) & 0xFFFFFFFF
    be32(block, 8, (-total) & 0xFFFFFFFF)


def wrap_rdb(raw: bytes) -> bytearray:
    cylinder_bytes = 32 * FS_BLOCK
    output = bytearray(cylinder_bytes + len(raw))
    rdb = bytearray(FS_BLOCK)
    be32(rdb, 0, 0x5244534B)
    be32(rdb, 16, FS_BLOCK)
    be32(rdb, 28, 1)
    checksum(rdb)
    output[:FS_BLOCK] = rdb
    part = bytearray(FS_BLOCK)
    be32(part, 0, 0x50415254)
    be32(part, 16, 0xFFFFFFFF)
    part[36] = 3
    part[37:40] = b"DH0"
    env = [0] * 17
    env[1] = 128
    env[3] = 1
    env[5] = 32
    env[9] = 1
    env[10] = 512
    env[16] = 0x50465303
    for index, value in enumerate(env):
        be32(part, 128 + index * 4, value)
    checksum(part)
    output[FS_BLOCK : 2 * FS_BLOCK] = part
    output[cylinder_bytes:] = raw
    return output


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("--rdb", action="store_true")
    parser.add_argument("--superindex", action="store_true")
    args = parser.parse_args()
    raw = make_raw(args.superindex)
    args.output.write_bytes(wrap_rdb(raw) if args.rdb else raw)


if __name__ == "__main__":
    main()
