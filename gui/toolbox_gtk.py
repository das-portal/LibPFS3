"""Native GTK4 AmiDisk Toolbox. HDF backend and write safeguards remain unchanged."""
import configparser
import csv
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time

import gi
gi.require_version('Gtk', '4.0')
gi.require_version('Gdk', '4.0')
from gi.repository import Gtk, Gdk, Gio, GLib, Pango
import hdf

H, V = Gtk.Orientation.HORIZONTAL, Gtk.Orientation.VERTICAL
PROFILES = list(hdf.PROFILES)
PROFILE_TITLES = ['Standard (PFS1)', 'Files over 4 GiB (PFS2, experimental)',
                  'Indexed folders (PFS3, experimental)', 'Indexed folders + large files (PFS3, experimental)']


def box(orientation=V, spacing=6, margin=0):
    w = Gtk.Box(orientation=orientation, spacing=spacing)
    for side in ('top', 'bottom', 'start', 'end'):
        getattr(w, 'set_margin_'+side)(margin)
    return w


def lab(text='', css=None, wrap=False):
    w = Gtk.Label(label=text, xalign=0)
    w.set_wrap(wrap)
    if css:
        w.add_css_class(css)
    return w


def btn(text, fn, css=None):
    w = Gtk.Button(label=text)
    w.connect('clicked', lambda *_: fn())
    if css:
        w.add_css_class(css)
    return w


def clear(container):
    while (child := container.get_first_child()) is not None:
        container.remove(child)


def expand(w, horizontal=True):
    (w.set_hexpand if horizontal else w.set_vexpand)(True)
    return w


def sizes(n, reference=0):
    mib = hdf.MIB
    if n >= 1024*mib or (reference >= 1024*mib and n >= 10*mib):
        return f'{n/(1024*mib):.2f} GiB'
    if 0 < n < mib:
        return f'{max(1, round(n/1024))} KiB'
    return f'{n/mib:.1f} MiB'


def warning(owner, title, text):
    dialog = Gtk.MessageDialog(transient_for=owner, modal=True, message_type=Gtk.MessageType.WARNING,
                               buttons=Gtk.ButtonsType.CLOSE, text=title, secondary_text=text)
    dialog.connect('response', lambda d, *_: d.destroy())
    dialog.present()


def confirm(owner, title, text, yes):
    dialog = Gtk.MessageDialog(transient_for=owner, modal=True, message_type=Gtk.MessageType.WARNING,
                               buttons=Gtk.ButtonsType.YES_NO, text=title, secondary_text=text)
    dialog.set_default_response(Gtk.ResponseType.NO)
    def response(d, result):
        d.destroy()
        if result == Gtk.ResponseType.YES:
            yes()
    dialog.connect('response', response)
    dialog.present()


def choose_paths(owner, title, action, done, *, initial=None, multiple=False, images=False):
    """GTK4 native file chooser; no synchronous nested GTK event loop."""
    dialog = Gtk.FileChooserNative.new(title, owner, action, 'Save' if action == Gtk.FileChooserAction.SAVE else 'Select', 'Cancel')
    dialog.set_select_multiple(multiple)
    if initial:
        initial = Path(initial)
        if action == Gtk.FileChooserAction.SAVE:
            dialog.set_current_name(initial.name)
            dialog.set_current_folder(Gio.File.new_for_path(str(initial.parent)))
        elif initial.is_dir():
            dialog.set_current_folder(Gio.File.new_for_path(str(initial)))
    if images:
        filt = Gtk.FileFilter()
        filt.set_name('Disk images')
        for pattern in ('*.hdf', '*.HDF', '*.img', '*.bak', '*.BAK'):
            filt.add_pattern(pattern)
        dialog.add_filter(filt)
        if action != Gtk.FileChooserAction.SAVE:
            all_files = Gtk.FileFilter()
            all_files.set_name('All files')
            all_files.add_pattern('*')
            dialog.add_filter(all_files)
    def response(d, result):
        paths = []
        if result == Gtk.ResponseType.ACCEPT:
            files = d.get_files()
            paths = [Path(f.get_path()) for i in range(files.get_n_items())
                     if (f := files.get_item(i)).get_path() is not None]
        d.destroy()
        owner._chooser = None
        if paths:
            done(paths)
    owner._chooser = dialog
    dialog.set_modal(True)
    dialog.connect('response', response)
    dialog.show()


def task(owner, title, work, done):
    """Run blocking I/O off the GTK thread; prevent closing or remounting mid-operation."""
    if owner.busy:
        return
    owner.busy = True
    owner.set_sensitive(False)
    progress = Gtk.Window(title='AmiDisk Toolbox', transient_for=owner, modal=True, resizable=False)
    content = box(V, 12, 20)
    spinner = Gtk.Spinner()
    spinner.start()
    content.append(spinner)
    content.append(lab(title, wrap=True))
    progress.set_child(content)
    progress.connect('close-request', lambda *_: True)
    progress.present()
    def finish(error):
        progress.destroy()
        owner.set_sensitive(True)
        owner.busy = False
        if error:
            warning(owner, 'Operation stopped', error)
        else:
            done()
        return GLib.SOURCE_REMOVE
    def worker():
        error = None
        try:
            work()
        except Exception as exc:
            error = str(exc) or repr(exc)
        GLib.idle_add(finish, error)
    threading.Thread(target=worker, daemon=True).start()


class Settings:
    """Persist GTK settings separately; import existing Qt history once, no Qt dependency."""
    def __init__(self):
        root = Path(os.environ.get('XDG_CONFIG_HOME', Path.home()/'.config'))/'AmiOS'
        self.path = root/'AmiDisk-gtk.json'
        self.data = {}
        try:
            self.data = json.loads(self.path.read_text())
            if not isinstance(self.data, dict):
                self.data = {}
        except (OSError, ValueError):
            old = configparser.ConfigParser(interpolation=None)
            try:
                old.read(root/'AmiDisk.conf')
                general = old['General']
                recent = general.get('recent', '')
                if not recent.startswith('@'):
                    self.data['recent'] = next(csv.reader([recent], skipinitialspace=True, escapechar='\\'))
                backup = general.get('backup')
                if backup and not backup.startswith('@'):
                    self.data['backup'] = backup.strip('"')
            except (OSError, ValueError, KeyError, configparser.Error, csv.Error):
                pass

    def save(self, **values):
        self.data.update(values)
        try:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(mode='w', dir=self.path.parent, delete=False) as f:
                temp = Path(f.name)
                json.dump(self.data, f, ensure_ascii=False)
            try:
                os.replace(temp, self.path)
            finally:
                temp.unlink(missing_ok=True)
        except OSError:
            # A read-only config directory should never prevent disk access.
            pass


