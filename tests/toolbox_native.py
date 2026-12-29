"""Native 68k smoke and indexed-directory interoperability for embedded handlers.

Build the regular host tools/checker first. In a Python 3.12 virtualenv install
amifuse==1.0.1, amitools[vamos]==0.9.1, machine68k==0.5.2, greenlet==3.5.6
and fusepy==3.0.1, then run this script. A kernel FUSE mount is unnecessary.
"""
from contextlib import closing
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from amifuse.fuse_fs import HandlerBridge

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'gui'))
import hdf

ACTION_SET_LARGEFILE = 2223
ACTION_SET_INDEXING = 2224
ACTION_MAKE_LINK = 1021
IXT_LEAF = 0xfffd
IXT_ROOT = 0xfffe
IXT_INDEX = 0xffff
FIXTURE_NAMES = [f'Native-Entry-{i:03d}-MixedCase.Dat' for i in range(150)]
# The uppercased bytes AZ and B9 give the same 33*A+Z = 33*B+9 hash.
COLLISION_FILES = {'Collision-AZ.Dat': b'First collision',
                   'Collision-B9.Dat': b'Second collision'}


def create_image(image, profile, size=16):
    hdf.create(image, [('AmiTest', size, True)], profile=profile)
    driver = image.with_suffix('.handler')
    rdbtool = Path(sys.executable).with_name('rdbtool')
    subprocess.run([rdbtool, '-r', image, 'fsget', '0', driver], check=True, timeout=30)
    handler_name, _ = hdf.HANDLERS[hdf.handler_profile(profile)]
    assert driver.read_bytes() == (hdf.HERE / 'handlers' / handler_name).read_bytes()
    return driver


def custom_action(bridge, action, mode, directory_lock=0):
    with bridge._lock:
        packet, _ = bridge.launcher.send_packet(
            bridge.state, action, [hdf.PFS2, mode, directory_lock])
        reply = bridge._run_until_reply(packet, f'action {action} mode {mode}')
        assert reply is not None, f'action {action}, mode {mode}: no reply'
        assert bridge.mem.r32(packet + 12) == hdf.END, (action, mode, reply)
        return bridge.mem.r32(packet + 16)


def native_put(bridge, path, data):
    opened, error = bridge.open_file_reply(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC)
    assert opened is not None, (path, error)
    handle, lock = opened
    try:
        assert bridge.write_handle(handle, data) == len(data), path
    finally:
        bridge.close_file(handle)
        bridge.free_lock(lock)


def test_profile(folder, profile):
    image = folder / (profile + '.hdf')
    driver = create_image(image, profile)
    with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
        lock, _ = bridge.locate(0, '')
        assert lock, 'The native handler could not open the volume root'
        bridge.free_lock(lock)
        assert custom_action(bridge, ACTION_SET_INDEXING, 0) == int(hdf.is_indexed(profile))
        if hdf.is_large_file(profile):
            assert custom_action(bridge, ACTION_SET_LARGEFILE, 0) == 1
        native_put(bridge, '/example', b'native write')
        bridge.flush_volume()
        assert bridge.read_file('/example', 12, 0) == b'native write'
    hdf.verify(image, 1)
    print(f'PASS embedded {profile} handler, native mount, file write and read', flush=True)


def assert_root_index(image, profile, indexed, anchor_tag=None, leaf_names=()):
    """Inspect the fixture's superindex and split-anode root chain on disk."""
    logical = 4096 if hdf.is_large_file(profile) else 512

    def u32(data, offset):
        return struct.unpack_from('>I', data, offset)[0]

    with image.open('rb') as disk:
        def read_block(block, size):
            # create_image places the volume 1 MiB past the start of the HDF.
            disk.seek(hdf.MIB + block * logical)
            data = disk.read(size)
            assert len(data) == size, (image, block)
            return data

        root = read_block(hdf.ROOT_BLOCK, logical)
        assert u32(root, 0) == hdf.PFS3
        assert u32(root, 4) & hdf.MODE_INDEXING
        assert bool(u32(root, 4) & hdf.MODE_LARGEFILE) == hdf.is_large_file(profile)
        reserved = struct.unpack_from('>H', root, 64)[0]
        ext = read_block(u32(root, 88), reserved)
        assert u32(ext, 340) != 0, 'The index epoch is missing'
        index_pointers = (reserved - 12) // 4

        def anode(number):
            seq, offset = number >> 16, number & 0xffff
            index, slot = divmod(seq, index_pointers)
            super_index, super_slot = divmod(index, index_pointers)
            sb = read_block(u32(ext, 64 + 4 * super_index), reserved)
            ib = read_block(u32(sb, 12 + 4 * super_slot), reserved)
            ab = read_block(u32(ib, 12 + 4 * slot), reserved)
            assert (sb[:2], ib[:2], ab[:2], u32(ab, 8)) == (b'SB', b'IB', b'AB', seq)
            return struct.unpack_from('>III', ab, 16 + 12 * offset)

        number = 5
        blocks = {}
        sectors = {}
        while number:
            assert number not in blocks, 'The root directory chain loops'
            count, sector, next_number = anode(number)
            assert count == 1, (number, count)
            block = read_block(sector, reserved)
            assert block[:2] == b'DB' and u32(block, 12) == 5
            blocks[number] = block
            sectors[number] = sector
            number = next_number

    assert len(blocks) > 1, 'The fixture must span multiple directory blocks'
    anchor = u32(blocks[5], 8)
    tags = {number: struct.unpack_from('>H', block, 2)[0] for number, block in blocks.items()}
    assert tags[5] == 0
    if indexed:
        assert tags.get(anchor) in (IXT_INDEX, IXT_ROOT), (anchor, tags)
        if anchor_tag is not None:
            assert tags[anchor] == anchor_tag, (anchor, tags[anchor])
        assert IXT_LEAF in tags.values(), tags
        zero, items = struct.unpack_from('>HH', blocks[anchor], 20)
        assert zero == 0 and items > 0, (zero, items)
        for name in leaf_names:
            assert any(name.encode() in block[20:] for number, block in blocks.items()
                       if tags[number] == IXT_LEAF), f'{name} did not reach an indexed leaf'
        return hdf.MIB + sectors[anchor] * logical
    else:
        assert anchor == 0 and set(tags.values()) == {0}, (anchor, tags)


