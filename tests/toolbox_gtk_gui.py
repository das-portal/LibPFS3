"""GTK4 widget, settings, wizard and usage regression; run with Xvfb."""
import os
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'gui'))
import toolbox_gtk as gui
from toolbox_gtk import Application, Toolbox, Wizard, UsageTile, Gtk, GLib, Gio, hdf


def events():
    context=GLib.MainContext.default()
    while context.pending():
        context.iteration(False)


def fake_run(*args):
    if '--probe' in args:
        return '1\tDH0\tx\t16777216\n2\tDH1\tx\t33554432'
    if 'info' in args:
        blocks=32768 if args[-1]=='1' else 65536
        return (f'Volume name: Games\nVolume logical blocks: {blocks} blocks\n'
                'Free blocks: 10000\nAlways-free reserve: 64\n'
                'Filesystem block: 512 bytes\nOptions: HARDDISK\nRoot disk type: PFS1')
    raise AssertionError(args)


with tempfile.TemporaryDirectory() as folder:
    root=Path(folder)
    os.environ['XDG_CONFIG_HOME']=folder
    a,b=root/'a'/'Games.hdf',root/'b, comma'/'Games.hdf'
    for p in (a,b):
        p.parent.mkdir()
        with p.open('wb') as f:
            f.truncate(48*hdf.MIB)
    dead=root/'deleted.hdf'
    alias=root/'alias.hdf'
    alias.symlink_to(a)
    cfg=root/'AmiOS'
    cfg.mkdir()
    (cfg/'AmiDisk.conf').write_text('[General]\nbackup='+str(root/'Backups')+'\nrecent='+str(dead)+', '+str(a)+', "'+str(b)+'", '+str(a)+', '+str(alias)+'\n')
    app=Application()
    app.register(None)
    win=Toolbox(app)
    win.present()
    events()
    assert isinstance(win.get_titlebar(),Gtk.HeaderBar)
    assert win.recent==[str(a),str(b)]
    assert win.backup==root/'Backups'
    assert gui.Settings().data['recent']==win.recent
    assert not win.mountButton.get_sensitive() and not win.navigation.get_visible()
    assert win.browser.get_visible_child_name()=='empty'
    # Exercise real GTK dialogs and cancellation, not only mocked chooser callbacks.
    selected=[]
    gui.choose_paths(win,'Open disk image',Gtk.FileChooserAction.OPEN,selected.extend,images=True)
    events()
    assert isinstance(win._chooser,Gtk.FileChooserNative)
    win._chooser.emit('response',Gtk.ResponseType.CANCEL)
    assert win._chooser is None and not selected
    gui.choose_paths(win,'Save disk image',Gtk.FileChooserAction.SAVE,selected.extend,initial=root/'new.hdf',images=True)
    events()
    assert isinstance(win._chooser,Gtk.FileChooserNative)
    win._chooser.emit('response',Gtk.ResponseType.CANCEL)
    assert win._chooser is None and not selected
    def respond(result):
        dialogs=Gtk.Window.get_toplevels()
        dialog=next(d for i in range(dialogs.get_n_items()) if isinstance((d:=dialogs.get_item(i)),Gtk.MessageDialog))
        dialog.response(result)
        events()
    accepted=[]
    gui.confirm(win,'Write confirmation','Use a disposable image?',lambda:accepted.append(True))
    respond(Gtk.ResponseType.NO)
    assert not accepted
    gui.confirm(win,'Write confirmation','Use a disposable image?',lambda:accepted.append(True))
    respond(Gtk.ResponseType.YES)
    assert accepted==[True]
    gui.warning(win,'Test warning','No image was changed')
    respond(Gtk.ResponseType.CLOSE)
    empty=UsageTile('Empty',8192,8192,False,lambda:None)
    full=UsageTile('Full',8192,-10,False,lambda:None)
    assert empty.used_fraction==0 and full.used_fraction==1
    full.set_usage(8192,99999)
    assert full.used_fraction==0
    warnings=[]
    with patch.object(gui,'warning',side_effect=lambda *a:warnings.append(a[-1])), patch.object(hdf,'run',side_effect=fake_run):
        win.open_recent(b)
        assert win.image==b and win.recent==[str(b),str(a)]
        win.tiles[1].emit('clicked')
        assert win.idx=='2' and win.mountButton.get_sensitive()
        assert win.tiles[1].capacity==33554432
        assert win.tiles[1].available==(10000-64)*512
        assert win.tiles[1].used+win.tiles[1].available==win.tiles[1].capacity
        assert 'virtual image capacity' in win.desc.get_text()
        assert 'allocated on Linux' in win.desc.get_text()
        a.unlink()
        win.history()
        assert win.recent==[str(b)]
        win.clear_history()
        assert not win.recent and b.exists()
        win.load(b,1)
        assert win.recent==[str(b)]
        assert not warnings,warnings
    win.mount=root/'browser'
    win.mount.mkdir()
    (win.mount/'Games').mkdir()
    (win.mount/'Games'/'Readme.txt').write_text('test')
    (win.mount/'Manual.pdf').touch()
    (win.mount/'Picture.png').touch()
    win.folder=Path()
    win.process=Mock()
    win.process.poll.return_value=None
    for widget in win.locked+[win.mountButton]:
        widget.set_sensitive(False)
    live=SimpleNamespace(f_frsize=512,f_bsize=512,f_blocks=65536,f_bavail=9000)
    with patch.object(os.path,'ismount',return_value=True),patch.object(os,'statvfs',return_value=live):
        win.poll()
        assert win.mounted and win.mountButton.get_label()=='Close disk'
        assert win.tiles[1].available==9000*512
        live.f_bavail=8000
        win.last_usage_refresh=0
        win.poll()
        assert win.tiles[1].available==8000*512
        live.f_blocks=99999
        win.update_mounted_usage()
        assert win.tiles[1].available==8000*512
    assert not win.recentButton.get_sensitive() and win.explore.get_sensitive()
    assert win.location.get_text()=='/' and not win.up.get_sensitive()
    assert win.files.get_child_at_index(0).filename=='Games'
    assert not win.addFiles.get_sensitive() and not win.addFolder.get_sensitive()
    win.files.emit('child-activated',win.files.get_child_at_index(0))
    assert win.location.get_text()=='/Games' and win.up.get_sensitive()
    assert win.files.get_child_at_index(1).filename=='Readme.txt'
    win.up.emit('clicked')
    assert win.location.get_text()=='/'
    win.rw.set_active(True)
    win.refresh()
    assert win.addFiles.get_sensitive() and win.addFolder.get_sensitive()
    with patch.object(os.path,'ismount',return_value=True),patch.object(gui,'task') as copy:
        win.copy_in([root/'input'])
        assert copy.call_count==1
        # Native GDK file-list drop uses the same guarded importer.
        value=SimpleNamespace(get_files=lambda:[Gio.File.new_for_path(str(root/'input'))])
        assert win.on_drop(None,value,0,0)
        assert copy.call_count==2
        win.mountButton.set_sensitive(False)
        assert not win.on_drop(None,value,0,0)
        win.copy_in([root/'input'])
        assert copy.call_count==2
    win.rw.set_active(False)
    win.mountButton.set_sensitive(True)
    with patch.object(hdf,'run',return_value=''):
        win.toggle()
    assert not win.mountButton.get_sensitive() and win.status.get_text()=='Closing…'
    for item in win.mount.iterdir():
        if item.is_dir():
            for child in item.iterdir():
                child.unlink()
            item.rmdir()
        else:
            item.unlink()
    win.log=tempfile.TemporaryFile()
    win.process.returncode=0
    win.process.poll.return_value=0
    with patch.object(hdf,'run',side_effect=fake_run):
        win.poll()
    assert win.process is None and not win.mounted and win.recentButton.get_sensitive()
    assert not win.rw.get_active() and not win.navigation.get_visible()
    wizard=Wizard(win,lambda p:None)
    wizard.present()
    events()
    wizard.path.set_text(str(root/'new.hdf'))
    wizard.games.set_active(True)
    wizard.forward()
    assert wizard.rows==[['WHDLoad',65535,False]] and not wizard.real.get_sensitive()
    wizard.previous()
    wizard.games.set_active(False)
    wizard.size.set_value(64)
    wizard.forward()
    assert len(wizard.rows)==2
    first=wizard.rows[0][1]
    wizard.fields[0][1].set_value(first+2)
    assert wizard.rows[0][1]==first+2 and sum(r[1] for r in wizard.rows)==63
    wizard.append()
    wizard.remove(2)
    assert len(wizard.rows)==2 and sum(r[1] for r in wizard.rows)==63
    end=time.monotonic()+3
    while wizard.diagram.get_width()<=0 and time.monotonic()<end:
        events()
        time.sleep(.02)
    width=wizard.diagram.get_width()
    assert width>0
    boundary=width*wizard.rows[0][1]/63
    start=wizard.rows[0][1]
    wizard.drag_begin(None,boundary,10)
    wizard.drag_update(None,width*2/63,0)
    assert wizard.rows[0][1]==start+2
    wizard.close()
    win.close()
    events()
    print('PASS GTK4 header bar, native dialogs, recent migration, native browser, drop, usage, write guards, wizard sizes and drag')
