"""Create fresh PFS1 and PFS2 HDFs, check the 4 GiB boundary, then check each
image independently. No user images are accepted."""
from pathlib import Path
import os
import time
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'gui'))
import hdf

def mount_verify(image, directory, large):
    mount=Path(directory)/'mnt'
    mount.mkdir()
    child=subprocess.Popen([ROOT/'fusepfs3','--read-write','--no-backup',image,mount],
                           stdout=subprocess.DEVNULL)
    try:
        for _ in range(200):
            if os.path.ismount(mount):
                break
            if child.poll() is not None:
                raise RuntimeError('FUSE mount failed')
            time.sleep(0.05)
        else:
            raise RuntimeError('FUSE timeout')
        path=mount/'Renamed'
        offset=(4<<30) if large else (4<<30)-2
        with open(path,'r+b',buffering=0) as fp:
            expect=(4<<30)+10 if large else (4<<30)-1
            assert os.fstat(fp.fileno()).st_size==expect
            assert os.pwrite(fp.fileno(),b'Z',offset)==1
            assert os.pread(fp.fileno(),1,offset)==b'Z'
            os.fsync(fp.fileno())
        print('PASS actual FUSE 64-bit offset',flush=True)
    finally:
        if os.path.ismount(mount):
            subprocess.run(['fusermount3','-u',mount],check=True)
        if child.poll() is None and not os.path.ismount(mount):
            try: child.wait(timeout=10)
            except subprocess.TimeoutExpired:
                child.terminate()
                child.wait(timeout=10)
        if child.returncode not in (0,None):
            raise RuntimeError(f'FUSE exit {child.returncode}')

for profile, name in [(hdf.CLASSIC,'standard'), (hdf.LARGE_FILE,'large'),
                      (hdf.INDEXED,'standard'), (hdf.INDEXED_LARGE_FILE,'large')]:
    with tempfile.TemporaryDirectory(prefix='pfs3-boundary-') as temp:
        path=Path(temp)/'disposable.hdf'
        hdf.create(path,[('Boundary',6143,False)],profile=profile)
        subprocess.run([ROOT/'tests/largefile-boundaries',path,name],check=True,timeout=900)
        if "--mount" in sys.argv:
            mount_verify(path,temp,name=="large")
        hdf.verify(path,1)
        print(f'PASS {name} independent verification', flush=True)