class Wizard(Gtk.Window):
    def __init__(self, parent, created):
        super().__init__(title='Create disk image', transient_for=parent, modal=True, default_width=875, default_height=600)
        self.busy = False
        self.created = created
        self.config = None
        self.hardware = False
        self.syncing = False
        self.connect('close-request', lambda *_: self.busy)
        self.set_titlebar(Gtk.HeaderBar())
        root = box(H, 12, 14)
        self.set_child(root)
        sidebar = box(V, 8)
        sidebar.set_size_request(140, -1)
        self.steps = []
        for title in ('Save location', 'Disk setup', 'Review'):
            w = lab(title)
            sidebar.append(w)
            self.steps.append(w)
        root.append(sidebar)
        root.append(Gtk.Separator(orientation=V))
        main = expand(box(V, 9))
        root.append(main)
        self.heading = lab('', 'title-2')
        self.summary = lab('', 'dim-label', True)
        main.append(self.heading)
        main.append(self.summary)
        self.stack = Gtk.Stack()
        self.stack.set_vexpand(True)
        main.append(self.stack)
        self.pages = []
        for i in range(3):
            scroller = Gtk.ScrolledWindow()
            scroller.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
            page = box(V, 8, 4)
            scroller.set_child(page)
            self.stack.add_named(scroller, str(i))
            self.pages.append(page)
        dest, edit, review = self.pages
        dest.append(lab('Save disk image', 'heading'))
        row = box(H)
        self.path = Gtk.Entry(text=str(Path.home()/'Amiga1200.hdf'))
        row.append(expand(self.path))
        row.append(btn('Browse…', self.browse))
        dest.append(row)
        dest.append(lab('Total image size (MiB)'))
        row = box(H)
        self.size = Gtk.SpinButton.new_with_range(9, hdf.MAX_MIB, 1)
        self.size.set_value(4096)
        row.append(expand(self.size))
        for gib in (4, 16, 32, 48, 64):
            row.append(btn(f'{gib} GiB', lambda gib=gib: self.size.set_value(gib*1024)))
        dest.append(row)
        dest.append(lab('Disk type'))
        self.layoutType = Gtk.DropDown.new_from_strings(['Partitioned disk (RDB)', 'Single volume (raw)'])
        dest.append(self.layoutType)
        dest.append(lab('A partitioned disk works like an Amiga hard drive. A single volume is for emulators.', 'dim-label', True))
        self.games = Gtk.CheckButton(label='Make a disk for WHDLoad games')
        self.games.connect('toggled', lambda w: self.game_preset(w.get_active()))
        dest.append(self.games)
        row = box(H)
        row.append(lab('First drive number (DH)'))
        self.device = Gtk.SpinButton.new_with_range(0, 92, 1)
        row.append(self.device)
        row.append(lab('Choose a number not already used by your Amiga.', 'dim-label', True))
        dest.append(row)
        self.layoutType.connect('notify::selected', lambda w, *_: self.device.set_sensitive(w.get_selected()==0))
        row = box(H)
        self.emu = Gtk.CheckButton(label='Emulator')
        self.real = Gtk.CheckButton(label='Real Amiga')
        self.real.set_group(self.emu)
        self.emu.set_active(True)
        self.emu.connect('toggled', lambda w: self.profile(False) if w.get_active() and hasattr(self, 'rows') else None)
        self.real.connect('toggled', lambda w: self.profile(True) if w.get_active() and hasattr(self, 'rows') else None)
        row.append(self.emu)
        row.append(self.real)
        edit.append(row)
        self.hint = lab('', 'dim-label', True)
        edit.append(self.hint)
        row = box(H)
        row.append(lab('File system'))
        self.filesystem = Gtk.DropDown.new_from_strings(PROFILE_TITLES)
        row.append(expand(self.filesystem))
        edit.append(row)
        self.filesystem.connect('notify::selected', lambda *_: self.filesystem_changed())
        self.diagram = Gtk.DrawingArea()
        self.diagram.set_content_height(48)
        self.diagram.set_draw_func(self.draw_partitions)
        self.diagram.set_tooltip_text('Drag a partition boundary to adjust the sizes, or enter a size below.')
        drag = Gtk.GestureDrag()
        drag.connect('drag-begin', self.drag_begin)
        drag.connect('drag-update', self.drag_update)
        self.diagram.add_controller(drag)
        edit.append(self.diagram)
        self.area = box(V, 4)
        edit.append(self.area)
        self.add = btn('Add partition', self.append)
        self.add.set_halign(Gtk.Align.START)
        edit.append(self.add)
        row = box(H)
        row.append(lab('File system driver'))
        self.handler = Gtk.Entry(placeholder_text='Bundled pfs3aio')
        row.append(expand(self.handler))
        self.pick = btn('Browse…', self.choose)
        row.append(self.pick)
        edit.append(row)
        self.more = Gtk.Expander(label='Advanced settings')
        advanced = box(V, 6, 6)
        self.geometry = lab('', 'dim-label', True)
        advanced.append(self.geometry)
        self.external = Gtk.CheckButton(label='Use a driver already configured in the emulator')
        self.external.connect('toggled', lambda *_: self.filesystem_changed())
        advanced.append(self.external)
        self.more.set_child(advanced)
        edit.append(self.more)
        self.details = lab('', wrap=True)
        self.details.set_selectable(True)
        review.append(self.details)
        nav = box(H)
        self.back = btn('Cancel', self.previous)
        self.next = btn('Next', self.forward, 'suggested-action')
        nav.append(self.back)
        nav.append(expand(box(H)))
        nav.append(self.next)
        main.append(nav)
        self.page(0)

    def browse(self):
        choose_paths(self, 'Create disk image', Gtk.FileChooserAction.SAVE,
                     lambda p: self.path.set_text(str(p[0])), initial=self.path.get_text(), images=True)

    def choose(self):
        choose_paths(self, 'Choose trusted file system driver', Gtk.FileChooserAction.OPEN,
                     lambda p: self.handler.set_text(str(p[0])))

    def game_preset(self, enabled):
        if enabled:
            self.layoutType.set_selected(0)
            self.size.set_value(hdf.MAX_MIB)
            if self.path.get_text() == str(Path.home()/'Amiga1200.hdf'):
                self.path.set_text(str(Path.home()/'WHDLoad.hdf'))
        self.device.set_value(int(enabled))

    def dev(self, i):
        return 'Raw' if self.raw else f'DH{self.first_device+i}'

    def profile(self, real):
        if not hasattr(self, 'raw'):
            return
        self.hardware = real
        if real:
            self.filesystem.set_selected(0)
            self.external.set_active(False)
        self.filesystem.set_sensitive(not self.raw and not real)
        self.external.set_sensitive(not self.raw and not real)
        (self.real if real else self.emu).set_active(True)
        self.filesystem_changed()

    def filesystem_changed(self):
        if not hasattr(self, 'raw'):
            return
        selected = PROFILES[self.filesystem.get_selected()]
        large = hdf.is_large_file(selected)
        self.hint.set_text('Conservative Amiga 1200 internal IDE preset (up to 4 GiB per image)' if self.hardware else
                           'Raw partition • Emulator supplies the filesystem' if self.raw else
                           'For emulators with a compatible driver. Individual files may exceed 4 GiB.' if large else
                           'For emulators. Individual files must be smaller than 4 GiB.')
        embed = not self.raw and not self.external.get_active()
        self.handler.set_sensitive(embed)
        self.pick.set_sensitive(embed)
        self.handler.set_placeholder_text('Bundled '+hdf.HANDLERS[hdf.handler_profile(selected)][0] if embed else 'External')
        tracks = 128 if self.size.get_value_as_int()>hdf.HARDWARE_MIB else 32
        logical = 4096 if large else 512
        self.geometry.set_text(f'512 B physical sectors • {logical} B filesystem blocks • 16 heads • {tracks} sectors/track\n'
                               'MaxTransfer 0x1FE00 • Mask 0x7FFFFFFE • RDB DOS type PFS\\3')
        for field in getattr(self, 'filesystem_labels', []):
            field.set_text(hdf.profile_kind(selected))

    def page(self, i):
        self.step = i
        self.stack.set_visible_child_name(str(i))
        self.heading.set_text(['Create a disk image', 'Set up the disk', 'Review your disk'][i])
        self.summary.set_text('Choose where to save the image and how large it should be.' if not i else
                              f'{self.output.name} • {sizes(self.size.get_value_as_int()*hdf.MIB)} • {"Raw" if self.raw else "RDB"}')
        self.next.set_label(['Next', 'Review', 'Create image'][i])
        self.back.set_label('Back' if i else 'Cancel')
        for j, w in enumerate(self.steps):
            w.remove_css_class('heading')
            w.remove_css_class('dim-label')
            w.add_css_class('heading' if j==i else 'dim-label')

    def previous(self):
        if self.busy:
            return
        if self.step:
            self.page(self.step-1)
        else:
            self.close()

    def forward(self):
        if self.busy:
            return
        if self.step==0:
            self.size.update()
            self.device.update()
            self.output = Path(self.path.get_text()).expanduser().absolute()
            if self.output.suffix.lower()!='.hdf' or self.output.exists():
                warning(self, 'Destination', 'Choose an unused .hdf filename.')
                return
            self.raw = bool(self.layoutType.get_selected())
            total = self.size.get_value_as_int()-int(not self.raw)
            self.first_device = 0 if self.raw else self.device.get_value_as_int()
            games = self.games.get_active()
            config = (total, self.raw, self.first_device, games)
            if self.config!=config:
                self.config = config
                self.rows = [['WHDLoad' if games else 'Work', total, False]]
                if not self.raw and not games and total>=32:
                    first = (total+1)//4
                    self.rows = [['System', first, True], ['Work', total-first, False]]
                self.more.set_sensitive(not self.raw)
                if self.raw:
                    self.more.set_expanded(False)
                    self.handler.set_text('')
                    self.filesystem.set_selected(0)
                    self.external.set_active(False)
                large = self.size.get_value_as_int()>hdf.HARDWARE_MIB
                self.real.set_sensitive(not self.raw and not large)
                self.real.set_tooltip_text('4 GiB maximum for the hardware preview' if large else None)
                self.profile(False)
                self.rebuild()
            self.page(1)
        elif self.step==1:
            self.capture()
            for _, spin, _ in self.fields:
                spin.update()
            self.external_source = self.external.get_active()
            self.source = None if self.external_source else self.handler.get_text().strip() or None
            self.fs_profile = PROFILES[self.filesystem.get_selected()]
            if (hdf.is_large_file(self.fs_profile) or hdf.is_indexed(self.fs_profile)) and (self.raw or self.hardware):
                warning(self, 'File system', 'Large-file and indexed profiles require RDB images for emulation.')
                return
            chosen = 'External emulator handler'
            if not self.raw:
                try:
                    path, _, version = hdf.resolve_handler(self.fs_profile, self.source, self.external_source,
                        required=self.hardware or hdf.is_large_file(self.fs_profile) or hdf.is_indexed(self.fs_profile) or any(r[2] for r in self.rows))
                except (OSError, ValueError) as exc:
                    warning(self, 'File system driver', str(exc))
                    return
                if path:
                    chosen = f'{path if self.source else "Bundled "+path.name} {version>>16}.{version&65535}'
            kind = hdf.profile_kind(self.fs_profile)
            lines = [f'{self.dev(k)}   {name}   {size} MiB   {kind}   '+('Bootable' if boot else '')
                     for k,(name,size,boot) in enumerate(self.rows)]
            self.details.set_text(str(self.output)+'\n\n'+'\n'.join(lines)+'\n\nFile system driver: '+chosen+
                                  '\n\nOnly embed code you trust. Check that the driver supports the selected profile.\n'
                                  'A boot flag does not install AmigaOS.\nExperimental format. Test in an emulator before hardware use.')
            self.page(2)
        else:
            def created():
                self.created(self.output)
                self.close()
            task(self, 'Formatting and checking all volumes…',
                 lambda: hdf.create(self.output,self.rows,self.raw,self.source,self.hardware,self.first_device,
                                    profile=self.fs_profile,external_handler=self.external_source), created)

    def capture(self):
        for row,(name,_,boot) in zip(self.rows,self.fields):
            row[0],row[2]=name.get_text(),boot.get_active()

    def append(self):
        self.capture()
        i=max(range(len(self.rows)),key=lambda j:self.rows[j][1])
        amount=self.rows[i][1]//2
        if len(self.rows)>=8 or amount<8 or self.raw:
            return
        self.rows[i][1]-=amount
        self.rows.append(['Data'+str(len(self.rows)),amount,False])
        self.rebuild()

    def remove(self,i):
        if len(self.rows)<2:
            return
        self.capture()
        old=self.rows.pop(i)
        self.rows[0][1]+=old[1]
        self.rebuild()

    def rebuild(self):
        clear(self.area)
        grid=Gtk.Grid(column_spacing=8,row_spacing=5)
        self.area.append(grid)
        for k,title in enumerate(('Device','Volume name','Size (MiB)','File system','Bootable')):
            grid.attach(lab(title,'dim-label'),k,0,1,1)
        self.fields=[]
        self.filesystem_labels=[]
        for i,(name,size,boot) in enumerate(self.rows):
            entry=expand(Gtk.Entry(text=name))
            spin=Gtk.SpinButton.new_with_range(8,hdf.MAX_MIB,1)
            spin.set_value(size)
            spin.set_sensitive(len(self.rows)>1)
            flag=Gtk.CheckButton(active=boot)
            flag.set_sensitive(not self.raw)
            remove=btn('−',lambda i=i:self.remove(i))
            remove.set_sensitive(len(self.rows)>1)
            kind=lab(hdf.profile_kind(PROFILES[self.filesystem.get_selected()]))
            self.filesystem_labels.append(kind)
            for k,w in enumerate((lab(self.dev(i)),entry,spin,kind,flag,remove)):
                grid.attach(w,k,i+1,1,1)
            self.fields.append((entry,spin,flag))
            spin.connect('value-changed',lambda w,i=i:self.resize_row(i,w.get_value_as_int()))
        self.sync()

    def resize_row(self,i,n):
        if self.syncing or len(self.rows)<2:
            return
        j=i+1 if i+1<len(self.rows) else i-1
        total=self.rows[i][1]+self.rows[j][1]
        n=max(8,min(total-8,n))
        self.rows[i][1],self.rows[j][1]=n,total-n
        self.sync()

    def sync(self):
        self.syncing=True
        try:
            for i,(_,n,_) in enumerate(self.rows):
                j=i+1 if i+1<len(self.rows) else i-1
                spin=self.fields[i][1]
                spin.set_range(8,n+self.rows[j][1]-8 if len(self.rows)>1 else n)
                spin.set_value(n)
            self.add.set_sensitive(not self.raw and len(self.rows)<8 and max(r[1] for r in self.rows)>=16)
            self.diagram.queue_draw()
        finally:
            self.syncing=False

    def draw_partitions(self,area,cr,width,height):
        if not hasattr(self,'rows'):
            return
        total=sum(r[1] for r in self.rows)
        x=0
        for i,row in enumerate(self.rows):
            w=width*row[1]/total
            cr.set_source_rgb(*( (0.25,0.49,0.76) if i%2==0 else (0.36,0.59,0.75) ))
            cr.rectangle(x+1,1,max(0,w-2),height-2)
            cr.fill()
            if w>55:
                cr.set_source_rgb(1,1,1)
                cr.set_font_size(13)
                cr.move_to(x+8,height/2+4)
                cr.show_text(self.dev(i))
            x+=w

    def drag_begin(self,gesture,x,y):
        self.drag_index=None
        if not hasattr(self,'rows') or len(self.rows)<2:
            return
        total=sum(r[1] for r in self.rows)
        width=self.diagram.get_width()
        at=0
        for i,row in enumerate(self.rows[:-1]):
            at+=width*row[1]/total
            if abs(x-at)<=14:
                self.drag_index=i
                self.drag_initial=row[1]
                self.drag_total=total
                return

    def drag_update(self,gesture,dx,dy):
        if getattr(self,'drag_index',None) is not None and self.diagram.get_width()>0:
            self.resize_row(self.drag_index,self.drag_initial+round(dx*self.drag_total/self.diagram.get_width()))


