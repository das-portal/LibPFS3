#!/usr/bin/env python3
"""Tests only newly-created, disposable image files; never accepts a user HDF."""
import fcntl
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RW, RO = ROOT / 'pfs3rw', ROOT / 'pfs3tool'

def run(args, ok=True):
    result = subprocess.run([str(a) for a in args], capture_output=True, timeout=15)
    assert (result.returncode == 0) == ok, (args, result.returncode, result.stderr)
    return result

with tempfile.TemporaryDirectory(prefix='libpfs3-locks-') as directory:
    root = Path(directory)
    image, host = root / 'disk.img', root / 'payload'
    host.write_bytes(b'test payload')
    run([RW, 'format', image, '8'])
    original = hashlib.sha256(image.read_bytes()).digest()
    with image.open('rb') as held:
        fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
        for args in ([RW,'put',image,host,'/f'], [RW,'verify',image],
                     [RW,'recover',image], [RO,'info',image,'--raw']):
            result = run(args, False)
            assert b'locked' in result.stderr
        assert hashlib.sha256(image.read_bytes()).digest() == original
        print('PASS exclusive lock blocks direct writer, readers and recovery without changes')
        fcntl.flock(held, fcntl.LOCK_UN)
        fcntl.flock(held, fcntl.LOCK_SH | fcntl.LOCK_NB)
        run([RO,'info',image,'--raw'])
        run([RW,'verify',image])
        run([RW,'put',image,host,'/f'], False)
        print('PASS shared readers coexist; shared reader blocks writer')
    run([RW,'put',image,host,'/f'])
    assert run([RW,'cat',image,'/f']).stdout == host.read_bytes()
    run([RW,'recover',image])
    print('PASS writer succeeds after release; read-only cat and verify work')
    before = image.read_bytes()
    run([RW,'format',image,'8'], False)
    assert image.read_bytes() == before
    print('PASS formatter refuses existing image instead of overwriting it')
    os.link(image, root / 'hard.img')
    run([RW,'put',image,host,'/blocked'], False)
    run([RO,'info',root/'hard.img','--raw'], False)
    (root/'hard.img').unlink()
    (root/'sym.img').symlink_to(image)
    run([RW,'put',root/'sym.img',host,'/blocked'], False)
    run([RO,'info',root/'sym.img','--raw'], False)
    assert image.read_bytes() == before
    print('PASS hardlink and symlink aliases refused')
    journal=Path(str(image)+'.pfs3-undo')
    assert journal.stat().st_size == 0
    journal.unlink()
    journal.symlink_to(host)
    run([RW,'recover',image], False)
    assert host.read_bytes() == b'test payload' and image.read_bytes() == before
    print('PASS unsafe sidecar symlink refused without altering its target')
print('PASS 6 lock/identity groups')
