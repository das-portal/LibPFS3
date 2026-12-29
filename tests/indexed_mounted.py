"""Exercise real mounted I/O on both indexed profiles using disposable HDFs."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'gui'))
import hdf


def mount(image, target, read_only):
    log = target.parent / 'fuse.log'
    with log.open('w') as stream:
        options = ['--read-only'] if read_only else ['--read-write', '--no-backup']
        child = subprocess.Popen([ROOT / 'fusepfs3', *options, image, target],
                                 stdout=stream, stderr=subprocess.STDOUT)
    for _ in range(200):
        if os.path.ismount(target):
            return child
        if child.poll() is not None:
            raise RuntimeError(log.read_text())
        time.sleep(.05)
    child.terminate()
    child.wait(timeout=10)
    raise RuntimeError('mount timeout: ' + log.read_text())


def unmount(child, target):
    try:
        if os.path.ismount(target):
            subprocess.run(['fusermount3', '-u', target], check=True, timeout=30)
        if child.wait(timeout=30):
            raise RuntimeError('FUSE process exited unsuccessfully')
    finally:
        if child.poll() is None:
            child.terminate()
            child.wait(timeout=10)


def data(i):
    return hashlib.sha256(str(i).encode()).digest() * (1 + i % 17)


def run(profile):
    with tempfile.TemporaryDirectory(prefix='indexed-mounted-') as temp:
        base = Path(temp)
        image = base / 'indexed.hdf'
        where = base / 'mount'
        where.mkdir()
        hdf.create(image, [('Mounted', 64, False)], profile=profile)
        child = mount(image, where, False)
        ref = {}
        try:
            directory = where / 'Games'
            directory.mkdir()
            for i in range(500):
                name = f'Game-{i:04}.dat'
                content = data(i)
                (directory / name).write_bytes(content)
                ref[name] = content
            for i in range(0, 500, 3):
                name = f'Game-{i:04}.dat'
                (directory / name).unlink()
                del ref[name]
            for i in range(1, 500, 9):
                name = f'Game-{i:04}.dat'
                dest = f'Moved-{i:04}.dat'
                (directory / name).rename(directory / dest)
                ref[dest] = ref.pop(name)
            assert set(os.listdir(directory)) == set(ref)
            for name, content in ref.items():
                assert (directory / name).read_bytes() == content
            os.sync()
        finally:
            unmount(child, where)
        hdf.verify(image, 1)
        child = mount(image, where, True)
        try:
            assert set(os.listdir(where / 'Games')) == set(ref)
            for name, content in ref.items():
                assert (where / 'Games' / name).read_bytes() == content
        finally:
            unmount(child, where)
        hdf.verify(image, 1)
        print(f'PASS actual indexed FUSE {profile}: {len(ref)} retained files', flush=True)


if __name__ == '__main__':
    if not Path('/dev/fuse').exists() or not shutil.which('fusermount3'):
        print('SKIP no kernel FUSE mount support')
        sys.exit(77)
    for profile in (hdf.INDEXED, hdf.INDEXED_LARGE_FILE):
        run(profile)
