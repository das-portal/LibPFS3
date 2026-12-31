"""Exercise the real AmiDisk wizard, mounts, imports and verification on disposable HDFs."""
import errno
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'gui'))
from toolbox import QApplication, QFileDialog, QMessageBox, Toolbox, Wizard, STYLE, hdf


def until(condition, seconds=90):
    end = time.monotonic() + seconds
    while not condition():
        app.processEvents()
        if time.monotonic() > end:
            raise TimeoutError('AmiDisk did not complete the requested operation')
        time.sleep(.02)


def read_digest(path):
    with path.open('rb') as disk:
        return hashlib.file_digest(disk, 'sha256').hexdigest()


def cleanup(win):
    if win.process:
        if os.path.ismount(win.mount):
            subprocess.run(['fusermount3', '-u', str(win.mount)], check=True)
        if win.process.poll() is None:
            win.process.terminate()
        win.process.wait(timeout=15)


def create_with_wizard(win, path, profile, raw):
    wizard = Wizard(win)
    wizard.show()
    wizard.path.setText(str(path))
    wizard.size.setValue(64)
    wizard.layoutType.setCurrentIndex(int(raw))
    wizard.forward()
    assert wizard.stack.currentIndex() == 1
    if not raw:
        wizard.filesystem.setCurrentIndex(wizard.filesystem.findData(profile))
    wizard.forward()
    assert wizard.stack.currentIndex() == 2
    wizard.forward()
    until(lambda: not wizard.busy)
    assert wizard.result() == 1 and path.is_file()
    wizard.deleteLater()


def check_meter(win):
    st = os.statvfs(win.mount)
    block = st.f_frsize or st.f_bsize
    meter = win.parts.itemAt(win.selected).widget()
    assert meter.capacity == st.f_blocks*block
    assert meter.available == st.f_bavail*block
    assert meter.used + meter.available == meter.capacity
    assert "allocated on Linux" in win.desc.text()
    return meter.available


def open_volume(win, writable):
    assert not win.rw.isChecked()
    win.rw.setChecked(writable)
    win.mountButton.click()
    until(lambda: win.mounted)
    assert win.mountButton.text() == 'Close disk'
    assert not win.recentButton.isEnabled() and not win.openButton.isEnabled()
    assert win.navigation.isVisible() and win.explore.isEnabled()
    assert win.addFiles.isEnabled() == writable and win.addFolder.isEnabled() == writable


def close_volume(win):
    win.mountButton.click()
    until(lambda: win.process is None)
    assert win.mountButton.text() == 'Browse files' and win.openButton.isEnabled()
    assert win.recentButton.isEnabled() and not win.rw.isChecked()
    assert not win.navigation.isVisible() and not win.addFiles.isEnabled()


with tempfile.TemporaryDirectory(prefix='amidisk-gui-qual-') as folder:
    base = Path(folder)
    os.environ['XDG_CONFIG_HOME'] = folder
    app = QApplication([])
    app.setStyleSheet(STYLE)
    win = Toolbox()
    win.show()
    app.processEvents()
    win.backup = base/'Backups'
    warnings = []
    source = base/'Games'
    (source/'Sub').mkdir(parents=True)
    data = bytes(range(256))*400
    (source/'Sub'/'Readme.txt').write_bytes(data)
    file = base/'Manual.txt'
    file.write_bytes(b'AmiDisk real mount test\n')
    profiles = [('raw', hdf.CLASSIC, True), ('pfs1', hdf.CLASSIC, False),
                ('pfs2', hdf.LARGE_FILE, False), ('pfs3', hdf.INDEXED, False),
                ('pfs3-large', hdf.INDEXED_LARGE_FILE, False)]
    with patch.object(QMessageBox, 'question', return_value=QMessageBox.Yes), \
         patch.object(QMessageBox, 'warning', side_effect=lambda *args: warnings.append(str(args[-1]))):
        try:
            for name, profile, raw in profiles:
                path = base/(name+'.hdf')
                create_with_wizard(win, path, profile, raw)
                with patch.object(QFileDialog, 'getOpenFileName', return_value=(str(path), '')):
                    win.openButton.click()
                assert win.image == path
                if not raw:
                    assert len(win.volumes) == 2
                    win.select(1)
                idx = win.idx
                before = read_digest(path)
                open_volume(win, False)
                initial_available = check_meter(win)
                try:
                    (win.mount/'must-not-write').write_bytes(b'wrong')
                except OSError as exc:
                    assert exc.errno in (errno.EROFS, errno.EACCES, errno.EPERM), exc
                else:
                    raise AssertionError('Read-only GUI mount accepted a write')
                close_volume(win)
                assert read_digest(path) == before
                open_volume(win, True)
                assert check_meter(win) == initial_available
                with patch.object(QFileDialog, 'getExistingDirectory', return_value=str(source)):
                    win.addFolder.click()
                until(lambda: not win.busy)
                assert (win.mount/'Games'/'Sub'/'Readme.txt').read_bytes() == data
                with patch.object(QFileDialog, 'getOpenFileNames', return_value=([str(file)], '')):
                    win.addFiles.click()
                until(lambda: not win.busy)
                assert (win.mount/file.name).read_bytes() == file.read_bytes()
                after_copy = check_meter(win)
                assert after_copy < initial_available
                # Changes made outside AmiDisk must update the meter without navigating.
                external = win.mount/'external.bin'
                external.write_bytes(b'x' * (1024*1024))
                win.last_usage_refresh = 0
                win.poll()
                after_external = check_meter(win)
                assert after_external < after_copy
                external.unlink()
                win.last_usage_refresh = 0
                win.poll()
                assert check_meter(win) > after_external
                games = next(win.files.item(i) for i in range(win.files.count()) if win.files.item(i).text() == 'Games')
                assert not games.icon().isNull()
                win.enter(games)
                assert win.location.text() == '/Games'
                win.up.click()
                assert win.location.text() == '/'
                close_volume(win)
                assert win.idx == idx
                win.check.click()
                until(lambda: not win.busy)
                assert 'passed' in win.note.text()
                after = read_digest(path)
                open_volume(win, False)
                check_meter(win)
                assert (win.mount/'Games'/'Sub'/'Readme.txt').read_bytes() == data
                assert (win.mount/file.name).read_bytes() == file.read_bytes()
                close_volume(win)
                assert read_digest(path) == after
                hdf.verify(path, idx)
                journal = Path(str(path)+'.pfs3-undo')
                assert journal.exists() and journal.stat().st_size == 0
                assert not win.backup.exists()
                assert not warnings, warnings
                print(f'PASS {name}: wizard, open, read-only protection, copy files/folders, navigation, verify, remount, data, usage meters and journal', flush=True)
            # A stale recent entry must disappear without touching other images.
            path.unlink()
            win.recentMenu.aboutToShow.emit()
            assert str(path) not in win.recent and len(win.recent) == 4
            print('PASS recent image deletion after real HDF workflows', flush=True)
        finally:
            cleanup(win)
            win.close()
