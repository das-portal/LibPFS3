"""Validate the installed binaries and creator as an ordinary user (no source tree)."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import shutil

sys.path.insert(0, "/usr/lib/amidisk")
import hdf

assert str(hdf.HERE) == "/usr/lib/amidisk"
assert str(hdf.BIN) == "/usr/bin"
assert os.getuid() != 0
data = bytes(range(256)) * 8192
expected = hashlib.sha256(data).hexdigest()

def run(*args):
    subprocess.run(args, check=True, timeout=120)

def mounted(image, mount, writable, fn):
    cmd = ["/usr/bin/fusepfs3", "--partition", "1"]
    if writable:
        cmd += ["--read-write", "--no-backup"]
    child = subprocess.Popen(cmd + [str(image), str(mount)])
    try:
        for _ in range(200):
            if os.path.ismount(mount):
                break
            if child.poll() is not None:
                raise RuntimeError(f"mount exited {child.returncode}")
            time.sleep(.05)
        else:
            raise RuntimeError("mount did not become active")
        fn(mount)
    finally:
        if os.path.ismount(mount):
            run("fusermount3", "-u", str(mount))
        if child.poll() is None:
            try:
                child.wait(timeout=15)
            except subprocess.TimeoutExpired:
                child.terminate()
                child.wait(timeout=10)
        assert child.returncode == 0, child.returncode
        assert not os.path.ismount(mount)

def write(mount):
    (mount / "QA").mkdir()
    (mount / "QA" / "Data.bin").write_bytes(data)
    assert hashlib.sha256((mount / "QA" / "Data.bin").read_bytes()).hexdigest() == expected
    (mount / "QA" / "Data.bin").rename(mount / "QA" / "Renamed.bin")

def read(mount):
    assert hashlib.sha256((mount / "QA" / "Renamed.bin").read_bytes()).hexdigest() == expected
    try:
        (mount / "ShouldFail").write_bytes(b"x")
    except OSError:
        pass
    else:
        raise AssertionError("read-only mount unexpectedly accepted a write")

for profile in hdf.PROFILES:
    root = Path(tempfile.mkdtemp(prefix="libpfs3-installed-"))
    mnt = root / "mnt"
    mnt.mkdir()
    try:
        image = root / "fixture.hdf"
        hdf.create(image, [("Test", 64, False)], profile=profile)
        hdf.verify(image, 1)
        mounted(image, mnt, True, write)
        hdf.verify(image, 1)
        actual = subprocess.check_output(["/usr/bin/pfs3rw", "cat", str(image),
                                          "/QA/Renamed.bin", "--partition", "1"], timeout=120)
        assert hashlib.sha256(actual).hexdigest() == expected
        mounted(image, mnt, False, read)
        hdf.verify(image, 1)
        journal = Path(str(image) + ".pfs3-undo")
        assert not journal.exists() or journal.stat().st_size == 0
        print(f"PASS installed {profile}: native handler embedded, write/move, unmount, bytes, RO remount, both checkers", flush=True)
    finally:
        if not os.path.ismount(mnt):
            shutil.rmtree(root)
        else:
            print("PRESERVED active test mount", root, file=sys.stderr)
