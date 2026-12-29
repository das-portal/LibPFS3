"""Optional native 68k smoke for the embedded handlers in newly created HDFs.

Build the regular host tools/checker first. In a Python 3.12 virtualenv install
amifuse==1.0.1, amitools[vamos]==0.9.1, machine68k==0.5.2, greenlet==3.5.6
and fusepy==3.0.1, then run this script. A kernel FUSE mount is unnecessary.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from amifuse.fuse_fs import HandlerBridge

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'gui'))
import hdf


def test_profile(folder, profile):
    image = folder / (profile + '.hdf')
    driver = folder / (profile + '.handler')
    hdf.create(image, [('AmiTest', 16, True)], profile=profile)
    rdbtool = Path(sys.executable).with_name('rdbtool')
    subprocess.run([rdbtool, '-r', image, 'fsget', '0', driver], check=True)
    bundled = (hdf.HERE / 'handlers' / hdf.HANDLERS[profile][0]).read_bytes()
    assert driver.read_bytes() == bundled

    bridge = HandlerBridge(image, driver, read_only=False)
    try:
        lock, _ = bridge.locate(0, '')
        assert lock, 'The native handler could not open the volume root'
        bridge.free_lock(lock)
        if profile == hdf.LARGE_FILE:
            # ACTION_SET_LARGEFILE with a zero enable value queries the flag.
            with bridge._lock:
                packet, _ = bridge.launcher.send_packet(bridge.state, 2223, [hdf.PFS2, 0])
                assert bridge._run_until_replies()
                assert (bridge.mem.r32(packet + 12), bridge.mem.r32(packet + 16)) == (hdf.END, 1)
        handle, _ = bridge.open_file('/example', os.O_WRONLY | os.O_CREAT | os.O_TRUNC)
        assert bridge.write_handle(handle, b'native write') == 12
        bridge.close_file(handle)
        bridge.flush_volume()
        assert bridge.read_file('/example', 12, 0) == b'native write'
    finally:
        bridge.close()
    hdf.verify(image, 1)
    print(f'PASS embedded {profile} handler, native mount, file write and read')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as scratch:
        for name in hdf.PROFILES:
            test_profile(Path(scratch), name)
