"""Generate disposable images. Independently decode RDB chains and checksums."""
from pathlib import Path
import sys
import struct
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'gui'))
import hdf


def rejected(path, rows, **kw):
    try:
        hdf.create(path, rows, **kw)
    except (ValueError, FileExistsError):
        return
    raise AssertionError('Unexpected format success')


with tempfile.TemporaryDirectory() as d:
    base = Path(d)
    raw = base/'single.hdf'
    rows = [('Data', 16, False)]
    hdf.create(raw, rows, raw=True)
    hdf.run(hdf.BIN/'pfs3rw', 'put', raw, __file__, '/example')
    assert hdf.run(hdf.BIN/'pfs3rw', 'cat', raw, '/example') == Path(__file__).read_text()
    hdf.verify(raw, 'raw')
    rejected(raw, rows)
    big = base/'large.hdf'
    hdf.create(big, [('Work', 4095, True)])
    assert big.stat().st_size == 4096*hdf.MIB
    hdf.run(hdf.BIN/'pfs3rw', 'put', big, __file__, '/example')
    hdf.verify(big, 1)
    with big.open('r+b') as f:
        f.seek(hdf.MIB+1024+524)
        f.write(b'\x40')  # root continuation cluster incorrectly marked free
    try:
        hdf.run(hdf.CHECK, '--partition', '1', big)
    except ValueError:
        pass
    else:
        raise AssertionError('corrupt root continuation accepted')
    disk = base/'dual.hdf'
    rejected(disk, rows+rows)
    rejected(disk, [('bad:name', 8, False)])
    rejected(disk, rows, hardware=True)
    rejected(disk, rows, handler=__file__)
    undo = Path(str(disk)+'.pfs3-undo')
    undo.touch()
    rejected(disk, rows)
    undo.unlink()
    # Synthetic container fixture, never executed.
    fixture = base/'handler'
    payload = (b'\0\0\x03\xf3$VER: pfs3aio 19.2\0'+bytes(range(256))*4).ljust(1100,b'\0')
    fixture.write_bytes(payload)
    hdf.create(disk, [('System', 16, True), ('Work', 32, False)], handler=fixture, hardware=True)
    with disk.open('rb') as f:
        def block(n, tag):
            f.seek(n*512)
            data = f.read(512)
            assert data[:4] == tag
            words = struct.unpack('>128I', data)
            assert sum(words[:words[1]]) % (1<<32) == 0
            return words, data
        r, _ = block(0,b'RDSK')
        a, _ = block(r[7],b'PART')
        b, _ = block(a[4],b'PART')
        assert a[5]==1 and b[5]==0 and b[4]==0xffffffff
        assert a[41]==4 and a[42]+1==b[41] and b[42]+1==r[16]
        assert (b[42]+1)*r[17]*r[18]*512==disk.stat().st_size
        fs, _ = block(r[8],b'FSHD')
        assert fs[8]==a[48]==b[48]==0x50465303
        n, code = fs[18], b''
        while n!=0xffffffff:
            seg, data = block(n,b'LSEG')
            code += data[20:]
            n = seg[4]
            assert len(code)<=len(payload)+491
        assert code[:len(payload)]==payload
print('PASS raw, 4 GiB, metadata corruption, no overwrite, handler and RDB checks')

# Exercise the last bitmap indexes without physically allocating 63 GiB.
with tempfile.TemporaryDirectory() as d:
    whd = Path(d)/'WHDLoad.hdf'
    rejected(whd, [('TooLarge',65536,False)])
    rejected(whd, [('Hardware',8192,False)], hardware=True, handler=__file__)
    hdf.create(whd, [('WHDLoad',65535,False)], first_device=1)
    assert whd.stat().st_size == 64*(1<<30)
    assert hdf.run(hdf.BIN/'fusepfs3','--probe',whd).startswith('1\tDH1\t')
    with whd.open('r+b') as f:
        disk = struct.unpack('>128I',f.read(512))
        part = struct.unpack('>128I',f.read(512))
        assert disk[16:19]==(65536,128,16)
        assert part[35]==16 and part[37]==128 and part[41:43]==(1,65535)
        assert part[5]==0
        root = hdf.MIB+1024
        f.seek(root+52)
        first = 1+int.from_bytes(f.read(4),'big')
        f.seek(root+76)
        f.write(struct.pack('>I',63*(1<<30)//512//32))
    data = Path(d)/'payload'
    data.write_bytes(bytes(range(256))*1024)
    hdf.run(hdf.BIN/'pfs3rw','put',whd,data,'/WHDLoad-test')
    with whd.open('rb') as f:
        f.seek(hdf.MIB+first*512+63*(1<<30))
        assert f.read(data.stat().st_size)==data.read_bytes()
    out = Path(d)/'out'
    hdf.run(hdf.BIN/'pfs3tool','extract',whd,'/WHDLoad-test',out,'--partition','1')
    assert out.read_bytes()==data.read_bytes()
    hdf.verify(whd,1)
    with whd.open('r+b') as f:
        f.seek(root+96+64*4)
        f.write(bytes(4))
    try:
        hdf.run(hdf.CHECK,'--partition','1',whd)
    except ValueError as exc:
        assert 'bitmap index sequence 64' in str(exc), exc
    else:
        raise AssertionError('missing high bitmap index accepted')
print('PASS 64 GiB WHDLoad RDB, physical payload above 63 GiB, high index corruption')
