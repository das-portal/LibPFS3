#!/usr/bin/env python3
"""Actual kernel/libfuse regression. Creates its own disposable image only.
Returns 77 if FUSE is unavailable; failures return nonzero. Never accepts HDF input.
"""
import errno
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
ROOT=Path(__file__).resolve().parents[1]

def run(*args, ok=True):
    p=subprocess.run([str(a) for a in args],capture_output=True,timeout=30)
    if (p.returncode==0)!=ok: raise RuntimeError((args,p.returncode,p.stderr.decode(errors='replace')))
    return p

def main():
    if not Path('/dev/fuse').exists() or not shutil.which('fusermount3'):
        print('SKIP: real FUSE mount requires /dev/fuse and fusermount3')
        return 77
    if not (ROOT/'fusepfs3').is_file():
        raise RuntimeError('Build the real fusepfs3 executable with libfuse3-dev first')
    base=Path(tempfile.mkdtemp(prefix='libpfs3-mounted-'))
    mount=base/'mount';mount.mkdir();image=base/'disposable.img'
    process=None; log=None
    try:
        run(ROOT/'pfs3rw','format',image,'192','MOUNTTEST')
        log=(base/'fuse.log').open('w+')
        process=subprocess.Popen([str(ROOT/'fusepfs3'),'--read-write','--no-backup',str(image),str(mount)],stdout=log,stderr=subprocess.STDOUT)
        for _ in range(200):
            if os.path.ismount(mount): break
            if process.poll() is not None: raise RuntimeError('fusepfs3 exited before mounting')
            time.sleep(.05)
        else: raise RuntimeError('mount startup timed out')
        # A mounted instance holds the very same lock that direct tools honour.
        run(ROOT/'pfs3rw','recover',image,ok=False)
        (mount/'nested').mkdir()
        victim=mount/'victim'
        victim.write_bytes(b'original')
        bad=mount/'nested'/'foreign:victim'
        def reject(action):
            try:
                action()
            except OSError as error:
                if error.errno != errno.EINVAL: raise
            else:
                raise AssertionError("invalid colon path accepted")
            assert victim.read_bytes()==b'original'
        reject(lambda: bad.write_bytes(b'changed'))
        reject(lambda: os.truncate(bad,0))
        reject(lambda: os.replace(bad,mount/'movedbad'))
        reject(lambda: os.replace(victim,bad))
        reject(lambda: bad.unlink())
        reject(lambda: (mount/'MOUNTTEST:victim').read_bytes())
        reject(lambda: (mount/'nested'/'x:newdir').mkdir())
        assert not (mount/'newdir').exists()
        print('PASS mounted colon rejection and root payload preservation')
        f=mount/'shared';f.write_bytes(b'AAAA')
        a=os.open(f,os.O_RDWR);b=os.open(f,os.O_RDWR)
        try:
            assert os.pwrite(a,b'X',0)==1 and os.pwrite(b,b'Y',1)==1
            os.fsync(a);os.fsync(b);assert f.read_bytes()==b'XYAA'
            os.rename(f,mount/'moved')
            assert os.pwrite(a,b'Z',2)==1;assert not f.exists()
            assert (mount/'moved').read_bytes()==b'XYZA'
        finally: os.close(a);os.close(b)
        print('PASS mounted two-handle writes and rename of open file')
        (mount/'dir').mkdir();(mount/'dir'/'f').write_bytes(b'OLD')
        a=os.open(mount/'dir'/'f',os.O_RDWR)
        try:
            os.rename(mount/'dir',mount/'renamed')
            assert os.pwrite(a,b'N',0)==1
            assert (mount/'renamed'/'f').read_bytes()==b'NLD'
        finally: os.close(a)
        print('PASS mounted parent-directory rename retains open file')
        target=mount/'target';target.write_bytes(b'OLD');(mount/'temp').write_bytes(b'NEW')
        old=os.open(target,os.O_RDWR)
        try:
            os.replace(mount/'temp',target)
            assert os.pread(old,3,0)==b'OLD';assert target.read_bytes()==b'NEW'
            assert os.pwrite(old,b'X',0)==1 and os.pread(old,3,0)==b'XLD'
            assert target.read_bytes()==b'NEW'
        finally: os.close(old)
        print('PASS mounted replacement rename preserves overwritten open descriptor')
        a=os.open(target,os.O_RDWR)
        try:
            target.unlink();target.write_bytes(b'REBORN')
            assert os.pwrite(a,b'Z',0)==1;assert os.pread(a,3,0)==b'ZEW'
            assert target.read_bytes()==b'REBORN'
        finally: os.close(a)
        a=os.open(target,os.O_WRONLY|os.O_APPEND)
        try: assert os.write(a,b'!')==1
        finally: os.close(a)
        assert target.read_bytes()==b'REBORN!'
        with target.open('r+b') as handle: handle.truncate(3)
        assert target.read_bytes()==b'REB'
        print('PASS mounted unlink/recreate, append and truncate')
        blob=bytes(range(256))*1024
        host=base/'payload';host.write_bytes(blob)
        subprocess.run(['cp',str(host),str(mount/'copy')],check=True,timeout=60)
        assert hashlib.sha256((mount/'copy').read_bytes()).digest()==hashlib.sha256(blob).digest()
        print('PASS ordinary cp and payload checksum')
        expected=hashlib.sha256()
        with (mount/'large').open('wb') as out:
            for i in range(144):
                chunk=hashlib.shake_256(str(i).encode()).digest(1<<20)
                expected.update(chunk)
                assert out.write(chunk)==len(chunk)
            out.flush()
            os.fsync(out.fileno())
        run('fusermount3','-u',mount)
        assert process.wait(timeout=20)==0
        process=subprocess.Popen([str(ROOT/'fusepfs3'),str(image),str(mount)],stdout=log,stderr=subprocess.STDOUT)
        for _ in range(200):
            if os.path.ismount(mount): break
            if process.poll() is not None: raise RuntimeError('read-only remount failed')
            time.sleep(.05)
        else: raise RuntimeError('read-only remount timed out')
        with (mount/'large').open('rb') as f:
            assert hashlib.file_digest(f,'sha256').digest()==expected.digest()
        assert victim.read_bytes()==b'original'
        print('PASS 144 MiB copy and read-only remount SHA-256')
        run('fusermount3','-u',mount)
        process.wait(timeout=20)
        run(ROOT/'pfs3rw','verify',image)
        assert Path(str(image)+'.pfs3-undo').stat().st_size==0
        print('PASS unmount, read-only verification and clean journal marker')
        sys.path.insert(0, str(ROOT/'gui'))
        import hdf
        disk = base/'toolbox.hdf'
        hdf.create(disk, [('System', 16, True), ('Work', 32, False)])
        before = disk.read_bytes()
        backups = base/'backups'
        backups.mkdir()
        process = subprocess.Popen([ROOT/'fusepfs3','--partition','2','--read-write',
                                    '--backup-dir', backups, disk, mount], stdout=log, stderr=subprocess.STDOUT)
        for _ in range(300):
            if os.path.ismount(mount): break
            if process.poll() is not None: raise RuntimeError('DH1 mount failed')
            time.sleep(.05)
        else: raise RuntimeError('DH1 mount timed out')
        assert next(backups.glob('*.bak')).read_bytes()==before
        (mount/'Games').mkdir()
        (mount/'Games'/'sample').write_bytes(blob)
        run('fusermount3','-u',mount)
        assert process.wait(timeout=20)==0
        assert disk.read_bytes()[:17*hdf.MIB]==before[:17*hdf.MIB]
        hdf.verify(disk,1)
        hdf.verify(disk,2)
        run(ROOT/'pfs3tool','extract',disk,'/Games/sample',base/'out','--partition','2')
        assert (base/'out').read_bytes()==blob
        print('PASS Toolbox DH1 backup, mounted write, DH0 isolation and independent verification')
        return 0
    finally:
        if os.path.ismount(mount):
            subprocess.run(['fusermount3','-u',str(mount)],capture_output=True,timeout=15)
        if process is not None and process.poll() is None:
            process.terminate()
            try: process.wait(timeout=10)
            except subprocess.TimeoutExpired: process.kill();process.wait(timeout=10)
        if log is not None:
            log.flush();log.seek(0);print('--- fusepfs3 log ---\n'+log.read());log.close()
        if os.path.ismount(mount):
            print('PRESERVED: test mount is still active; no recursive cleanup attempted:',base,file=sys.stderr)
        else: shutil.rmtree(base)

if __name__=='__main__':
    try: sys.exit(main())
    except Exception as e: print('FAIL mounted regression:',e,file=sys.stderr);sys.exit(1)
