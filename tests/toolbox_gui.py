"""Offscreen Qt UI regression. No FUSE, image writes, or real user settings."""
import os
from pathlib import Path
import sys
import tempfile
from unittest.mock import Mock, patch
from types import SimpleNamespace

os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'gui'))
from toolbox import QApplication, QSettings, Toolbox, Wizard, QIcon, STYLE, browser_icon, hdf, UsageTile


def fake_run(*args):
    if '--probe' in args:
        return '1\tDH0\tx\t16777216\n2\tDH1\tx\t33554432'
    if 'info' in args:
        blocks = 32768 if args[-1]=='1' else 65536
        return (f'Volume name: Games\nVolume logical blocks: {blocks} blocks\n'
                'Free blocks: 10000\nAlways-free reserve: 64\n'
                'Filesystem block: 512 bytes\nOptions: HARDDISK\nRoot disk type: PFS1')
    raise AssertionError(args)


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    os.environ['XDG_CONFIG_HOME'] = folder
    app = QApplication([])
    app.setStyleSheet(STYLE)
    settings = QSettings('AmiOS', 'AmiDisk')
    a, b = root/'one'/'Games.hdf', root/'two'/'Games.hdf'
    for p in (a, b):
        p.parent.mkdir()
        with p.open("wb") as disk:
            disk.truncate(48 * hdf.MIB)
    dead = root/'deleted.hdf'
    symlink = root/'alias.hdf'
    symlink.symlink_to(a)
    settings.setValue('recent', [str(dead), str(a), str(b), str(a), str(symlink)])
    settings.sync()
    empty, full = UsageTile('Empty', 8192, 8192), UsageTile('Full', 8192, -10)
    assert empty.used_fraction == 0 and full.used_fraction == 1
    full.set_usage(8192, 99999)
    assert full.used_fraction == 0
    win = Toolbox()
    win.resize(960, 720)
    win.show()
    app.processEvents()
    assert win.recent == [str(a), str(b)]
    assert win.settings.value('recent', [], type=list) == win.recent
    assert not win.mountButton.isEnabled() and not win.navigation.isVisible()
    assert win.browser.currentWidget() == win.empty
    assert str(a.parent) in win.recentMenu.actions()[0].text()
    assert str(b.parent) in win.recentMenu.actions()[1].text()
    with patch.object(hdf, 'run', side_effect=fake_run):
        win.recentMenu.actions()[1].trigger()
        assert win.image == b and win.recent == [str(b), str(a)]
        win.select(1)
        assert win.idx == '2' and win.mountButton.isEnabled()
        meter = win.parts.itemAt(1).widget()
        assert meter.capacity == 33554432 and meter.available == (10000-64)*512
        assert meter.used+meter.available == meter.capacity
        assert 'allocated on Linux' in win.desc.text() and 'virtual image capacity' in win.desc.text()
        assert not win.rw.isChecked()
        assert win.check.isEnabled() and not win.addFiles.isEnabled()
        assert win.browser.currentWidget() == win.empty
        if os.environ.get('AMIDISK_SCREENSHOTS'):
            app.processEvents()
            win.grab().save(str(Path(os.environ['AMIDISK_SCREENSHOTS'])/'amidisk-open.png'))
        a.unlink()
        # aboutToShow revalidates against the filesystem, not just initial state.
        win.recentMenu.aboutToShow.emit()
        assert win.recent == [str(b)]
        win.recentMenu.actions()[-1].trigger()
        assert win.recent == [] and win.image == b and b.exists()
        assert not win.recentMenu.actions()[0].isEnabled()
        win.load(b)
        win.select(1)
        assert win.recent == [str(b)]
    # Browse an ordinary disposable directory to test presentation only.
    win.mount = root/'browser'
    win.mount.mkdir()
    (win.mount/'Games').mkdir()
    (win.mount/'Games'/'Readme.txt').write_text('test')
    (win.mount/'Manual.pdf').touch()
    (win.mount/'Picture.png').touch()
    win.folder = Path()
    win.process = Mock()
    win.process.poll.return_value = None
    for widget in win.locked + [win.mountButton]:
        widget.setEnabled(False)
    live = SimpleNamespace(f_frsize=512, f_bsize=512, f_blocks=65536, f_bavail=9000)
    with patch('toolbox.os.path.ismount', return_value=True), patch('toolbox.os.statvfs', return_value=live):
        win.poll()
        assert win.parts.itemAt(1).widget().available == 9000*512
        live.f_bavail = 8000
        win.last_usage_refresh = 0
        win.poll()
        assert win.parts.itemAt(1).widget().available == 8000*512
        live.f_blocks = 99999  # unrelated host filesystem must never be displayed
        win.update_mounted_usage()
        assert win.parts.itemAt(1).widget().available == 8000*512
    assert win.mounted and win.mountButton.text() == 'Close disk'
    assert not win.recentButton.isEnabled() and win.explore.isEnabled()
    app.processEvents()
    assert win.browser.currentWidget() == win.files
    assert win.location.text() == '/' and not win.up.isEnabled()
    assert win.files.item(0).text() == 'Games'
    assert all(not win.files.item(i).icon().isNull() for i in range(win.files.count()))
    assert not browser_icon(win.mount/'Games').isNull()
    assert not win.addFiles.isEnabled() and not win.addFolder.isEnabled()
    if os.environ.get('AMIDISK_SCREENSHOTS'):
        win.grab().save(str(Path(os.environ['AMIDISK_SCREENSHOTS'])/'amidisk-browse.png'))
    win.enter(win.files.item(0))
    assert win.location.text() == '/Games' and win.up.isEnabled()
    assert win.files.item(1).text() == 'Readme.txt'
    win.up.click()
    assert win.location.text() == '/'
    win.rw.setChecked(True)
    win.refresh()
    assert win.addFiles.isEnabled() and win.addFolder.isEnabled()
    # No actual importer call; test the buttons use the same guarded copy path.
    with patch('toolbox.os.path.ismount', return_value=True), patch('toolbox.task') as task:
        win.copy_in([root/'input'])
        assert task.call_count == 1
        win.mountButton.setEnabled(False)
        win.copy_in([root/'input'])
        assert task.call_count == 1
    # Simulate successful unmount (actual FUSE is tested by toolbox_mount.py).
    win.rw.setChecked(False)
    win.mountButton.setEnabled(True)
    with patch.object(hdf, 'run', return_value=''):
        win.toggle()
    assert not win.mountButton.isEnabled() and not win.explore.isEnabled()
    assert win.status.text() == 'Closing…'
    for item in win.mount.iterdir():
        if item.is_dir():
            for child in item.iterdir():
                child.unlink()
            item.rmdir()
        else:
            item.unlink()
    win.log = tempfile.TemporaryFile()
    win.process.returncode = 0
    win.process.poll.return_value = 0
    with patch.object(hdf, 'run', side_effect=fake_run):
        win.poll()
    assert win.process is None and not win.mounted
    assert win.recentButton.isEnabled() and win.mountButton.text() == 'Browse files'
    win.select(0)
    assert not win.rw.isChecked() and not win.navigation.isVisible()
    assert not win.addFiles.isEnabled() and win.files.count() == 0
    # Wizard navigation and disk settings still work without creating a disk.
    wizard = Wizard(win)
    wizard.path.setText(str(root/'new.hdf'))
    wizard.games.setChecked(True)
    wizard.forward()
    assert wizard.rows == [['WHDLoad', 65535, False]] and wizard.dev(0) == 'DH1'
    assert not wizard.real.isEnabled()
    wizard.previous()
    wizard.games.setChecked(False)
    wizard.size.setValue(64)
    wizard.forward()
    wizard.append()
    wizard.remove(2)
    assert len(wizard.rows) == 2 and sum(row[1] for row in wizard.rows) == 63
    wizard.close()
    win.close()
    print('PASS recent images, usage meters, live refresh, native icons, browsing, write guards and wizard navigation')
