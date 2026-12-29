"""Exercise the actual Qt mount controls and folder importer on disposable media."""
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'gui'))
from toolbox import QApplication, QMessageBox, Toolbox, hdf, import_items


def until(condition):
    end = time.monotonic()+350
    while not condition():
        app.processEvents()
        if time.monotonic() > end:
            raise TimeoutError('Qt mount transition timed out')
        time.sleep(.05)


with tempfile.TemporaryDirectory() as folder:
    base = Path(folder)
    os.environ['XDG_CONFIG_HOME'] = folder
    app = QApplication([])
    win = Toolbox()
    win.show()
    disk = base/'Amiga1200.hdf'
    hdf.create(disk, [('Work', 32767, False), ('WHDLoad', 32768, False)])
    win.load(disk)
    win.backup = base/'Backups'
    win.select(1)
    assert not win.rw.isChecked()
    src = base/'Games'
    src.mkdir()
    data = bytes(range(256))*1000
    (src/'Game').write_bytes(data)
    QMessageBox.question = lambda *args: QMessageBox.Yes
    try:
        win.rw.setChecked(True)
        win.toggle()
        until(lambda:win.mounted)
        assert not win.backup.exists()
        assert shutil.disk_usage(win.mount).total > 31*(1<<30)
        import_items(win.mount, win.folder, [src])
        try:
            import_items(win.mount, win.folder, [src])
        except FileExistsError:
            pass
        else:
            raise AssertionError('duplicate folder accepted')
        win.refresh()
        assert win.files.count(), (win.note.text(), os.listdir(win.mount))
        assert win.files.item(0).text()=='Games'
        win.enter(win.files.item(0))
        assert win.files.item(1).text()=='Game'
        win.toggle()
        until(lambda:win.process is None)
        assert win.idx=='2' and not win.rw.isChecked()
        win.toggle()
        until(lambda:win.mounted)
        assert (win.mount/'Games'/'Game').read_bytes()==data
        win.toggle()
        until(lambda:win.process is None)
        hdf.verify(disk, 2)
        journal = Path(str(disk)+'.pfs3-undo')
        assert journal.exists() and journal.stat().st_size == 0
        assert not win.backup.exists()
        print('PASS Qt writable mount leaves no full-image backup and keeps clean journal marker')
        print('PASS Qt writable mount, folder import, duplicate refusal, browse and read-only remount')
    finally:
        if win.process:
            if os.path.ismount(win.mount):
                subprocess.run(['fusermount3','-u',win.mount], check=True)
            win.process.terminate()
            win.process.wait(timeout=10)