def import_items(mount, folder, sources):
    """Pin the mounted directory and use exclusive creation even on races."""
    with_dir = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    root = os.open(mount, with_dir)
    try:
        dev = os.fstat(root).st_dev
        if dev == mount.parent.stat().st_dev:
            raise OSError('Mount disconnected')
        for component in folder.parts:
            child = os.open(component, with_dir, dir_fd=root)
            os.close(root)
            root = child

        def copy(src, fd):
            if src.is_symlink() or src.lstat().st_dev == dev or ':' in src.name:
                raise ValueError('Unsupported source '+str(src))
            if src.is_dir():
                os.mkdir(src.name, dir_fd=fd)
                out = os.open(src.name, with_dir, dir_fd=fd)
                try:
                    for item in src.iterdir():
                        copy(item, out)
                finally:
                    os.close(out)
            elif src.is_file():
                with src.open('rb') as reader:
                    target = os.open(src.name, os.O_EXCL | os.O_CREAT | os.O_WRONLY, 0o600, dir_fd=fd)
                    with os.fdopen(target, 'wb') as writer:
                        shutil.copyfileobj(reader, writer, 1024*1024)
                        writer.flush()
                        os.fsync(target)
            else:
                raise ValueError('Choose regular files or folders.')
        for src in sources:
            copy(src, root)
    finally:
        os.close(root)