def native_check(bridge, expected, read_names=None):
    entries = bridge.list_dir_path('/')
    assert len(entries) == len(expected), len(entries)
    assert {entry['name']: entry['size'] for entry in entries} == {
        name: len(data) for name, data in expected.items()}
    for name in expected if read_names is None else read_names:
        data = expected[name]
        assert bridge.read_file('/' + name.swapcase(), len(data) + 1, 0) == data, name


def native_reindex(bridge):
    for _ in range(256):
        remaining = custom_action(bridge, ACTION_SET_INDEXING, 4)
        assert remaining in (0, 1), remaining
        if not remaining:
            bridge.flush_volume()
            return
    raise AssertionError('The handler did not finish reindexing the root')


def image_digest(image):
    with image.open('rb') as disk:
        return hashlib.file_digest(disk, 'sha256').digest()


def host_write(image, verb, *args):
    hdf.run(hdf.BIN / 'pfs3rw', verb, image, *args, '--partition', '1')


def host_check(image, expected, read_names=None):
    before = image_digest(image)
    listing = hdf.run(hdf.BIN / 'pfs3tool', 'ls', image, '/', '--partition', '1')
    lines = listing.splitlines()
    assert lines[-1] == f'{len(expected)} entries', lines[-1]
    entries = {}
    for line in lines[:-1]:
        match = re.fullmatch(r'file\s+(\d+)\s+A=\s*\d+\s+P=[0-9a-f]{2}\s+(\S+)', line)
        assert match, line
        size, name = match.groups()
        assert name not in entries, name
        entries[name] = int(size)
    assert entries == {name: len(data) for name, data in expected.items()}

    extracted = image.with_suffix('.payload')
    try:
        for name in expected if read_names is None else read_names:
            hdf.run(hdf.BIN / 'pfs3tool', 'extract', image, '/' + name.swapcase(),
                    extracted, '--partition', '1')
            assert extracted.read_bytes() == expected[name], name
    finally:
        extracted.unlink(missing_ok=True)
    hdf.verify(image, 1)
    assert image_digest(image) == before, 'Host read-only tools modified the image'


def build_native_indexed_fixture(folder, profile):
    """Produce a PFS3 fixture by switching on indexing with the native handler."""
    assert profile in (hdf.CLASSIC, hdf.LARGE_FILE)
    image = folder / (profile + '-converted.hdf')
    driver = create_image(image, profile)
    expected = {name: f'Native payload {i:03d}\n'.encode() for i, name in enumerate(FIXTURE_NAMES)}
    expected.update(COLLISION_FILES)
    with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
        assert custom_action(bridge, ACTION_SET_INDEXING, 0) == 0
        assert custom_action(bridge, ACTION_SET_INDEXING, 1) == 1
        for name, data in expected.items():
            native_put(bridge, '/' + name, data)
        bridge.flush_volume()
    assert_root_index(image, profile, indexed=True, leaf_names=COLLISION_FILES)
    return image, driver, expected


