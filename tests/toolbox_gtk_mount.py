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

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'gui'))
import toolbox_gtk as gui
from toolbox_gtk import Application, Gtk, GLib, Gio, Toolbox, Wizard, PROFILES, hdf


def until(condition, seconds=90):
    end = time.monotonic() + seconds
    while not condition():
        context = GLib.MainContext.default()
        while context.pending():
            context.iteration(False)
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
    created = []
    wizard = Wizard(win, created.append)
    wizard.present()
    wizard.path.set_text(str(path))
    wizard.size.set_value(64)
    wizard.layoutType.set_selected(int(raw))
    wizard.forward()
    assert wizard.step == 1
    if not raw:
        wizard.filesystem.set_selected(PROFILES.index(profile))
    wizard.forward()
    assert wizard.step == 2
    wizard.forward()
    until(lambda: not wizard.busy)
    assert created == [path] and path.is_file()


def check_meter(win):
    st = os.statvfs(win.mount)
    block = st.f_frsize or st.f_bsize
    meter = win.tiles[win.selected]
    assert meter.capacity == st.f_blocks*block
    assert meter.available == st.f_bavail*block
    assert meter.used + meter.available == meter.capacity
    assert "allocated on Linux" in win.desc.get_text()
    return meter.available


def open_volume(win, writable):
    assert not win.rw.get_active()
    win.rw.set_active(writable)
    win.mountButton.emit('clicked')
    until(lambda: win.mounted)
    assert win.mountButton.get_label() == 'Close disk'
    assert not win.recentButton.get_sensitive() and not win.openButton.get_sensitive()
    assert win.navigation.get_visible() and win.explore.get_sensitive()
    assert win.addFiles.get_sensitive() == writable and win.addFolder.get_sensitive() == writable


def close_volume(win):
    win.mountButton.emit('clicked')
    until(lambda: win.process is None)
    assert win.mountButton.get_label() == 'Browse files' and win.openButton.get_sensitive()
    assert win.recentButton.get_sensitive() and not win.rw.get_active()
    assert not win.navigation.get_visible() and not win.addFiles.get_sensitive()


with tempfile.TemporaryDirectory(prefix='amidisk-gui-qual-') as folder:
    base = Path(folder)
    os.environ['XDG_CONFIG_HOME'] = folder
    app = Application()
    app.register(None)
    win = Toolbox(app)
    win.present()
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
    with patch.object(gui, 'confirm', side_effect=lambda owner,title,text,yes: yes()), \
         patch.object(gui, 'warning', side_effect=lambda *args: warnings.append(str(args[-1]))):
        try:
            for name, profile, raw in profiles:
                path = base/(name+'.hdf')
                create_with_wizard(win, path, profile, raw)
                with patch.object(gui, 'choose_paths', side_effect=lambda owner,title,action,done,**kw:done([path])):
                    win.openButton.emit('clicked')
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
                with patch.object(gui, 'choose_paths', side_effect=lambda owner,title,action,done,**kw:done([source])):
                    win.addFolder.emit('clicked')
                until(lambda: not win.busy)
                assert (win.mount/'Games'/'Sub'/'Readme.txt').read_bytes() == data
                with patch.object(gui, 'choose_paths', side_effect=lambda owner,title,action,done,**kw:done([file])):
                    win.addFiles.emit('clicked')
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
                games = win.files.get_child_at_index(0)
                assert games.filename == 'Games'
                assert isinstance(games.get_child().get_first_child(),Gtk.Image)
                win.files.emit('child-activated',games)
                assert win.location.get_text() == '/Games'
                win.up.emit('clicked')
                assert win.location.get_text() == '/'
                close_volume(win)
                assert win.idx == idx
                win.check.emit('clicked')
                until(lambda: not win.busy)
                assert 'passed' in win.note.get_text()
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
            large = base/'large.hdf'
            hdf.create(large,[('Work',32767,False),('WHDLoad',32768,False)])
            assert win.load(large,1)
            open_volume(win,True)
            check_meter(win)
            assert win.tiles[win.selected].capacity>31*(1<<30)
            assert win.tiles[win.selected].available>0
            with patch.object(gui,'choose_paths',side_effect=lambda owner,title,action,done,**kw:done([source])):
                win.addFolder.emit('clicked')
            until(lambda:not win.busy)
            assert (win.mount/'Games'/'Sub'/'Readme.txt').read_bytes()==data
            try:
                gui.import_items(win.mount,win.folder,[source])
            except FileExistsError:
                pass
            else:
                raise AssertionError('Duplicate folder accepted')
            close_volume(win)
            assert win.load(large,0)
            open_volume(win,False)
            assert not (win.mount/'Games').exists()
            close_volume(win)
            hdf.verify(large,1)
            hdf.verify(large,2)
            assert not win.backup.exists()
            backup=base/'readonly.bak'
            hdf.create(backup,[('Backup',16,False)],raw=True)
            assert win.load(backup)
            assert not win.rw.get_sensitive()
            open_volume(win,False)
            close_volume(win)
            assert not win.rw.get_sensitive()
            assert not warnings,warnings
            print('PASS GTK4 64 GiB two-partition image, duplicate refusal, partition isolation and backup read-only guard',flush=True)
            # A stale recent entry must disappear without touching other images.
            path.unlink()
            win.history()
            assert str(path) not in win.recent and len(win.recent) == 6
            print('PASS recent image deletion after real GTK4 HDF workflows', flush=True)
        finally:
            cleanup(win)
            win.close()