class UsageTile(Gtk.ToggleButton):
    def __init__(self, title, capacity, available, active, select):
        super().__init__()
        self.title = title
        self.add_css_class('usage-tile')
        self.set_hexpand(True)
        self.set_active(active)
        inner = box(V, 3, 4)
        self.name_label = lab('', 'heading')
        self.name_label.set_xalign(.5)
        self.name_label.set_ellipsize(Pango.EllipsizeMode.END)
        inner.append(self.name_label)
        self.summary_label = lab('')
        self.summary_label.set_xalign(.5)
        self.summary_label.set_ellipsize(Pango.EllipsizeMode.END)
        inner.append(self.summary_label)
        self.meter = Gtk.ProgressBar()
        inner.append(self.meter)
        self.set_child(inner)
        self.set_usage(capacity, available)
        self.connect('clicked', lambda *_: select())

    def set_usage(self, capacity, available):
        self.capacity = max(0, capacity)
        self.available = max(0, min(self.capacity, available))
        self.used = self.capacity-self.available
        self.used_fraction = self.used/self.capacity if self.capacity else 0
        self.name_label.set_text(f'{self.title} · {sizes(self.capacity)}')
        summary = f'{sizes(self.used,self.capacity)} used · {sizes(self.available,self.capacity)} free'
        self.summary_label.set_text(summary)
        self.meter.set_fraction(self.used_fraction)
        self.set_tooltip_text(f'{self.title} — {sizes(self.capacity)} virtual capacity\n{summary}\nUsed includes file system overhead and reserved space.')


