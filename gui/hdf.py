"""New regular images only. All offsets in sectors unless otherwise indicated."""
import datetime
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
BIN = HERE.parent if (HERE.parent / 'pfs3tool').is_file() else Path('/usr/bin')
CHECK = (BIN / 'extras/pfs3check-0.15.0/build/pfs3check'
         if BIN != Path('/usr/bin') else HERE / 'pfs3check')
MIB = 1048576
MAX_MIB = 64 * 1024
HARDWARE_MIB = 4096
END = 0xffffffff
DOS = 0x50465303
PFS1 = 0x50465301
PFS2 = 0x50465302
PFS3 = 0x50465303
CLASSIC = 'classic'
LARGE_FILE = 'large-file'
INDEXED = 'indexed'
INDEXED_LARGE_FILE = 'indexed-large-file'
SECTOR = 512
ROOT_BLOCK = 2
MODE_LARGEFILE = 0x800
MODE_STORED_GEOMETRY = 0x1000
MODE_INDEXING = 0x2000
HANDLERS = {
    CLASSIC: ('pfs3aio', '21bf76f79c064b8151d3ad3b99eb3c61c786b82af1915e8ead1fc395701fac93'),
    LARGE_FILE: ('pfs3aio-largefile', 'c48fab8bcc8660c8789c2a96c025fd59295dea05a9fdba14bff55a552ee0ac6a'),
}
CUSTOM_HANDLER_PROFILES = {
    # Previously qualified Toni Wilen handler builds (explicit selection only).
    'f7f914adbb3b753bd9a4ac234696d8477eb79740bc11e568e993a1a725bf4b34': CLASSIC,
    '2c71cf212ef9d9420f9f33f67a1aaf3aa516e73c53b2fc17278c55c19f3765cd': CLASSIC,
    'cf43759ae1cd734eac8f333ca0783923a44130fdfd68eb373f7e8c8d1b8f65e3': LARGE_FILE,
    '340dacc21d6ec5c7332e451b82398983c59ab2346767f6cfd96389a2daf3f689': LARGE_FILE,

    '40700bf5750e876d978bdee9bfd95617d15327988b3b48f045bc64beb0270ed2': CLASSIC,
    'aca5a941fb9d17b1649c1205cae1695feb2698f8165a10b9ac97a34ef3f20443': LARGE_FILE,
}
PROFILES = {CLASSIC: 'Classic PFS1', LARGE_FILE: 'Large-file PFS2 (experimental)',
            INDEXED: 'Indexed PFS3 (experimental)',
            INDEXED_LARGE_FILE: 'Indexed PFS3 + large files (experimental)'}


def is_indexed(profile):
    return profile in (INDEXED, INDEXED_LARGE_FILE)


def is_large_file(profile):
    return profile in (LARGE_FILE, INDEXED_LARGE_FILE)


def handler_profile(profile):
    return LARGE_FILE if is_large_file(profile) else CLASSIC


def profile_kind(profile):
    return 'PFS3' if is_indexed(profile) else 'PFS2' if is_large_file(profile) else 'PFS1'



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


