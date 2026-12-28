"""New regular images only. All offsets in sectors unless otherwise indicated."""
import datetime
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
BIN = HERE.parent if (HERE.parent / 'fusepfs3').is_file() else Path('/usr/bin')
CHECK = (BIN / 'extras/pfs3check-0.15.0/build/pfs3check'
         if BIN != Path('/usr/bin') else HERE / 'pfs3check')
MIB = 1048576
MAX_MIB = 64 * 1024
HARDWARE_MIB = 4096
END = 0xffffffff
DOS = 0x50465303


def run(*args):
    result = subprocess.run(args, capture_output=True)
    if result.returncode:
        raise ValueError((result.stderr + result.stdout).decode(errors='replace')[:1800])
    return result.stdout.decode(errors='replace')


def verify(path, part):
    opts = ['--raw'] if part == 'raw' else ['--partition', str(part)]
    run(BIN / 'pfs3tool', 'verify', path, *opts)
    run(CHECK, *opts, path)


def longs(data, offset, *values):
    struct.pack_into('>%dI' % len(values), data, offset, *values)


def volume(f, start, size, name):
    total = size * 2048
    # Bound the root bitmap and metadata overhead for multi-GiB volumes.
    reserved = min(524288, max(256, total // 64))
    free = total - 2 - reserved * 2
    clusters = (524 + reserved // 8 + 1023) // 1024
    root = bytearray(clusters * 1024)
    blocks = []

    def alloc(tag, seq=0):
        sector = 2 + 2 * (clusters + len(blocks))
        data = bytearray(1024)
        struct.pack_into('>2sHII', data, 0, tag, 0, 1, seq)
        blocks.append(data)
        return sector, data

    ext, ex = alloc(b'EX')
    sb, superblock = alloc(b'SB')
    ib, index = alloc(b'IB')
    ab, anodes = alloc(b'AB')
    db, directory = alloc(b'DB')
    now = datetime.datetime.now()
    date = struct.pack('>HHH', (now.date()-datetime.date(1978, 1, 1)).days,
                       now.hour*60 + now.minute, now.second*50)
    longs(root, 0, 0x50465301, 0x6f7, 2)
    root[12:18] = date
    root[19] = 0xf0
    root[20] = len(name)
    root[21:21+len(name)] = name.encode('ascii')
    longs(root, 52, 1 + reserved * 2, 2)
    struct.pack_into('>HH', root, 64, 1024, clusters * 2)
    longs(root, 68, free, free // 20, 0, 0, total, ext)
    longs(ex, 4, 0, 1)
    ex[16:22] = date
    struct.pack_into('>H', ex, 56, 107)
    longs(ex, 64, sb)
    longs(superblock, 12, ib)
    longs(index, 12, ab)
    for i in range(5):
        longs(anodes, 16 + 12*i, 0, END, 0)
    longs(anodes, 76, 1, db, 0)
    longs(directory, 12, 5, 0)

    # Each index addresses 253 bitmaps with 253 big-endian words apiece.
    for seq, first in enumerate(range(0, free, 8096)):
        if seq % 253 == 0:
            mi, pointers = alloc(b'MI', seq // 253)
            longs(root, 96 + 4*(seq // 253), mi)
        bm, bits = alloc(b'BM', seq)
        longs(pointers, 12 + 4*(seq % 253), bm)
        whole, tail = divmod(min(8096, free-first), 8)
        bits[12:12+whole] = b'\xff' * whole
        if tail:
            bits[12+whole] = 256 - (1 << (8-tail))
    used = clusters + len(blocks)
    longs(root, 60, reserved-used)
    root[512:514] = b'BM'
    root[524:524+reserved//8] = ((1 << (reserved-used))-1).to_bytes(reserved//8, 'big')
    f.seek(start * 512)
    f.write(b'PFS\x01')
    f.seek((start+2)*512)
    f.write(root)
    f.writelines(blocks)


def rdb(f, rows, handler, first_device):
    code = b''
    version = 0
    if handler:
        if not Path(handler).is_file():
            raise ValueError('Choose a regular pfs3aio executable.')
        with open(handler, 'rb') as src:
            code = src.read(900001)
        ver = re.search(rb'\$VER:\s*pfs3\S*\s+(\d{1,4})\.(\d{1,4})', code, re.I)
        if not ver or code[:4] != b'\0\0\x03\xf3' or len(code)>900000 or len(code)%4:
            raise ValueError('Expected an unpacked PFS3 Amiga Hunk with version information.')
        version = int(ver[1])*65536 + int(ver[2])

    def block(tag, next_block=END):
        data = bytearray(512)
        data[:4] = tag
        longs(data, 4, 128 if tag == b'LSEG' else 64, 0, 7, next_block)
        return data

    def write(n, data):
        count = data[7]
        longs(data, 8, -sum(struct.unpack_from('>%dI' % count, data)) & END)
        f.seek(n*512)
        f.write(data)

    size = 1 + sum(row[1] for row in rows)
    tracks = 128 if size > HARDWARE_MIB else 32
    per_mib = 2048 // (16*tracks)
    cyl = size * per_mib
    fs = len(rows)+1
    last = fs + (len(code)+491)//492 if code else len(rows)
    disk = block(b'RDSK')
    longs(disk, 16, 512, 7, END, 1, fs if code else END, *([END]*7))
    longs(disk, 64, cyl, tracks, 16, 1, cyl)
    longs(disk, 96, cyl, cyl, 3)
    longs(disk, 128, 0, 2047, per_mib, cyl-1, 16*tracks, 0, last)
    disk[160:188] = b'AmiDisk '.ljust(8)+b'PFS3 HDF'.ljust(16)+b'0.17'
    write(0, disk)
    lo = per_mib
    for n, (name, size, boot) in enumerate(rows, 1):
        part = block(b'PART', n+1 if n<len(rows) else END)
        longs(part, 20, int(boot))
        dev = ('DH%d' % (first_device+n-1)).encode()
        part[36:37+len(dev)] = bytes([len(dev)]) + dev
        longs(part, 128, 16, 128, 0, 16, 1, tracks, 2, 0, 0, lo,
              lo+per_mib*size-1, 150, 0, 0x1fe00, 0x7ffffffe, 0, DOS)
        write(n, part)
        lo += size*per_mib
    if code:
        header = block(b'FSHD')
        longs(header, 32, DOS, version, 0x180)
        longs(header, 72, fs+1, END)
        write(fs, header)
        for n, i in enumerate(range(0, len(code), 492), fs+1):
            segment = block(b'LSEG', n+1 if n<last else END)
            segment[20:] = code[i:i+492].ljust(492, b'\0')
            write(n, segment)


def create(path, rows, raw=False, handler=None, hardware=False, first_device=0):
    path = Path(path).absolute()
    if raw and (len(rows)!=1 or handler or hardware or rows[0][2]):
        raise ValueError('Raw images require one volume and no RDB settings.')
    if hardware and not handler:
        raise ValueError('Supply your own trusted pfs3aio handler for the Real Amiga profile.')
    size = sum(r[1] for r in rows) + int(not raw)
    if hardware and size > HARDWARE_MIB:
        raise ValueError('Real Amiga images are limited to 4 GiB in this preview.')
    if not 0 <= first_device <= 99 or (raw and first_device):
        raise ValueError('Invalid starting device number.')
    if not 1 <= len(rows) <= 8 or size>MAX_MIB or any(r[1]<8 for r in rows):
        raise ValueError('Use 1–8 partitions of at least 8 MiB within a 64 GiB image.')
    if len({r[0].lower() for r in rows}) != len(rows) or any(
            not re.fullmatch('[A-Za-z0-9][A-Za-z0-9 _.-]{0,29}', r[0]) or r[0].endswith(' ') for r in rows):
        raise ValueError('Use unique 1–30 character volume names starting with a letter or digit.')
    def unused():
        if os.path.lexists(path) or os.path.lexists(str(path)+'.pfs3-undo'):
            raise FileExistsError('An image or recovery journal already exists. Choose a new name.')
    unused()
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix='.amidisk-', delete=False) as f:
        tmp = f.name
        try:
            f.truncate(size*MIB)
            if not raw:
                rdb(f, rows, handler, first_device)
            start = 0 if raw else 2048
            for name, length, boot in rows:
                volume(f, start, length, name)
                start += length*2048
            f.flush()
            os.fsync(f.fileno())
            f.close()
            for i in range(len(rows)):
                verify(tmp, 'raw' if raw else i+1)
            unused()
            os.link(tmp, path)
        finally:
            os.unlink(tmp)
    fd = os.open(path.parent, os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)