class Toolbox(Gtk.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title='AmiDisk Toolbox', default_width=940, default_height=660)
        self.busy = False
        self.process = None
        self.mounted = False
        self.image = None
        self.timer = 0
        self.last_usage_refresh = 0.0
        self.settings = Settings()
        backup = self.settings.data.get('backup')
        self.backup = Path(backup) if isinstance(backup,str) and backup else Path.home()/'AmiDisk Backups'
        self.recent = self.settings.data.get('recent', [])
        if not isinstance(self.recent,list):
            self.recent = []
        self.connect('close-request', self.close_requested)
        header = Gtk.HeaderBar()
        header.set_title_widget(Gtk.WindowTitle(title='AmiDisk Toolbox'))
        self.set_titlebar(header)
        self.recentButton = Gtk.MenuButton(label='Recent images')
        self.recentMenu = Gtk.Popover()
        self.recentContent = box(V, 3, 6)
        self.recentMenu.set_child(self.recentContent)
        self.recentMenu.connect('show', lambda *_: self.history())
        self.recentButton.set_popover(self.recentMenu)
        header.pack_start(self.recentButton)
        self.prefsButton = Gtk.MenuButton(label='Settings')
        settings_menu = Gtk.Popover()
        settings_content = box(V, 4, 6)
        settings_content.append(btn('Backup folder', lambda: (settings_menu.popdown(), self.backups()), 'flat'))
        settings_content.append(btn('Change backup folder…', lambda: (settings_menu.popdown(), self.prefs()), 'flat'))
        settings_menu.set_child(settings_content)
        self.prefsButton.set_popover(settings_menu)
        header.pack_end(self.prefsButton)
        root = box(V, 0)
        self.set_child(root)
        toolbar = box(H, 6, 6)
        self.openButton = btn('Open image…', self.choose)
        self.newButton = btn('Create image…', self.new, 'suggested-action')
        self.check = btn('Check disk', self.verify)
        self.check.set_tooltip_text('Check the selected volume for file system errors')
        self.check.set_sensitive(False)
        for w in (self.openButton, self.newButton, self.check):
            toolbar.append(w)
        root.append(toolbar)
        root.append(Gtk.Separator())
        self.locked = [self.openButton, self.newButton, self.check, self.recentButton, self.prefsButton]
        main = expand(box(V, 6, 9), False)
        root.append(main)
        self.name = lab('No disk image open', 'title-2')
        self.desc = lab('Amiga hard disk images (.hdf)', 'dim-label', True)
        main.append(self.name)
        main.append(self.desc)
        self.parts = box(H, 6)
        self.tiles = []
        main.append(self.parts)
        self.locked.append(self.parts)
        self.diskControls = box(H)
        self.volume = lab('', 'heading')
        self.status = lab('')
        self.rw = Gtk.CheckButton(label='Allow changes')
        self.rw.set_tooltip_text('Enable copying files into the disk. Keep off to browse safely.')
        self.mountButton = btn('Browse files', self.toggle, 'suggested-action')
        self.mountButton.set_tooltip_text('Mount the selected volume to browse its files')
        for w in (self.volume, self.status, expand(box(H)), self.rw, self.mountButton):
            self.diskControls.append(w)
        self.diskControls.set_visible(False)
        self.mountButton.set_sensitive(False)
        self.rw.set_sensitive(False)
        self.locked.append(self.rw)
        main.append(self.diskControls)
        self.free = lab('', 'dim-label', True)
        main.append(self.free)
        self.free.set_visible(False)
        self.navigation = box(H)
        self.up = btn('Up', self.go_up)
        self.up.set_tooltip_text('Go to the parent folder')
        self.location = Gtk.Entry(editable=False, placeholder_text='Folder location')
        self.addFiles = btn('Add files…', self.pick_files)
        self.addFolder = btn('Add folder…', self.pick_folder)
        for w in (self.up, expand(self.location), self.addFiles, self.addFolder):
            self.navigation.append(w)
        main.append(self.navigation)
        self.files = Gtk.FlowBox(selection_mode=Gtk.SelectionMode.SINGLE, activate_on_single_click=False,
                                 homogeneous=True, max_children_per_line=16, min_children_per_line=1,
                                 column_spacing=4, row_spacing=4)
        self.files.set_valign(Gtk.Align.START)
        self.files.connect('child-activated', lambda _, child: self.enter(child.filename))
        self.file_scroll = Gtk.ScrolledWindow()
        self.file_scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        self.file_scroll.set_child(self.files)
        self.empty = lab('Open or create a disk image to get started.', wrap=True)
        self.empty.set_halign(Gtk.Align.CENTER)
        self.empty.set_valign(Gtk.Align.CENTER)
        self.browser = Gtk.Stack()
        self.browser.add_css_class('view')
        self.browser.add_css_class('frame')
        self.browser.add_named(self.empty,'empty')
        self.browser.add_named(self.file_scroll,'files')
        main.append(expand(self.browser,False))
        self.drop = lab('You can also drop an HDF here.', 'dim-label', True)
        self.drop.set_halign(Gtk.Align.CENTER)
        main.append(self.drop)
        footer = box(H, 6)
        self.note = lab('Read-only by default', 'dim-label', True)
        self.explore = btn('Open in file manager', self.explorer)
        footer.append(expand(self.note))
        footer.append(self.explore)
        main.append(footer)
        target = Gtk.DropTarget.new(Gdk.FileList.__gtype__, Gdk.DragAction.COPY)
        target.connect('drop', self.on_drop)
        self.add_controller(target)
        self.history()
        self.reset_browser('Open or create a disk image to get started.')

    def history(self):
        recent = []
        for name in self.recent:
            try:
                p = Path(name).expanduser().absolute()
                if p.is_file() and not p.is_symlink() and str(p) not in recent:
                    recent.append(str(p))
            except (OSError, TypeError, ValueError):
                continue
        self.recent = recent[:15]
        self.settings.save(recent=self.recent)
        clear(self.recentContent)
        if not self.recent:
            self.recentContent.append(lab('No recent images','dim-label'))
        for name in self.recent:
            p = Path(name)
            w = btn(p.name+' — '+str(p.parent), lambda p=p: self.open_recent(p), 'flat')
            w.set_tooltip_text(name)
            self.recentContent.append(w)
        if self.recent:
            self.recentContent.append(Gtk.Separator())
            self.recentContent.append(btn('Clear recent images', self.clear_history, 'flat'))

    def open_recent(self,path):
        self.recentMenu.popdown()
        self.load(path)

    def clear_history(self):
        self.recent = []
        self.history()
        self.recentMenu.popdown()

    def reset_browser(self,message):
        clear(self.files)
        self.empty.set_text(message)
        self.browser.set_visible_child_name('empty')
        self.location.set_text('')
        self.navigation.set_visible(False)
        for w in (self.up,self.addFiles,self.addFolder,self.explore):
            w.set_sensitive(False)

    def go_up(self):
        if self.mounted and self.mountButton.get_sensitive() and self.folder.parts:
            self.folder=self.folder.parent
            self.refresh()

    def pick_files(self):
        choose_paths(self,'Choose files to add',Gtk.FileChooserAction.OPEN,self.copy_in,multiple=True)

    def pick_folder(self):
        choose_paths(self,'Choose a folder to add',Gtk.FileChooserAction.SELECT_FOLDER,self.copy_in)

    def copy_in(self,paths):
        if (not paths or self.busy or not self.mounted or not self.rw.get_active()
                or not self.mountButton.get_sensitive() or not os.path.ismount(self.mount)):
            return
        task(self,'Copying files to disk…',lambda:import_items(self.mount,self.folder,paths),
             lambda:self.refresh() if self.mounted else None)

    def choose(self):
        choose_paths(self,'Open disk image',Gtk.FileChooserAction.OPEN,lambda p:self.load(p[0]),images=True)

    def new(self):
        Wizard(self,self.load).present()

    def load(self,path,selected=0):
        if self.process or self.busy:
            return False
        try:
            path = Path(path).absolute()
            if not path.is_file() or path.is_symlink():
                raise ValueError('Choose a regular image file.')
            parts = []
            for line in hdf.run(hdf.BIN/'fusepfs3','--probe',path).splitlines():
                idx,dev,_,size = line.split('\t')
                opts = ['--raw'] if idx=='raw' else ['--partition',str(int(idx))]
                info = hdf.run(hdf.BIN/'pfs3tool','info',path,*opts)
                data = dict(x.split(':',1) for x in info.splitlines() if ':' in x)
                block = int(data['Filesystem block'].split()[0])
                capacity = int(data['Volume logical blocks'].split()[0])*block
                free = min(capacity,max(0,int(data['Free blocks'])-int(data['Always-free reserve']))*block)
                flavor = ('Indexed PFS3'+(' + large files' if 'LARGEFILE' in data['Options'] else '')
                          if 'INDEXING' in data['Options'] else 'Large-file PFS2'
                          if 'LARGEFILE' in data['Options'] else data['Root disk type'].split()[0])
                parts.append((idx,dev,data['Volume name'].strip(),int(size),free,flavor,capacity))
            if not parts:
                raise ValueError('No PFS volumes')
            stat=path.stat()
        except Exception as exc:
            self.history()
            warning(self,'Cannot open image',str(exc))
            return False
        self.image=path
        self.recent=([str(path)]+[x for x in self.recent if x!=str(path)])[:15]
        self.history()
        self.name.set_text(path.name)
        self.name.set_tooltip_text(str(path))
        self.volumes=parts
        self.update_image_usage(stat)
        self.diskControls.set_visible(True)
        self.free.set_visible(True)
        self.check.set_sensitive(True)
        self.mountButton.set_sensitive(True)
        self.select(min(selected,len(parts)-1))
        return True

    def select(self,i):
        if self.process:
            return
        self.selected=i
        clear(self.parts)
        self.tiles=[]
        for k,(idx,dev,name,size,free,_,capacity) in enumerate(self.volumes):
            tile=UsageTile(('' if idx=='raw' else dev+'   ')+name,capacity,free,k==i,lambda k=k:self.select(k))
            self.parts.append(tile)
            self.tiles.append(tile)
        self.idx,dev,name,size,free,self.flavor,capacity=self.volumes[i]
        self.volume.set_text(name+':')
        self.show_volume_usage(capacity,free)
        self.status.set_text('Not open')
        self.status.remove_css_class('success')
        self.rw.set_active(False)
        self.rw.set_sensitive(self.image.suffix.lower()!='.bak')
        self.reset_browser('Select a volume, then click Browse files.')
        self.drop.set_text('To add files, tick Allow changes before browsing.' if self.rw.get_sensitive()
                           else 'Backup images can only be opened read-only.')
        self.note.set_text('Read-only by default')

    def update_image_usage(self,stat=None):
        try:
            stat=stat if stat is not None else self.image.stat()
        except OSError:
            return
        text=f'{sizes(stat.st_size)} virtual image capacity'
        if hasattr(stat,'st_blocks'):
            text+=f'  •  {sizes(stat.st_blocks*512)} allocated on Linux'
        text+='  •  '+('Single volume' if self.volumes[0][0]=='raw' else 'Partitioned disk (PFS volumes)')
        self.desc.set_text(text)
        self.desc.set_tooltip_text('Virtual capacity is the image file length. Linux allocation is the host file’s allocated blocks; sparse images can occupy much less space.')

    def show_volume_usage(self,capacity,available):
        self.free.set_text(f'{self.flavor}  •  {sizes(capacity-available,capacity)} used (incl. reserved)  •  {sizes(available,capacity)} free')

    def update_mounted_usage(self):
        self.last_usage_refresh=time.monotonic()
        if not self.mounted or not self.mountButton.get_sensitive():
            return
        try:
            if not os.path.ismount(self.mount):
                return
            stat=os.statvfs(self.mount)
            block=stat.f_frsize or stat.f_bsize
            capacity=stat.f_blocks*block
            idx,dev,name,size,_,flavor,expected=self.volumes[self.selected]
            if capacity!=expected or not os.path.ismount(self.mount):
                return
            available=max(0,min(capacity,stat.f_bavail*block))
        except OSError:
            return
        self.volumes[self.selected]=(idx,dev,name,size,available,flavor,capacity)
        self.tiles[self.selected].set_usage(capacity,available)
        self.show_volume_usage(capacity,available)
        self.update_image_usage()

    def verify(self):
        if self.image and not self.process:
            task(self,'Checking selected volume and reading file data…',lambda:hdf.verify(self.image,self.idx),
                 lambda:self.note.set_text('✓ Volume checks passed • No content comparison'))

    def prefs(self):
        def changed(paths):
            self.backup=paths[0]
            self.settings.save(backup=str(self.backup))
        choose_paths(self,'Choose backup directory',Gtk.FileChooserAction.SELECT_FOLDER,changed,initial=self.backup)

    def backups(self):
        try:
            self.backup.mkdir(mode=0o700,parents=True,exist_ok=True)
            Gio.AppInfo.launch_default_for_uri(Gio.File.new_for_path(str(self.backup)).get_uri(),None)
        except (OSError,GLib.Error) as exc:
            warning(self,'Backup folder',str(exc))

    def toggle(self):
        if self.busy or not self.mountButton.get_sensitive():
            return
        if self.process:
            try:
                hdf.run('fusermount3','-u',self.mount)
                self.mountButton.set_sensitive(False)
                self.status.set_text('Closing…')
                self.files.set_sensitive(False)
                for w in (self.explore,self.up,self.addFiles,self.addFolder):
                    w.set_sensitive(False)
            except Exception as exc:
                warning(self,'Close files before unmounting',str(exc))
            return
        if not self.image:
            return
        if self.rw.get_active():
            confirm(self,'Experimental writes',
                    'Close the emulator and all other users of this image first.\n'
                    'The GUI will not make a full-image backup. Make and verify your own backup first, or use a disposable copy.\n\n'
                    'The transaction journal remains enabled for write recovery.\n\nContinue?',
                    lambda:self.begin_mount(True))
        else:
            self.begin_mount(False)

    def begin_mount(self,writable):
        if self.process or self.busy or not self.image or (writable and self.image.suffix.lower()=='.bak'):
            return
        args=[hdf.BIN/'fusepfs3']
        if self.idx!='raw':
            args+=['--partition',self.idx]
        if writable:
            args+=['--read-write','--no-backup']
        log=None
        mount=None
        try:
            log=tempfile.TemporaryFile()
            mount=Path(tempfile.mkdtemp(prefix='AmiDisk-'))
            self.process=subprocess.Popen(args+[self.image,mount],stdout=log,stderr=log)
        except OSError as exc:
            if log:
                log.close()
            if mount:
                mount.rmdir()
            warning(self,'Mount failed',str(exc))
            return
        self.log,self.mount=log,mount
        self.folder=Path()
        for w in self.locked+[self.mountButton]:
            w.set_sensitive(False)
        self.status.set_text('Mounting…')
        self.note.set_text('Please wait…')
        self.timer=GLib.timeout_add(350,self.poll)

    def poll(self):
        if not self.process:
            return GLib.SOURCE_REMOVE
        if self.process.poll() is not None:
            self.log.seek(0)
            log=self.log.read().decode(errors='replace')
            self.log.close()
            failed=self.process.returncode or not self.mounted
            self.timer=0
            self.process=None
            self.mounted=False
            clear(self.files)
            self.explore.set_sensitive(False)
            self.mountButton.set_label('Browse files')
            self.mountButton.set_tooltip_text('Mount the selected volume to browse its files')
            for w in self.locked+[self.mountButton]:
                w.set_sensitive(True)
            try:
                self.mount.rmdir()
            except OSError:
                log+='\nCheck mount directory '+str(self.mount)
                failed=True
            self.select(self.selected)
            if failed:
                warning(self,'Mount session ended',log[-1500:])
            elif not self.busy:
                self.load(self.image,self.selected)
            return GLib.SOURCE_REMOVE
        if not self.mounted and os.path.ismount(self.mount):
            self.mounted=True
            self.mountButton.set_sensitive(True)
            self.mountButton.set_label('Close disk')
            self.mountButton.set_tooltip_text('Unmount the volume safely before using it in an emulator')
            self.status.set_text('Open')
            self.status.add_css_class('success')
            self.note.set_text('Changes allowed — no automatic backup' if self.rw.get_active() else 'Read-only')
            self.explore.set_sensitive(True)
            self.drop.set_text('Drop files or folders here to add them.' if self.rw.get_active() else
                               'Browse files, or open in your file manager to copy them out.')
            self.refresh()
        elif self.mounted and not self.busy and time.monotonic()-self.last_usage_refresh>=2:
            self.update_mounted_usage()
        return GLib.SOURCE_CONTINUE

    def file_item(self,path,name=None):
        name=name or path.name
        is_dir=path.is_dir()
        if name=='..':
            image=Gtk.Image.new_from_icon_name('go-up-symbolic')
        elif is_dir:
            image=Gtk.Image.new_from_icon_name('folder')
        else:
            content_type,_=Gio.content_type_guess(name,None)
            image=Gtk.Image.new_from_gicon(Gio.content_type_get_icon(content_type))
        image.set_pixel_size(48)
        item=Gtk.FlowBoxChild()
        item.filename=name
        inner=box(V,4,4)
        inner.set_size_request(105,80)
        inner.append(image)
        caption=lab(name)
        caption.set_xalign(.5)
        caption.set_ellipsize(Pango.EllipsizeMode.END)
        caption.set_max_width_chars(13)
        inner.append(caption)
        item.set_child(inner)
        item.set_tooltip_text(name)
        self.files.append(item)

    def refresh(self):
        clear(self.files)
        try:
            if self.folder.parts:
                self.file_item(self.mount,'..')
            for p in sorted((self.mount/self.folder).iterdir(),key=lambda x:(not x.is_dir(),x.name.casefold())):
                self.file_item(p)
            self.files.set_sensitive(True)
            self.navigation.set_visible(True)
            self.location.set_text('/'+'/'.join(self.folder.parts))
            self.up.set_sensitive(bool(self.folder.parts))
            self.addFiles.set_sensitive(self.mounted and self.rw.get_active())
            self.addFolder.set_sensitive(self.mounted and self.rw.get_active())
            self.empty.set_text('This folder is empty.')
            self.browser.set_visible_child_name('files' if self.files.get_first_child() else 'empty')
            self.update_mounted_usage()
        except OSError as exc:
            self.note.set_text(str(exc))

    def enter(self,name):
        if not self.mounted or not self.mountButton.get_sensitive():
            return
        p=self.folder/name
        if name=='..':
            self.folder=self.folder.parent
        elif (self.mount/p).is_dir() and not (self.mount/p).is_symlink():
            self.folder=p
        else:
            self.explorer()
            return
        self.refresh()

    def explorer(self):
        if self.mounted and os.path.ismount(self.mount):
            try:
                Gio.AppInfo.launch_default_for_uri(Gio.File.new_for_path(str(self.mount/self.folder)).get_uri(),None)
            except GLib.Error as exc:
                warning(self,'Cannot open file manager',str(exc))

    def on_drop(self,target,value,x,y):
        if self.busy:
            return False
        files=value.get_files()
        if not files or any(f.get_path() is None for f in files):
            return False
        paths=[Path(f.get_path()) for f in files]
        if not self.process and len(paths)==1:
            return self.load(paths[0])
        if self.mounted and self.rw.get_active() and self.mountButton.get_sensitive():
            self.copy_in(paths)
            return True
        return False

    def close_requested(self,*_):
        if self.process or self.busy:
            warning(self,'Disk in use','Finish operations and unmount the volume before closing.')
            return True
        return False