def volume(f, start, size, name, profile, env=None, version=0):
    block = 4096 if is_large_file(profile) else SECTOR
    reserved_block = 4096 if is_large_file(profile) else 1024
    reserved_cluster = reserved_block // block
    physical_sectors = size * MIB // SECTOR
    total = size * MIB // block
    # Bound the root bitmap and metadata overhead for multi-GiB volumes.
    reserved = min(524288, max(256, (total // 64 + 31) & ~31))
    free = total - ROOT_BLOCK - reserved * reserved_cluster
    clusters = (524 + reserved // 8 + reserved_block-1) // reserved_block
    root = bytearray(clusters * reserved_block)
    blocks = []

    def alloc(tag, seq=0):
        sector = ROOT_BLOCK + reserved_cluster * (clusters + len(blocks))
        data = bytearray(reserved_block)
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
    root_type, options = PFS1, 0x6f7
    if is_large_file(profile):
        root_type = PFS2
        options |= MODE_LARGEFILE | MODE_STORED_GEOMETRY
        longs(ex, 272, *env)
    if is_indexed(profile):
        root_type = PFS3
        options |= MODE_INDEXING
        longs(ex, 340, 2)  # committed initial root datestamp
    longs(root, 0, root_type, options, 2)
    root[12:18] = date
    root[19] = 0xf0
    root[20] = len(name)
    root[21:21+len(name)] = name.encode('ascii')
    longs(root, 52, ROOT_BLOCK + reserved * reserved_cluster - 1, ROOT_BLOCK)
    struct.pack_into('>HH', root, 64, reserved_block, clusters * reserved_cluster)
    longs(root, 68, free, free // 20, 0, 0, physical_sectors, ext)
    longs(ex, 4, 0, 1, version)
    ex[16:22] = date
    struct.pack_into('>H', ex, 56, 107)
    longs(ex, 64, sb)
    longs(superblock, 12, ib)
    longs(index, 12, ab)
    for i in range(5):
        longs(anodes, 16 + 12*i, 0, END, 0)
    longs(anodes, 76, 1, db, 0)
    longs(directory, 12, 5, 0)

    entries = (reserved_block - 12) // 4
    bits_per_bitmap = 32 * entries
    for seq, first in enumerate(range(0, free, bits_per_bitmap)):
        if seq % entries == 0:
            mi, pointers = alloc(b'MI', seq // entries)
            longs(root, 96 + 4*(seq // entries), mi)
        bm, bits = alloc(b'BM', seq)
        longs(pointers, 12 + 4*(seq % entries), bm)
        whole, tail = divmod(min(bits_per_bitmap, free-first), 8)
        bits[12:12+whole] = b'\xff' * whole
        if tail:
            bits[12+whole] = 256 - (1 << (8-tail))
    used = clusters + len(blocks)
    longs(root, 60, reserved-used)
    root[512:514] = b'BM'
    root[524:524+reserved//8] = ((1 << (reserved-used))-1).to_bytes(reserved//8, 'big')
    start_bytes = start * SECTOR
    f.seek(start_bytes)
    f.write(struct.pack('>I', PFS1))
    f.seek(start_bytes + ROOT_BLOCK * block)
    f.write(root)
    f.writelines(blocks)


def resolve_handler(profile, handler=None, external_handler=False, required=False):
    if is_indexed(profile) and external_handler:
        raise ValueError('Indexed PFS3 requires its verified bundled handler.')
    base_profile = handler_profile(profile)
    if external_handler:
        if handler:
            raise ValueError('Choose either an embedded handler or the emulator’s external handler.')
        return None, b'', 0
    name, expected_sum = HANDLERS[base_profile]
    path = Path(handler).expanduser() if handler else HERE / 'handlers' / name
    if not path.is_file():
        if handler:
            raise ValueError('Choose a regular pfs3aio executable.')
        if required:
            raise ValueError('Install the bundled handler, choose a trusted handler, or enable the expert external-handler option for your emulator.')
        return None, b'', 0
    with path.open('rb') as src:
        code = src.read(900001)
    digest = hashlib.sha256(code).hexdigest()
    if not handler and digest != expected_sum:
        raise ValueError(f'The bundled {name} executable failed its SHA-256 check.')
    known_profiles = {value[1]: key for key, value in HANDLERS.items()}
    known_profiles.update(CUSTOM_HANDLER_PROFILES)
    if handler and digest in known_profiles and known_profiles[digest] != base_profile:
        raise ValueError(f'The selected handler is the {PROFILES[known_profiles[digest]]} build. Choose the corresponding handler for this profile.')
    if is_indexed(profile) and digest not in known_profiles:
        raise ValueError('Indexed PFS3 requires a verified indexing-capable handler.')
    ver = re.search(rb'\$VER:\s*(?:pfs3\S*|Professional-File-System-III)\s+(\d{1,4})\.(\d{1,4})', code, re.I)
    if not ver or code[:4] != b'\0\0\x03\xf3' or len(code)>900000 or len(code)%4:
        raise ValueError('Expected an unpacked PFS3 Amiga Hunk with version information.')
    return path, code, int(ver[1])*65536 + int(ver[2])


def rdb(f, rows, code, version, first_device, profile):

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
    environments = []
    for n, (name, size, boot) in enumerate(rows, 1):
        part = block(b'PART', n+1 if n<len(rows) else END)
        longs(part, 20, int(boot))
        dev = ('DH%d' % (first_device+n-1)).encode()
        part[36:37+len(dev)] = bytes([len(dev)]) + dev
        env = (16, 128, 0, 16, 8 if is_large_file(profile) else 1, tracks, 2, 0, 0, lo,
               lo+per_mib*size-1, 150, 0, 0x1fe00, 0x7ffffffe, 0, DOS)
        longs(part, 128, *env)
        environments.append(env)
        write(n, part)
        lo += size*per_mib
    if code:
        header = block(b'FSHD')
        longs(header, 32, DOS, version, 0x180)
        longs(header, 72, fs+1, END)
        write(fs, header)
        for n, i in enumerate(range(0, len(code), 492), fs+1):
            segment = block(b'LSEG', n+1 if n<last else END)
            payload = code[i:i+492]
            longs(segment, 4, 5 + len(payload)//4)
            segment[20:20+len(payload)] = payload
            write(n, segment)
    return environments


def verify_rdb(path, rows, code, version):
    with open(path, 'rb') as f:
        visited = set()

        def read(number, tag, words=64):
            if number >= MIB//SECTOR or number in visited:
                raise ValueError('RDB chain loops or points outside the RDB area.')
            visited.add(number)
            f.seek(number * SECTOR)
            data = f.read(SECTOR)
            if len(data) != SECTOR or data[:4] != tag:
                raise ValueError(f'RDB block {number} is missing its {tag.decode()} header.')
            values = struct.unpack('>128I', data)
            if values[1] != words or sum(values[:words]) & END:
                raise ValueError(f'RDB block {number} has an invalid checksum.')
            return values, data

        disk, _ = read(0, b'RDSK')
        part = disk[7]
        for _, _, boot in rows:
            header, _ = read(part, b'PART')
            if header[48] != DOS or bool(header[5] & 1) != boot:
                raise ValueError('RDB partition type or boot flag differs from the requested values.')
            part = header[4]
        if part != END or (disk[8] == END) != (not code):
            raise ValueError('RDB partition or filesystem chain differs from the requested layout.')
        if code:
            fs, _ = read(disk[8], b'FSHD')
            if fs[4] != END or fs[8:11] != (DOS, version, 0x180) or fs[19] != END:
                raise ValueError('RDB filesystem header has the wrong DOS type, version, or load fields.')
            segment = fs[18]
            for offset in range(0, len(code), 492):
                payload = code[offset:offset+492]
                header, data = read(segment, b'LSEG', 5 + len(payload)//4)
                if data[20:] != payload.ljust(492, b'\0'):
                    raise ValueError('RDB embedded handler payload differs from the selected executable.')
                segment = header[4]
            if segment != END:
                raise ValueError('RDB handler segment chain is longer than expected.')
        if disk[38] != max(visited):
            raise ValueError('RDB highest occupied block differs from its metadata chains.')


def create(path, rows, raw=False, handler=None, hardware=False, first_device=0,
           *, profile=CLASSIC, external_handler=False):
    path = Path(path).absolute()
    if profile not in PROFILES:
        raise ValueError('Unknown filesystem profile.')
    if raw and (len(rows)!=1 or handler or hardware or external_handler or rows[0][2]):
        raise ValueError('Raw images require one volume and no RDB settings.')
    if (is_large_file(profile) or is_indexed(profile)) and (raw or hardware):
        raise ValueError('Large-file and indexed profiles require RDB images for emulation.')
    if hardware and external_handler:
        raise ValueError('Embed a handler for the Real Amiga profile.')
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
    code, version = b'', 0
    if not raw:
        _, code, version = resolve_handler(profile, handler, external_handler,
                                          required=hardware or is_large_file(profile) or is_indexed(profile) or any(row[2] for row in rows))
    def unused():
        if os.path.lexists(path) or os.path.lexists(str(path)+'.pfs3-undo'):
            raise FileExistsError('An image or recovery journal already exists. Choose a new name.')
    unused()
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix='.amidisk-', delete=False) as f:
        tmp = f.name
        try:
            f.truncate(size*MIB)
            env = [None] if raw else rdb(f, rows, code, version, first_device, profile)
            start = 0 if raw else 2048
            for (name, length, _), geometry in zip(rows, env):
                volume(f, start, length, name, profile, geometry, version)
                start += length*2048
            f.flush()
            os.fsync(f.fileno())
            f.close()
            if not raw:
                verify_rdb(tmp, rows, code, version)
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
