"""AmiDisk Toolbox. UI never writes image sectors directly."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

try:
    from PySide6.QtCore import Qt, QTimer, QSize, QUrl, QSettings, QThread
    from PySide6.QtGui import QIcon, QDesktopServices
    from PySide6.QtWidgets import *
except ImportError:
    from PyQt5.QtCore import Qt, QTimer, QSize, QUrl, QSettings, QThread
    from PyQt5.QtGui import QIcon, QDesktopServices
    from PyQt5.QtWidgets import *
import hdf

SILVER = 'qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 #fff,stop:1 #dce0e9)'
STYLE = """
QWidget { color:#1c2130; font:15px "DejaVu Sans" }
QDialog, QWidget#body {background:#fcfbfa}
QWidget#side {background:#e8ebf2;border-right:1px solid #bcc2cf}
QWidget#bar {background:SILVER;border-bottom:1px solid #969fb2}
QLabel#title {font-size:25px;font-weight:bold}
QLabel#bold {font-size:18px;font-weight:bold}
QLabel#muted {font-size:13px;color:#535e70}
QLabel#step {background:#b9d5ff;border-radius:6px;padding:13px;font-weight:bold}
QPushButton,QComboBox,QSpinBox,QLineEdit {border:1px solid #9099a8;border-radius:5px;background:SILVER;padding:6px 10px}
QSpinBox,QLineEdit {background:white}
QPushButton:hover,QPushButton:checked {background:#d4e7ff;border-color:#2457f9}
QPushButton#tool {background:transparent;border:none;padding:10px;font-weight:bold}
QPushButton#tool:hover {background:#dae8ff}
QPushButton#blue {background:qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 #235af9,stop:1 #0531c5);color:white;font-weight:bold;border:1px solid #0229bc;padding:9px 18px}
QPushButton:disabled,QPushButton#blue:disabled {color:#747b86;background:#e3e6ec;border-color:#c0c5d0}
QListWidget {background:white;border:1px solid #c0c6d1;border-radius:7px;outline:0}
QListWidget#recent {background:transparent;border:0}
QListWidget::item {padding:6px;border-radius:5px}
QListWidget::item:selected {background:#bbd6ff;color:#111720}
QSplitter::handle {background:#9aa8c3;border:1px solid #677891}
QLabel#drop {border:2px dashed #9ca6b6;border-radius:8px;padding:12px}
""".replace('SILVER', SILVER)


def icon(name):
    return QIcon(str(hdf.HERE / (name+'.svg')))


def label(text, kind=''):
    w = QLabel()
    w.setTextFormat(Qt.PlainText)
    w.setObjectName(kind)
    w.setText(text)
    return w


def button(text, fn, kind=''):
    b = QPushButton(text)
    b.setObjectName(kind)
    b.setAutoDefault(False)
    b.clicked.connect(lambda checked=False: fn())
    return b


def panel(parent, kind='', horizontal=False, margin=12, stretch=0):
    w = QWidget()
    w.setObjectName(kind)
    layout = (QHBoxLayout if horizontal else QVBoxLayout)(w)
    layout.setContentsMargins(*([margin]*4))
    layout.setSpacing(10)
    parent.addWidget(w, stretch)
    return layout


def space(n):
    return ('%.2f GiB' % (n/1024)) if n>=1024 else ('%d MiB' % n)


def tile(title, i, active=False):
    color = ['#cbe3ff', '#c9f9db', '#ffe8bc', '#e3d6ff'][i % 4]
    b = QPushButton(title)
    b.setAutoDefault(False)
    b.setMinimumHeight(62)
    b.setMinimumWidth(55)
    b.setSizePolicy(QSizePolicy.Ignored, QSizePolicy.Fixed)
    b.setToolTip(title)
    edge = '3px solid #103cfe' if active else '1px solid #7292aa'
    b.setStyleSheet('background:'+color+';color:#122035;font-weight:bold;border:'+edge+';padding:0')
    return b


class Job(QThread):
    def run(self):
        try:
            self.work()
        except Exception as exc:
            self.error = str(exc) or repr(exc)


def task(owner, text, work, done):
    job = Job(owner)
    job.work = work
    job.error = None
    progress = QProgressDialog(text, '', 0, 0, owner)
    progress.setWindowTitle('AmiDisk Toolbox')
    progress.setCancelButton(None)
    progress.setWindowFlags(Qt.Dialog | Qt.CustomizeWindowHint | Qt.WindowTitleHint)
    progress.setWindowModality(Qt.ApplicationModal)
    owner.busy = True
    owner.setEnabled(False)

    def finished():
        progress.close()
        owner.setEnabled(True)
        owner.busy = False
        if job.error:
            QMessageBox.warning(owner, 'Operation stopped', job.error)
        else:
            done()
        job.deleteLater()
        progress.deleteLater()
    job.finished.connect(finished)
    progress.show()
    job.start()


class Wizard(QDialog):
    busy = False

    def __init__(self, parent):
        super().__init__(parent)
        self.setWindowTitle('AmiDisk Toolbox   —   New HDF')
        self.resize(960, 620)
        layout = QHBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        sidebar = panel(layout, 'side')
        sidebar.parentWidget().setFixedWidth(215)
        self.steps = []
        for i, title in enumerate(['Destination', 'Partitions', 'Review']):
            w = label('  %d    %s' % (i+1, title))
            sidebar.addWidget(w)
            self.steps.append(w)
        sidebar.addStretch()
        computer = label('')
        computer.setPixmap(icon('computer').pixmap(192, 135))
        sidebar.addWidget(computer)
        main = panel(layout, margin=18, stretch=1)
        self.heading = label('', 'title')
        self.summary = label('', 'muted')
        main.addWidget(self.heading)
        main.addWidget(self.summary)
        self.stack = QStackedWidget()
        main.addWidget(self.stack, 1)
        pages = []
        for i in range(3):
            w = QWidget()
            self.stack.addWidget(w)
            pages.append(QVBoxLayout(w))
        dest, edit, review = pages
        dest.addWidget(label('Save new hard disk image', 'bold'))
        self.path = QLineEdit(str(Path.home()/'Amiga1200.hdf'))
        row = panel(dest, horizontal=True, margin=0)
        row.addWidget(self.path)
        row.addWidget(button('Browse…', self.browse))
        self.size = QSpinBox()
        self.size.setRange(9, hdf.MAX_MIB)
        self.size.setValue(4096)
        self.size.setSuffix(' MiB')
        dest.addWidget(label('Total image size'))
        sizes = panel(dest, horizontal=True, margin=0)
        sizes.addWidget(self.size, 1)
        for gib in (4, 16, 32, 48, 64):
            sizes.addWidget(button(f'{gib} GiB', lambda gib=gib:self.size.setValue(gib*1024)))
        self.layoutType = QComboBox()
        self.layoutType.addItems(['RDB   •   Partitioned hard disk', 'Raw   •   Single emulator volume'])
        dest.addWidget(label('Image layout'))
        dest.addWidget(self.layoutType)
        dest.addWidget(label('RDB reserves 1 MiB for disk metadata. Existing files are never replaced.', 'muted'))
        self.games = QCheckBox('WHDLoad data disk   •   One non-bootable partition')
        self.games.toggled.connect(self.game_preset)
        dest.addWidget(self.games)
        devices = panel(dest, horizontal=True, margin=0)
        devices.addWidget(label('First device'))
        self.device = QSpinBox()
        self.device.setRange(0, 92)
        self.device.setPrefix('DH')
        devices.addWidget(self.device)
        devices.addWidget(label('Use a free number alongside your system disk.', 'muted'))
        self.layoutType.currentIndexChanged.connect(lambda i:self.device.setEnabled(i==0))
        dest.addStretch()
        row = panel(edit, horizontal=True, margin=0)
        self.emu = button('◉   Emulator', lambda: self.profile(False))
        self.real = button('○   Real Amiga', lambda: self.profile(True))
        for b in [self.emu, self.real]:
            b.setCheckable(True)
            row.addWidget(b)
        self.hint = label('', 'muted')
        edit.addWidget(self.hint)
        formats = panel(edit, horizontal=True, margin=0)
        formats.addWidget(label('Filesystem profile'))
        self.filesystem = QComboBox()
        for key, title in hdf.PROFILES.items():
            self.filesystem.addItem(title, key)
        self.filesystem.currentIndexChanged.connect(self.filesystem_changed)
        formats.addWidget(self.filesystem, 1)
        self.area = QVBoxLayout()
        edit.addLayout(self.area)
        self.add = button('＋   Add partition', self.append)
        edit.addWidget(self.add, 0, Qt.AlignLeft)
        row = panel(edit, horizontal=True, margin=0)
        row.addWidget(label('Filesystem handler'))
        self.handler = QLineEdit()
        self.handler.setPlaceholderText('Bundled pfs3aio')
        row.addWidget(self.handler, 1)
        self.pick = button('Browse…', self.choose)
        row.addWidget(self.pick)
        self.advanced = QWidget()
        options = QVBoxLayout(self.advanced)
        options.setContentsMargins(0, 0, 0, 0)
        self.geometry = label('', 'muted')
        options.addWidget(self.geometry)
        self.external = QCheckBox('Expert: use an external handler configured in the emulator')
        self.external.toggled.connect(self.filesystem_changed)
        options.addWidget(self.external)
        self.more = button('▸   Advanced settings', lambda: self.advanced.setVisible(self.advanced.isHidden()), 'tool')
        edit.addWidget(self.more, 0, Qt.AlignLeft)
        edit.addWidget(self.advanced)
        self.advanced.hide()
        edit.addStretch()
        self.details = label('')
        self.details.setWordWrap(True)
        review.addWidget(self.details)
        review.addStretch()
        nav = panel(main, horizontal=True, margin=0)
        self.back = button('Back', self.previous)
        nav.addWidget(self.back)
        nav.addStretch()
        self.next = button('', self.forward, 'blue')
        nav.addWidget(self.next)
        self.config = None
        self.page(0)

    def game_preset(self, enabled):
        if enabled:
            self.layoutType.setCurrentIndex(0)
            self.size.setValue(hdf.MAX_MIB)
            if self.path.text()==str(Path.home()/'Amiga1200.hdf'):
                self.path.setText(str(Path.home()/'WHDLoad.hdf'))
        self.device.setValue(int(enabled))

    def dev(self, index):
        return 'Raw' if self.raw else f'DH{self.first_device+index}'

    def browse(self):
        path = QFileDialog.getSaveFileName(self, 'New HDF', self.path.text(), 'Hard disk (*.hdf)')[0]
        if path:
            self.path.setText(path)

    def choose(self):
        path = QFileDialog.getOpenFileName(self, 'Choose trusted pfs3aio')[0]
        if path:
            self.handler.setText(path)

    def profile(self, real):
        self.hardware = real
        if real:
            self.filesystem.setCurrentIndex(0)
            self.external.setChecked(False)
        self.filesystem.setEnabled(not self.raw and not real)
        self.external.setEnabled(not self.raw and not real)
        self.real.setChecked(real)
        self.emu.setChecked(not real)
        self.emu.setText(('○' if real else '◉')+'   Emulator')
        self.real.setText(('◉' if real else '○')+'   Real Amiga')
        self.filesystem_changed()

    def filesystem_changed(self):
        if not hasattr(self, 'hardware'):
            return
        selected = self.filesystem.currentData()
        large_files = hdf.is_large_file(selected)
        self.hint.setText('Amiga 1200   •   Internal IDE   •   Up to 4 GiB'
                          if self.hardware else 'Raw partition   •   Emulator supplies the filesystem' if self.raw
                          else 'Emulation   •   64-bit file packets and a compatible handler required' if large_files
                          else 'Emulation   •   Files up to 4 GiB minus one byte')
        embed = not self.raw and not self.external.isChecked()
        self.handler.setEnabled(embed)
        self.pick.setEnabled(embed)
        self.handler.setPlaceholderText('Bundled ' + hdf.HANDLERS[hdf.handler_profile(selected)][0] if embed else 'External')
        track = 128 if self.size.value() > hdf.HARDWARE_MIB else 32
        logical = 4096 if large_files else 512
        self.geometry.setText(f'512 B physical sectors  •  {logical} B filesystem blocks  •  16 heads  •  {track} sectors/track\n'
                              'MaxTransfer 0x1FE00  •  Mask 0x7FFFFFFE  •  RDB DOS type PFS\\3')
        for field in getattr(self, 'filesystem_labels', []):
            field.setText(hdf.profile_kind(selected))

    def page(self, i):
        self.stack.setCurrentIndex(i)
        self.heading.setText(['Create a new HDF', 'Partition your HDF', 'Review your HDF'][i])
        self.summary.setText('AmiDisk Toolbox   /   PFS3' if not i else
                             f'{self.output.name}    •    {space(self.size.value())}    •    {"Raw" if self.raw else "RDB"}')
        self.next.setText(['Partitions  →', 'Review HDF  →', 'Create HDF'][i])
        self.back.setText('Back' if i else 'Cancel')
        for j, w in enumerate(self.steps):
            w.setObjectName('step' if i==j else '')
            w.setStyleSheet('padding:12px;color:#087743' if j<i else 'padding:12px')

    def previous(self):
        i = self.stack.currentIndex()
        if i:
            self.page(i-1)
        else:
            self.reject()

    def forward(self):
        i = self.stack.currentIndex()
        if i == 0:
            self.output = Path(self.path.text()).expanduser().absolute()
            if self.output.suffix.lower() != '.hdf' or self.output.exists():
                QMessageBox.warning(self, 'Destination', 'Choose an unused .hdf filename.')
                return
            self.raw = bool(self.layoutType.currentIndex())
            total = self.size.value()-int(not self.raw)
            self.first_device = 0 if self.raw else self.device.value()
            games = self.games.isChecked()
            config = (total, self.raw, self.first_device, games)
            if self.config != config:
                self.config = config
                self.rows = [['WHDLoad' if games else 'Work', total, False]]
                if not self.raw and not games and total>=32:
                    first = (total+1)//4
                    self.rows = [['System', first, True], ['Work', total-first, False]]
                self.more.setEnabled(not self.raw)
                if self.raw:
                    self.advanced.hide()
                    self.handler.clear()
                    self.filesystem.setCurrentIndex(0)
                    self.external.setChecked(False)
                large = self.size.value()>hdf.HARDWARE_MIB
                self.real.setEnabled(not self.raw and not large)
                self.real.setToolTip('4 GiB maximum for the hardware preview' if large else '')
                self.profile(False)
                self.rebuild()
            self.page(1)
        elif i == 1:
            self.capture()
            self.external_source = self.external.isChecked()
            self.source = None if self.external_source else self.handler.text().strip() or None
            self.fs_profile = self.filesystem.currentData()
            if (hdf.is_large_file(self.fs_profile) or hdf.is_indexed(self.fs_profile)) and (self.raw or self.hardware):
                QMessageBox.warning(self, 'Filesystem profile', 'Large-file and indexed profiles require RDB images for emulation.')
                return
            chosen = 'External emulator handler'
            if not self.raw:
                try:
                    path, _, version = hdf.resolve_handler(
                        self.fs_profile, self.source, self.external_source,
                        required=self.hardware or hdf.is_large_file(self.fs_profile) or hdf.is_indexed(self.fs_profile) or any(row[2] for row in self.rows))
                except (OSError, ValueError) as exc:
                    QMessageBox.warning(self, 'Filesystem handler', str(exc))
                    return
                if path:
                    chosen = f'{path if self.source else "Bundled " + path.name} {version >> 16}.{version & 65535}'
            kind = hdf.profile_kind(self.fs_profile)
            lines = [f'{self.dev(k)}    {name}    {size} MiB    {kind}    '+('Bootable' if boot else '')
                     for k, (name, size, boot) in enumerate(self.rows)]
            self.details.setText(str(self.output)+'\n\n'+'\n'.join(lines)+'\n\nHandler   '+
                                 chosen+'\n\nOnly embed code you trust. Check that your handler supports the selected profile.\n'
                                 'A boot flag does not install AmigaOS.\n'
                                 'Experimental format. Test in an emulator before hardware use.')
            self.page(2)
        else:
            task(self, 'Formatting and checking all volumes…',
                 lambda: hdf.create(self.output, self.rows, self.raw, self.source, self.hardware, self.first_device,
                                    profile=self.fs_profile, external_handler=self.external_source), self.accept)

    def reject(self):
        if not self.busy:
            super().reject()

    def capture(self):
        for row, (name, size, boot) in zip(self.rows, self.fields):
            row[0], row[2] = name.text(), boot.isChecked()

    def append(self):
        self.capture()
        i = max(range(len(self.rows)), key=lambda j:self.rows[j][1])
        amount = self.rows[i][1]//2
        self.rows[i][1] -= amount
        self.rows.append(['Data'+str(len(self.rows)), amount, False])
        self.rebuild()

    def remove(self, i):
        self.capture()
        old = self.rows.pop(i)
        self.rows[0][1] += old[1]
        self.rebuild()

    def rebuild(self):
        if self.area.count():
            self.area.takeAt(0).widget().deleteLater()
        box = QWidget()
        self.area.addWidget(box)
        grid = QGridLayout(box)
        grid.setContentsMargins(0, 0, 0, 0)
        self.split = QSplitter(Qt.Horizontal)
        self.split.setHandleWidth(8)
        self.split.setChildrenCollapsible(False)
        grid.addWidget(self.split, 0, 0, 1, 6)
        for k, title in enumerate(['Device', 'Volume name', 'Size', 'File system', 'Bootable']):
            grid.addWidget(label(title, 'muted'), 1, k)
        self.fields = []
        self.filesystem_labels = []
        for i, (name, size, boot) in enumerate(self.rows):
            self.split.addWidget(tile('', i))
            self.split.widget(i).setEnabled(False)
            edit, spin, flag = QLineEdit(name), QSpinBox(), QCheckBox()
            spin.setSuffix(' MiB')
            spin.setEnabled(len(self.rows)>1)
            flag.setChecked(boot)
            flag.setEnabled(not self.raw)
            remove = button('−', lambda i=i:self.remove(i))
            remove.setEnabled(len(self.rows)>1)
            kind = label(hdf.profile_kind(self.filesystem.currentData()))
            self.filesystem_labels.append(kind)
            for k, w in enumerate([label(f'{self.dev(i)}'), edit, spin, kind, flag, remove]):
                grid.addWidget(w, i+2, k)
            self.fields.append((edit, spin, flag))
            spin.editingFinished.connect(lambda i=i:self.resize_row(i))
        self.split.splitterMoved.connect(self.drag)
        self.sync()

    def resize_row(self, i):
        if len(self.rows)>1:
            j = i+1 if i+1<len(self.rows) else i-1
            n = self.fields[i][1].value()
            self.rows[j][1] += self.rows[i][1]-n
            self.rows[i][1] = n
            self.sync()

    def drag(self, pos, i):
        widths = self.split.sizes()
        a, b = self.rows[i-1], self.rows[i]
        total = a[1]+b[1]
        a[1] = max(8, min(total-8, round(total*widths[i-1]/max(1, widths[i-1]+widths[i]))))
        b[1] = total-a[1]
        self.sync(False)

    def sync(self, adjust=True):
        for i, (_, n, _) in enumerate(self.rows):
            j = i+1 if i+1<len(self.rows) else i-1
            spin = self.fields[i][1]
            spin.setRange(8, n+self.rows[j][1]-8)
            spin.setValue(n)
            self.split.widget(i).setText(f'{self.dev(i)}\n{space(n)}')
        if adjust:
            self.split.setSizes([r[1]*100 for r in self.rows])
        self.add.setEnabled(not self.raw and len(self.rows)<8 and max(r[1] for r in self.rows)>=16)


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


class Toolbox(QWidget):
    busy = False
    process = None
    mounted = False
    image = None

    def __init__(self):
        super().__init__()
        self.setObjectName('body')
        self.setWindowTitle('AmiDisk Toolbox')
        self.resize(1000, 665)
        self.settings = QSettings('AmiOS', 'AmiDisk')
        self.backup = Path(self.settings.value('backup', str(Path.home()/'AmiDisk Backups')))
        self.recent = self.settings.value('recent', [], type=list)
        self.setAcceptDrops(True)
        layout = QVBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.setSpacing(0)
        top = panel(layout, 'bar', True, 6)
        brand = label('')
        brand.setPixmap(icon('disk').pixmap(45, 34))
        top.addWidget(brand)
        rainbow = label('////', 'bold')
        rainbow.setTextFormat(Qt.RichText)
        rainbow.setText(''.join('<font color="'+c+'">/</font>' for c in ['#15a4ef','#26b36c','#ffb800','#fa4020']))
        top.addWidget(rainbow)
        top.addWidget(label('AmiDisk Toolbox', 'bold'))
        top.addStretch()
        top.addWidget(label('0.20.0 dev1   •   Experimental', 'muted'))
        bar = panel(layout, horizontal=True, margin=3)
        self.locked = []
        for title, fn in [('▣   Open HDF', self.choose), ('＋   New HDF', self.new),
                          ('✓   Verify', self.verify), ('◎   Backups', self.backups)]:
            b = button(title, fn, 'tool')
            bar.addWidget(b)
            if fn != self.backups:
                self.locked.append(b)
            bar.addWidget(label('│', 'muted'))
        self.check = self.locked[-1]
        self.check.setEnabled(False)
        bar.addStretch()
        prefs = button('⚙  Settings', self.prefs, 'tool')
        self.locked.append(prefs)
        bar.addWidget(prefs)
        body = panel(layout, horizontal=True, margin=0, stretch=1)
        side = panel(body, 'side')
        side.parentWidget().setFixedWidth(228)
        side.addWidget(label('Disk images', 'bold'))
        self.list = QListWidget()
        self.list.setObjectName('recent')
        self.list.setIconSize(QSize(43, 36))
        self.list.itemClicked.connect(lambda item:self.load(Path(item.toolTip())))
        self.locked.append(self.list)
        side.addWidget(self.list)
        side.addWidget(label('Powered by libPFS3', 'muted'))
        self.history()
        main = panel(body, margin=16, stretch=1)
        self.name = label('Open or create an HDF', 'title')
        self.desc = label('Choose a disk image above or drop one here.', 'muted')
        main.addWidget(self.name)
        main.addWidget(self.desc)
        self.parts = panel(main, horizontal=True, margin=0)
        self.locked.append(self.parts.parentWidget())
        row = panel(main, horizontal=True, margin=0)
        self.volume = label('', 'bold')
        row.addWidget(self.volume)
        self.status = label('')
        row.addWidget(self.status)
        row.addStretch()
        self.rw = QCheckBox('Read && write')
        row.addWidget(self.rw)
        self.mountButton = button('Mount', self.toggle)
        row.addWidget(self.mountButton)
        self.mountButton.setEnabled(False)
        self.rw.setEnabled(False)
        self.locked.append(self.rw)
        self.free = label('', 'muted')
        main.addWidget(self.free)
        self.files = QListWidget()
        self.files.setViewMode(QListView.IconMode)
        self.files.setMovement(QListView.Static)
        self.files.setResizeMode(QListView.Adjust)
        self.files.setGridSize(QSize(143, 125))
        self.files.setIconSize(QSize(96, 79))
        self.files.setWordWrap(True)
        self.files.setAcceptDrops(False)
        self.files.itemDoubleClicked.connect(self.enter)
        main.addWidget(self.files, 1)
        self.drop = label('Drop an HDF here', 'drop')
        self.drop.setAlignment(Qt.AlignCenter)
        main.addWidget(self.drop)
        row = panel(main, horizontal=True, margin=0)
        self.note = label('Read-only by default', 'muted')
        row.addWidget(self.note)
        row.addStretch()
        self.explore = button('▣   Open in file manager', self.explorer, 'blue')
        row.addWidget(self.explore)
        self.explore.setEnabled(False)
        self.timer = QTimer(self)
        self.timer.timeout.connect(self.poll)

    def history(self):
        self.list.clear()
        for name in self.recent:
            item = QListWidgetItem(icon('disk'), Path(name).name)
            item.setToolTip(name)
            self.list.addItem(item)
        if self.image:
            self.list.setCurrentRow(0)

    def choose(self):
        name = QFileDialog.getOpenFileName(self, 'Open disk image', '', 'Images (*.hdf *.HDF *.img *.bak);;All (*)')[0]
        if name:
            self.load(Path(name))

    def new(self):
        dialog = Wizard(self)
        if dialog.exec():
            self.load(dialog.output)
        dialog.deleteLater()

    def load(self, path, selected=0):
        if self.process or self.busy:
            return
        try:
            path = path.absolute()
            if not path.is_file() or path.is_symlink():
                raise ValueError('Choose a regular image file.')
            parts = []
            for line in hdf.run(hdf.BIN/'fusepfs3', '--probe', path).splitlines():
                idx, dev, _, size = line.split('\t')
                opts = ['--raw'] if idx=='raw' else ['--partition', str(int(idx))]
                info = hdf.run(hdf.BIN/'pfs3tool', 'info', path, *opts)
                data = dict(x.split(':', 1) for x in info.splitlines() if ':' in x)
                free = (int(data['Free blocks'])-int(data['Always-free reserve']))*int(data['Filesystem block'].split()[0])
                flavor = ('Indexed PFS3' + (' + large files' if 'LARGEFILE' in data['Options'] else '')
                          if 'INDEXING' in data['Options'] else 'Large-file PFS2'
                          if 'LARGEFILE' in data['Options'] else data['Root disk type'].split()[0])
                parts.append((idx, dev, data['Volume name'].strip(), int(size), free, flavor))
            if not parts:
                raise ValueError('No PFS3 volumes')
            total = path.stat().st_size
        except Exception as exc:
            self.history()
            QMessageBox.warning(self, 'Cannot open image', str(exc))
            return
        self.image = path
        self.recent = ([str(path)]+[x for x in self.recent if x!=str(path)])[:15]
        self.settings.setValue('recent', self.recent)
        self.history()
        self.name.setText(path.name)
        self.desc.setText(space(total/hdf.MIB)+'    •    '+('Raw volume' if parts[0][0]=='raw'
                          else 'RDB partitioned image    •    PFS volumes shown'))
        self.volumes = parts
        self.check.setEnabled(True)
        self.mountButton.setEnabled(True)
        self.select(min(selected, len(parts)-1))

    def select(self, i):
        self.selected = i
        while self.parts.count():
            self.parts.takeAt(0).widget().deleteLater()
        for k, (idx, dev, name, size, _, _) in enumerate(self.volumes):
            b = tile(('' if idx=='raw' else dev+'   ')+name+'\n'+space(size/hdf.MIB), k, k==i)
            b.clicked.connect(lambda checked=False, k=k:self.select(k))
            self.parts.addWidget(b, max(1, size//1024))
        self.idx, dev, name, size, free, self.flavor = self.volumes[i]
        self.volume.setText(name+':')
        self.free.setText(self.flavor+'   •   '+space(free/hdf.MIB)+' available at open')
        self.status.setText('○  Unmounted')
        self.status.setStyleSheet('color:#505869')
        self.rw.setChecked(False)
        self.rw.setEnabled(self.image.suffix.lower()!='.bak')
        self.drop.setText('Mount to browse   •   Enable writes to import files')
        self.note.setText('Read-only by default')

    def verify(self):
        task(self, 'Checking selected volume and reading file data…',
             lambda:hdf.verify(self.image, self.idx),
             lambda:self.note.setText('✓  Volume checks passed   •   No content comparison'))

    def prefs(self):
        path = QFileDialog.getExistingDirectory(self, 'Choose backup directory', str(self.backup))
        if path:
            self.backup = Path(path)
            self.settings.setValue('backup', path)

    def backups(self):
        try:
            self.backup.mkdir(mode=0o700, parents=True, exist_ok=True)
            QDesktopServices.openUrl(QUrl.fromLocalFile(str(self.backup)))
        except OSError as exc:
            QMessageBox.warning(self, 'Backup folder', str(exc))

    def toggle(self):
        if self.process:
            try:
                hdf.run('fusermount3', '-u', self.mount)
                self.mountButton.setEnabled(False)
                self.explore.setEnabled(False)
            except Exception as exc:
                QMessageBox.warning(self, 'Close files before unmounting', str(exc))
            return
        args = [hdf.BIN/'fusepfs3']
        if self.idx!='raw':
            args += ['--partition', self.idx]
        try:
            if self.rw.isChecked():
                if QMessageBox.question(self, 'Experimental writes',
                        'Close the emulator and all other users of this image first.\n'
                        'The GUI will not make a full-image backup. Make and verify\n'
                        'your own backup first, or use a disposable copy.\n\n'
                        'The transaction journal remains enabled for write recovery.\n\n'
                        'Continue?', QMessageBox.Yes|QMessageBox.No, QMessageBox.No)!=QMessageBox.Yes:
                    return
                args += ['--read-write', '--no-backup']
            self.log = tempfile.TemporaryFile()
            self.mount = Path(tempfile.mkdtemp(prefix='AmiDisk-'))
            self.process = subprocess.Popen(args+[self.image, self.mount], stdout=self.log, stderr=self.log)
        except OSError as exc:
            QMessageBox.warning(self, 'Mount failed', str(exc))
            return
        self.folder = Path()
        for w in self.locked+[self.mountButton]:
            w.setEnabled(False)
        self.status.setText('Mounting…')
        self.note.setText('Please wait…')
        self.timer.start(350)

    def poll(self):
        if self.process.poll() is not None:
            self.timer.stop()
            self.log.seek(0)
            log = self.log.read().decode(errors='replace')
            self.log.close()
            failed = self.process.returncode or not self.mounted
            self.process = None
            self.mounted = False
            self.files.clear()
            self.explore.setEnabled(False)
            self.mountButton.setText('Mount')
            for w in self.locked+[self.mountButton]:
                w.setEnabled(True)
            try:
                self.mount.rmdir()
            except OSError:
                log += '\nCheck mount directory '+str(self.mount)
                failed = True
            self.select(self.selected)
            if failed:
                QMessageBox.warning(self, 'Mount session ended', log[-1500:])
            elif not self.busy:
                self.load(self.image, self.selected)
        elif not self.mounted and os.path.ismount(self.mount):
            self.mounted = True
            self.mountButton.setEnabled(True)
            self.mountButton.setText('⏏   Unmount')
            self.status.setText('●  Mounted')
            self.status.setStyleSheet('color:#087e42')
            self.note.setText('✓  Writable mount; no full-image backup' if self.rw.isChecked() else 'Read-only')
            self.explore.setEnabled(True)
            self.drop.setText('⇧   Drop files and folders here' if self.rw.isChecked() else 'Read-only   •   Browse or copy files out')
            self.refresh()

    def refresh(self):
        self.files.clear()
        try:
            if self.folder.parts:
                self.files.addItem(QListWidgetItem(icon('drawer'), '..'))
            for p in sorted((self.mount/self.folder).iterdir(), key=lambda x:x.name.lower()):
                pic = icon('drawer') if p.is_dir() else self.style().standardIcon(QStyle.SP_FileIcon)
                self.files.addItem(QListWidgetItem(pic, p.name))
            self.free.setText(self.flavor+'   •   '+space(shutil.disk_usage(self.mount).free/hdf.MIB)
                              +' free    •    /'+'/'.join(self.folder.parts))
        except OSError as exc:
            self.note.setText(str(exc))

    def enter(self, item):
        p = self.folder/item.text()
        if item.text()=='..':
            self.folder = self.folder.parent
        elif (self.mount/p).is_dir() and not (self.mount/p).is_symlink():
            self.folder = p
        else:
            self.explorer()
            return
        self.refresh()

    def explorer(self):
        if self.mounted and os.path.ismount(self.mount):
            QDesktopServices.openUrl(QUrl.fromLocalFile(str(self.mount/self.folder)))

    def dragEnterEvent(self, event):
        if not self.busy and event.mimeData().hasUrls() and (
                not self.process or (self.mounted and self.rw.isChecked())):
            event.setDropAction(Qt.CopyAction)
            event.accept()

    def dropEvent(self, event):
        urls = event.mimeData().urls()
        if self.busy or not urls or not all(u.isLocalFile() for u in urls):
            return
        paths = [Path(u.toLocalFile()) for u in urls]
        if not self.process and len(paths)==1:
            self.load(paths[0])
        elif self.mounted and self.rw.isChecked():
            task(self, 'Copying to volume…', lambda:import_items(self.mount, self.folder, paths),
                 lambda:self.refresh() if self.mounted else None)
        else:
            return
        event.setDropAction(Qt.CopyAction)
        event.accept()

    def closeEvent(self, event):
        if self.process or self.busy:
            event.ignore()
            QMessageBox.information(self, 'Disk in use', 'Finish operations and unmount the volume before closing.')


if __name__ == '__main__':
    if '--self-test' in sys.argv:
        scratch = tempfile.TemporaryDirectory()
        os.environ['XDG_CONFIG_HOME'] = scratch.name
    app = QApplication(sys.argv)
    app.setStyle('Fusion')
    app.setStyleSheet(STYLE)
    app.setWindowIcon(icon('disk'))
    window = Toolbox()
    window.show()
    if '--self-test' in sys.argv:
        with tempfile.TemporaryDirectory() as d:
            dialog = Wizard(window)
            dialog.show()
            dialog.path.setText(d+'/sample.hdf')
            dialog.games.setChecked(True)
            dialog.forward()
            assert dialog.rows==[['WHDLoad',65535,False]] and dialog.dev(0)=='DH1'
            assert not dialog.real.isEnabled()
            dialog.previous()
            dialog.games.setChecked(False)
            dialog.size.setValue(64)
            dialog.forward()
            dialog.append()
            dialog.remove(2)
            dialog.forward()
            dialog.forward()
            assert dialog.busy
            QTimer.singleShot(20000, app.quit)
            dialog.accepted.connect(app.quit)
            app.setQuitOnLastWindowClosed(False)
            app.exec()
            assert dialog.result()==1 and not dialog.busy
            window.load(dialog.output)
            window.select(1)
            app.processEvents()
            assert window.idx=='2' and not window.rw.isChecked()
            assert not icon('drawer').pixmap(64, 64).isNull()
            print('PASS AmiDisk wizard, format, probe and partition selection')
    else:
        if len(sys.argv)>1:
            window.load(Path(sys.argv[1]))
        sys.exit(app.exec())