def test_native_indexed_fixture(folder, profile):
    image, driver, expected = build_native_indexed_fixture(folder, profile)
    with closing(HandlerBridge(image, driver, read_only=True)) as bridge:
        native_check(bridge, expected)
    host_check(image, expected)
    fault_test = Path(__file__).with_name('indexed-transaction')
    if fault_test.is_file():
        subprocess.run([fault_test, image, '/' + FIXTURE_NAMES[0], hdf.CHECK],
                       check=True, timeout=180)

    old, renamed = FIXTURE_NAMES[-1], 'HoSt-Renamed.Dat'
    host_write(image, 'mv', '/' + old, '/' + renamed)
    expected[renamed] = expected.pop(old)
    assert_root_index(image, profile, indexed=False)
    removed = FIXTURE_NAMES[len(FIXTURE_NAMES) // 2]
    host_write(image, 'rm', '/' + removed)
    del expected[removed]
    added = 'HoSt-Added.Dat'
    expected[added] = b'Host payload\x00\xff'
    local = folder / 'host-payload'
    local.write_bytes(expected[added])
    host_write(image, 'put', local, '/' + added)
    assert_root_index(image, profile, indexed=False)
    host_check(image, expected)

    # Reopen the plain chain with the original handler, then reindex it in
    # bounded steps and make another native write through the rebuilt index.
    with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
        assert custom_action(bridge, ACTION_SET_INDEXING, 0) == 1
        native_check(bridge, expected)
        native_reindex(bridge)
        assert_root_index(image, profile, indexed=True)
        added = 'NaTiVe-After-Host.Dat'
        expected[added] = b'Native payload after host write\n'
        native_put(bridge, '/' + added, expected[added])
        bridge.flush_volume()
    assert_root_index(image, profile, indexed=True)
    with closing(HandlerBridge(image, driver, read_only=True)) as bridge:
        native_check(bridge, expected)
    host_check(image, expected)
    print(f'PASS native {profile} to PFS3 conversion, host writes, native reindex and reopen', flush=True)


def test_two_level_index(folder):
    image = folder / 'two-level.hdf'
    driver = create_image(image, hdf.CLASSIC, size=64)
    names = [f'Native-Entry-{i:04d}-MixedCase.Dat' for i in range(3800)]
    expected = dict.fromkeys(names, b'Native payload')
    expected.update(COLLISION_FILES)
    with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
        assert custom_action(bridge, ACTION_SET_INDEXING, 1) == 1
        for name, data in expected.items():
            native_put(bridge, '/' + name, data)
        bridge.flush_volume()
    anchor_offset = assert_root_index(image, hdf.CLASSIC, indexed=True, anchor_tag=IXT_ROOT,
                                      leaf_names=COLLISION_FILES)
    # A native node's first stored key is not a lookup boundary and can be
    # above the second key. The native and host readers below must still agree.
    with image.open('r+b') as disk:
        disk.seek(anchor_offset + 22)
        count, _, _, second_key = struct.unpack('>HIII', disk.read(14))
        assert count > 1 and second_key < 0xffffffff
        disk.seek(anchor_offset + 24)
        disk.write(struct.pack('>I', 0xffffffff))
    samples = (names[0], names[len(names) // 2], names[-1], *COLLISION_FILES)
    with closing(HandlerBridge(image, driver, read_only=True)) as bridge:
        native_check(bridge, expected, read_names=samples)
    host_check(image, expected, read_names=samples)
    removed = 'Collision-AZ.Dat'
    host_write(image, 'rm', '/' + removed.swapcase())
    del expected[removed]
    remaining = [name for name in samples if name != removed]
    assert_root_index(image, hdf.CLASSIC, indexed=False)
    with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
        native_check(bridge, expected, read_names=remaining)
        native_reindex(bridge)
    assert_root_index(image, hdf.CLASSIC, indexed=True, anchor_tag=IXT_ROOT)
    host_check(image, expected, read_names=remaining)
    print('PASS native two-level PFS3 index, collision lookup, host delete and native reindex', flush=True)


def test_hard_link_guard(folder):
    image = folder / 'hard-links.hdf'
    driver = create_image(image, hdf.CLASSIC)
    payload = b'Native hard link payload'
    with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
        native_put(bridge, '/master', payload)
        target, error = bridge.locate(0, 'master')
        assert target, error
        try:
            with bridge._lock:
                _, name = bridge._alloc_bstr('alias')
                packet, _ = bridge.launcher.send_packet(bridge.state, ACTION_MAKE_LINK,
                                                        [0, name, target, 0])
                reply = bridge._run_until_reply(packet, 'create hard link')
                assert reply is not None and reply[0], reply
        finally:
            bridge.free_lock(target)
        bridge.flush_volume()

    for indexed in (False, True):
        if indexed:
            with closing(HandlerBridge(image, driver, read_only=False)) as bridge:
                assert custom_action(bridge, ACTION_SET_INDEXING, 1) == 1
                bridge.flush_volume()
        before = image_digest(image)
        for name in ('/master', '/alias'):
            result = subprocess.run([hdf.BIN / 'pfs3rw', 'rm', image, name, '--partition', '1'],
                                    capture_output=True, text=True, timeout=30)
            assert result.returncode and 'linked or special object' in result.stderr, result
            assert image_digest(image) == before
        with closing(HandlerBridge(image, driver, read_only=True)) as bridge:
            assert bridge.read_file('/master', len(payload), 0) == payload
            assert bridge.read_file('/alias', len(payload), 0) == payload
    print('PASS classic and indexed host removal guards preserve a native hard link', flush=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as scratch:
        for name in hdf.PROFILES:
            test_profile(Path(scratch), name)
        for name in (hdf.CLASSIC, hdf.LARGE_FILE):
            test_native_indexed_fixture(Path(scratch), name)
        test_hard_link_guard(Path(scratch))
        test_two_level_index(Path(scratch))