class Application(Gtk.Application):
    def do_startup(self):
        Gtk.Application.do_startup(self)
        provider=Gtk.CssProvider()
        provider.load_from_data(b'''
          button.usage-tile:checked {
            background-image: none;
            background-color: @theme_base_color;
            color: @theme_text_color;
            border-color: @theme_selected_bg_color;
            box-shadow: inset 0 0 0 1px @theme_selected_bg_color;
          }
          button.usage-tile:disabled { opacity: 1; }
          button.usage-tile progressbar trough, button.usage-tile progressbar progress { min-height: 8px; }
        ''')
        display=Gdk.Display.get_default()
        if display:
            Gtk.StyleContext.add_provider_for_display(display,provider,Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)

    def __init__(self, path=None):
        super().__init__(application_id='com.github.das_portal.AmiDisk',flags=Gio.ApplicationFlags.NON_UNIQUE)
        self.path=path

    def do_activate(self):
        win=Toolbox(self)
        win.present()
        if self.path:
            win.load(self.path)


def self_test():
    import tempfile
    context=GLib.MainContext.default()
    def until(test):
        end=time.monotonic()+30
        while not test():
            while context.pending():
                context.iteration(False)
            if time.monotonic()>end:
                raise TimeoutError('GTK4 AmiDisk self-test timed out')
            time.sleep(.01)
    with tempfile.TemporaryDirectory() as d:
        os.environ['XDG_CONFIG_HOME']=d
        app=Application()
        app.register(None)
        win=Toolbox(app)
        win.present()
        created=[]
        wizard=Wizard(win,created.append)
        wizard.present()
        wizard.path.set_text(d+'/sample.hdf')
        wizard.games.set_active(True)
        wizard.forward()
        assert wizard.rows==[['WHDLoad',65535,False]] and wizard.dev(0)=='DH1'
        wizard.previous()
        wizard.games.set_active(False)
        wizard.size.set_value(64)
        wizard.forward()
        wizard.append()
        wizard.remove(2)
        wizard.forward()
        wizard.forward()
        until(lambda:not wizard.busy)
        assert created and win.load(created[0])
        win.select(1)
        assert win.idx=='2' and not win.rw.get_active()
        print('PASS installed GTK4 wizard, format, probe and partition selection',flush=True)
        win.close()


if __name__=='__main__':
    if '--self-test' in sys.argv:
        self_test()
    else:
        path=Path(sys.argv[1]).absolute() if len(sys.argv)>1 else None
        sys.exit(Application(path).run([sys.argv[0]]))
