"""AmiDisk Toolbox. UI never writes image sectors directly."""
import configparser
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

try:
    from PySide6.QtCore import Qt, QTimer, QSize, QUrl, QSettings, QThread, QFileInfo, QMimeDatabase, QRectF
    from PySide6.QtGui import QIcon, QDesktopServices, QPainter, QPalette, QPen
    from PySide6.QtWidgets import *
except ImportError:
    from PyQt5.QtCore import Qt, QTimer, QSize, QUrl, QSettings, QThread, QFileInfo, QMimeDatabase, QRectF
    from PyQt5.QtGui import QIcon, QDesktopServices, QPainter, QPalette, QPen
    from PyQt5.QtWidgets import *
import hdf

# Compact, neutral controls like WHDGet. Keep the desktop font and palette.
STYLE = """
QWidget#bar, QWidget#side {background:palette(window);border-bottom:1px solid palette(midlight)}
QLabel#title {font-size:20px;font-weight:600}
QLabel#bold {font-weight:600}
QLabel#muted {color:palette(window-text)}
QLabel#step {background:palette(highlight);color:palette(highlighted-text);border-radius:5px;padding:8px}
QPushButton {border:1px solid palette(midlight);border-radius:5px;padding:5px 10px;background:palette(base)}
QPushButton:hover {border-color:palette(highlight)}
QPushButton:checked {background:palette(highlight);color:palette(highlighted-text)}
QPushButton#blue {background:#307de7;color:white;border:1px solid #2469d1;font-weight:500}
QPushButton:disabled, QPushButton#blue:disabled {background:palette(window);color:palette(mid);border:1px solid palette(midlight)}
QPushButton#partition:disabled {background:palette(base);color:palette(window-text)}
QPushButton#partition:checked:disabled {background:palette(highlight);color:palette(highlighted-text)}
QListWidget {border:1px solid palette(midlight);border-radius:5px;outline:0}
QListWidget::item {padding:3px;border-radius:3px}
QListWidget::item:selected {background:palette(highlight);color:palette(highlighted-text)}
QLabel#drop {padding:6px;color:palette(text)}
QSplitter::handle {background:palette(midlight)}
QLabel#empty {background:palette(base);border:1px solid palette(midlight);border-radius:5px}
"""


def icon(name):
    return QIcon(str(hdf.HERE / (name+'.svg')))


def configure_icon_theme():
    """Use the desktop's icon theme, including GTK desktops without Qt integration."""
    paths = list(QIcon.themeSearchPaths())
    home = Path.home()
    candidates = [home/'.icons', Path(os.environ.get('XDG_DATA_HOME', home/'.local/share'))/'icons']
    candidates += [Path(p)/'icons' for p in os.environ.get(
        'XDG_DATA_DIRS', '/usr/local/share:/usr/share').split(':') if p]
    for path in candidates:
        if path.is_dir() and str(path) not in paths:
            paths.append(str(path))
    QIcon.setThemeSearchPaths(paths)
    desktop = os.environ.get('XDG_CURRENT_DESKTOP', '').lower()
    gtk_desktop = any(x in desktop for x in ('pantheon', 'elementary', 'gnome', 'xfce', 'cinnamon', 'mate', 'unity'))
    configured = QIcon.themeName()
    if not configured or gtk_desktop:
        theme = ''
        # GSettings is authoritative on elementary OS/GNOME. No added dependency.
        if gtk_desktop and any(x in desktop for x in ('pantheon', 'elementary', 'gnome', 'unity', 'cinnamon')):
            try:
                schema = 'org.cinnamon.desktop.interface' if 'cinnamon' in desktop else 'org.gnome.desktop.interface'
                theme = subprocess.check_output(['gsettings', 'get', schema, 'icon-theme'],
                    text=True, stderr=subprocess.DEVNULL, timeout=1).strip().strip("'")
            except (OSError, subprocess.SubprocessError):
                pass
        if not theme:
            for version in ('gtk-3.0', 'gtk-4.0'):
                try:
                    conf = configparser.ConfigParser(interpolation=None)
                    conf.read(Path(os.environ.get('XDG_CONFIG_HOME', home/'.config'))/version/'settings.ini')
                    theme = conf.get('Settings', 'gtk-icon-theme-name', fallback='').strip()
                    if theme:
                        break
                except (OSError, configparser.Error):
                    pass
        if theme and any((Path(p)/theme/'index.theme').is_file() for p in paths):
            QIcon.setThemeName(theme)
        elif not configured:
            for fallback in ('Adwaita', 'breeze', 'hicolor'):
                if any((Path(p)/fallback/'index.theme').is_file() for p in paths):
                    QIcon.setThemeName(fallback)
                    break


def themed_icon(name, fallback):
    return QIcon.fromTheme(name, fallback)


def browser_icon(path):
    """Look up MIME icons in the same freedesktop theme as the file manager."""
    info = QFileInfo(str(path))
    if info.isDir():
        themed = QIcon.fromTheme('folder')
        return themed if not themed.isNull() else QFileIconProvider().icon(info)
    mime = QMimeDatabase().mimeTypeForFile(str(path), QMimeDatabase.MatchExtension)
    for name in (mime.iconName(), mime.genericIconName()):
        if name:
            themed = QIcon.fromTheme(name)
            if not themed.isNull():
                return themed
    return QFileIconProvider().icon(info)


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
    layout.setSpacing(6)
    parent.addWidget(w, stretch)
    return layout


def space(n):
    return ('%.2f GiB' % (n/1024)) if n>=1024 else ('%d MiB' % n)


def tile(title, i, active=False):
    b = QPushButton(title)
    b.setAutoDefault(False)
    b.setObjectName("partition")
    b.setMinimumHeight(44)
    b.setMinimumWidth(55)
    b.setSizePolicy(QSizePolicy.Ignored, QSizePolicy.Fixed)
    b.setToolTip(title)
    b.setCheckable(True)
    b.setChecked(active)
    return b


def usage_size(n, reference=0):
    """Human readable byte count; use GiB for large volumes and preserve small amounts."""
    if n >= 1024*hdf.MIB or (reference >= 1024*hdf.MIB and n >= 10*hdf.MIB):
        return f'{n/(1024*hdf.MIB):.2f} GiB'
    if 0 < n < hdf.MIB:
        return f'{max(1, round(n/1024))} KiB'
    return f'{n/hdf.MIB:.1f} MiB'


class UsageTile(QPushButton):
    """Selectable partition with a genuine used/free meter, even while mounted."""
    def __init__(self, title, total, available, active=False):
        super().__init__(title)
        self.title = title
        self.setAutoDefault(False)
        self.setCheckable(True)
        self.setChecked(active)
        self.setMinimumHeight(70)
        self.setMinimumWidth(55)
        self.setSizePolicy(QSizePolicy.Ignored, QSizePolicy.Fixed)
        self.set_usage(total, available)

    def set_usage(self, total, available):
        self.capacity = max(0, total)
        self.available = max(0, min(self.capacity, available))
        self.used = self.capacity-self.available
        self.used_fraction = self.used/self.capacity if self.capacity else 0
        self.summary = f'{usage_size(self.used, self.capacity)} used  ·  {usage_size(self.available, self.capacity)} free'
        details = (f'{self.title} — {usage_size(self.capacity)} virtual capacity\n'
                   f'{self.summary}\nUsed includes file system overhead and reserved space.')
        self.setToolTip(details)
        self.setAccessibleName(self.title)
        self.setAccessibleDescription(details)
        self.update()

    def paintEvent(self, event):
        painter = QPainter(self)
        painter.setRenderHint(QPainter.Antialiasing)
        pal = self.palette()
        group = QPalette.Active
        base = pal.color(group, QPalette.Base)
        outline = pal.color(group, QPalette.Highlight if self.isChecked() else QPalette.Mid)
        text_color = pal.color(group, QPalette.Text)
        accent = pal.color(group, QPalette.Highlight)
        track = pal.color(group, QPalette.Midlight)
        frame = QRectF(self.rect()).adjusted(1, 1, -1, -1)
        painter.setPen(QPen(outline, 2 if self.isChecked() or self.hasFocus() else 1))
        painter.setBrush(base)
        painter.drawRoundedRect(frame, 5, 5)
        painter.setPen(text_color)
        width = max(0, self.width()-16)
        metrics = painter.fontMetrics()
        title = f'{self.title}  ·  {usage_size(self.capacity)}'
        painter.drawText(QRectF(8, 5, width, 21), Qt.AlignCenter,
                         metrics.elidedText(title, Qt.ElideRight, width))
        painter.drawText(QRectF(8, 27, width, 20), Qt.AlignCenter,
                         metrics.elidedText(self.summary, Qt.ElideRight, width))
        bar = QRectF(8, self.height()-18, width, 10)
        painter.setPen(Qt.NoPen)
        painter.setBrush(track)
        painter.drawRoundedRect(bar, 3, 3)
        if self.used_fraction:
            painter.setBrush(accent)
            painter.drawRoundedRect(QRectF(bar.x(), bar.y(), bar.width()*self.used_fraction, bar.height()), 3, 3)
        painter.end()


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
        self.setWindowTitle('Create disk image')
        self.resize(900, 600)
        layout = QHBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        sidebar = panel(layout, 'side')
        sidebar.parentWidget().setFixedWidth(155)
        self.steps = []
        for i, title in enumerate(['Save location', 'Disk setup', 'Review']):
            w = label(title)
            sidebar.addWidget(w)
            self.steps.append(w)
        sidebar.addStretch()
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
        dest.addWidget(label('Save disk image', 'bold'))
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
        self.layoutType.addItems(['Partitioned disk (RDB)', 'Single volume (raw)'])
        dest.addWidget(label('Disk type'))
        dest.addWidget(self.layoutType)
        dest.addWidget(label('A partitioned disk works like an Amiga hard drive. A single volume is for emulators.', 'muted'))
        self.games = QCheckBox('Make a disk for WHDLoad games')
        self.games.toggled.connect(self.game_preset)
        dest.addWidget(self.games)
        devices = panel(dest, horizontal=True, margin=0)
        devices.addWidget(label('First drive number'))
        self.device = QSpinBox()
        self.device.setRange(0, 92)
        self.device.setPrefix('DH')
        devices.addWidget(self.device)
        devices.addWidget(label('Choose a number not already used by your Amiga.', 'muted'))
        self.layoutType.currentIndexChanged.connect(lambda i:self.device.setEnabled(i==0))
        dest.addStretch()
        row = panel(edit, horizontal=True, margin=0)
        self.emu = button('◉   Emulator', lambda: self.profile(False))
        self.real = button('○   Real Amiga', lambda: self.profile(True))
        for b in [self.emu, self.real]:
            b.setCheckable(True)
            row.addWidget(b)
        self.hint = label('', 'muted')
        self.hint.setWordWrap(True)
        edit.addWidget(self.hint)
        formats = panel(edit, horizontal=True, margin=0)
        formats.addWidget(label('File system'))
        self.filesystem = QComboBox()
        profile_titles = {hdf.CLASSIC: "Standard (PFS1)",
                          hdf.LARGE_FILE: "Files over 4 GiB (PFS2, experimental)",
                          hdf.INDEXED: "Indexed folders (PFS3, experimental)",
                          hdf.INDEXED_LARGE_FILE: "Indexed folders + large files (PFS3, experimental)"}
        for key, title in hdf.PROFILES.items():
            self.filesystem.addItem(profile_titles.get(key, title), key)
        self.filesystem.currentIndexChanged.connect(self.filesystem_changed)
        formats.addWidget(self.filesystem, 1)
        self.area = QVBoxLayout()
        edit.addLayout(self.area)
        self.add = button('＋   Add partition', self.append)
        edit.addWidget(self.add, 0, Qt.AlignLeft)
        row = panel(edit, horizontal=True, margin=0)
        row.addWidget(label('File system driver'))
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
        self.external = QCheckBox('Use a driver already configured in the emulator')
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
        self.hint.setText('Conservative Amiga 1200 internal IDE preset (up to 4 GiB per image)'
                          if self.hardware else 'Raw partition   •   Emulator supplies the filesystem' if self.raw
                          else 'For emulators with a compatible driver. Individual files may exceed 4 GiB.' if large_files
                          else 'For emulators. Individual files must be smaller than 4 GiB.')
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
        self.heading.setText(['Create a disk image', 'Set up the disk', 'Review your disk'][i])
        self.summary.setText('Choose where to save the image and how large it should be.' if not i else
                             f'{self.output.name}    •    {space(self.size.value())}    •    {"Raw" if self.raw else "RDB"}')
        self.next.setText(['Next', 'Review', 'Create image'][i])
        self.back.setText('Back' if i else 'Cancel')
        for j, w in enumerate(self.steps):
            w.setObjectName('step' if i==j else '')
            w.setStyleSheet('padding:8px;color:#087743' if j<i else 'padding:8px')
            w.style().unpolish(w)
            w.style().polish(w)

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
                QMessageBox.warning(self, 'File system', 'Large-file and indexed profiles require RDB images for emulation.')
                return
            chosen = 'External emulator handler'
            if not self.raw:
                try:
                    path, _, version = hdf.resolve_handler(
                        self.fs_profile, self.source, self.external_source,
                        required=self.hardware or hdf.is_large_file(self.fs_profile) or hdf.is_indexed(self.fs_profile) or any(row[2] for row in self.rows))
                except (OSError, ValueError) as exc:
                    QMessageBox.warning(self, 'File system driver', str(exc))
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
        self.resize(940, 660)
        configure_icon_theme()
        self.settings = QSettings('AmiOS', 'AmiDisk')
        self.backup = Path(self.settings.value('backup', str(Path.home()/'AmiDisk Backups')))
        self.recent = self.settings.value('recent', [], type=list)
        self.setAcceptDrops(True)
        layout = QVBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.setSpacing(0)
        bar = panel(layout, 'bar', True, 6)
        self.locked = []
        self.openButton = button('Open image…', self.choose)
        bar.addWidget(self.openButton)
        self.recentButton = QPushButton('Recent images')
        self.recentMenu = QMenu(self.recentButton)
        self.recentMenu.setToolTipsVisible(True)
        self.recentMenu.aboutToShow.connect(self.history)
        self.recentButton.setMenu(self.recentMenu)
        bar.addWidget(self.recentButton)
        self.newButton = button('Create image…', self.new, 'blue')
        bar.addWidget(self.newButton)
        self.check = button('Check disk', self.verify)
        self.check.setToolTip('Check the selected volume for file system errors')
        self.check.setEnabled(False)
        bar.addWidget(self.check)
        bar.addStretch()
        prefs = QPushButton('Settings')
        menu = QMenu(prefs)
        menu.addAction('Backup folder', self.backups)
        menu.addAction('Change backup folder…', self.prefs)
        prefs.setMenu(menu)
        bar.addWidget(prefs)
        self.locked.extend([self.openButton, self.recentButton, self.newButton, self.check, prefs])
        self.history()

        main = panel(layout, margin=9, stretch=1)
        self.name = label('No disk image open', 'title')
        self.desc = label('Amiga hard disk images (.hdf)', 'muted')
        self.desc.setWordWrap(True)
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
        self.rw = QCheckBox('Allow changes')
        self.rw.setToolTip('Enable copying files into the disk. Keep off to browse safely.')
        row.addWidget(self.rw)
        self.mountButton = button('Browse files', self.toggle, 'blue')
        self.mountButton.setToolTip('Mount the selected volume to browse its files')
        row.addWidget(self.mountButton)
        self.mountButton.setEnabled(False)
        self.rw.setEnabled(False)
        self.locked.append(self.rw)
        self.free = label('', 'muted')
        main.addWidget(self.free)
        self.diskControls = row.parentWidget()
        self.diskControls.hide()
        self.free.hide()

        nav = panel(main, horizontal=True, margin=0)
        self.navigation = nav.parentWidget()
        self.navigation.hide()
        self.up = button('Up', self.go_up)
        self.up.setIcon(themed_icon('go-up', self.style().standardIcon(QStyle.SP_ArrowUp)))
        nav.addWidget(self.up)
        self.location = QLineEdit()
        self.location.setReadOnly(True)
        self.location.setPlaceholderText('Folder location')
        nav.addWidget(self.location, 1)
        self.addFiles = button('Add files…', self.pick_files)
        self.addFolder = button('Add folder…', self.pick_folder)
        nav.addWidget(self.addFiles)
        nav.addWidget(self.addFolder)

        self.files = QListWidget()
        self.files.setViewMode(QListView.IconMode)
        self.files.setMovement(QListView.Static)
        self.files.setResizeMode(QListView.Adjust)
        self.files.setGridSize(QSize(120, 91))
        self.files.setIconSize(QSize(48, 48))
        self.files.setWordWrap(True)
        self.files.setAcceptDrops(False)
        self.files.itemDoubleClicked.connect(self.enter)
        self.empty = label('Open or create a disk image to get started.', 'empty')
        self.empty.setWordWrap(True)
        self.empty.setAlignment(Qt.AlignCenter)
        self.browser = QStackedWidget()
        self.browser.addWidget(self.empty)
        self.browser.addWidget(self.files)
        main.addWidget(self.browser, 1)
        self.drop = label('You can also drop an HDF here.', 'drop')
        self.drop.setAlignment(Qt.AlignCenter)
        main.addWidget(self.drop)
        row = panel(main, horizontal=True, margin=0)
        self.note = label('Read-only by default', 'muted')
        row.addWidget(self.note, 1)
        self.explore = button('Open in file manager', self.explorer)
        row.addWidget(self.explore)
        self.reset_browser('Open or create a disk image to get started.')
        self.last_usage_refresh = 0.0
        self.timer = QTimer(self)
        self.timer.timeout.connect(self.poll)

    def history(self):
        # Never offer removed, moved or unsupported symlink images. Preserve MRU order.
        recent = []
        for name in self.recent:
            try:
                p = Path(name).expanduser().absolute()
                if p.is_file() and not p.is_symlink() and str(p) not in recent:
                    recent.append(str(p))
            except (OSError, TypeError, ValueError):
                continue
        self.recent = recent[:15]
        self.settings.setValue('recent', self.recent)
        self.recentMenu.clear()
        if not self.recent:
            self.recentMenu.addAction('No recent images').setEnabled(False)
        for name in self.recent:
            p = Path(name)
            action = self.recentMenu.addAction(themed_icon('drive-harddisk', icon('disk')),
                                               p.name + ' — ' + str(p.parent))
            action.setToolTip(name)
            action.triggered.connect(lambda checked=False, p=p: self.load(p))
        if self.recent:
            self.recentMenu.addSeparator()
            self.recentMenu.addAction('Clear recent images', self.clear_history)

    def clear_history(self):
        self.recent = []
        self.history()

    def reset_browser(self, message):
        self.files.clear()
        self.empty.setText(message)
        self.browser.setCurrentWidget(self.empty)
        self.location.clear()
        self.navigation.hide()
        for w in (self.up, self.addFiles, self.addFolder, self.explore):
            w.setEnabled(False)

    def go_up(self):
        if self.mounted and self.mountButton.isEnabled() and self.folder.parts:
            self.folder = self.folder.parent
            self.refresh()

    def pick_files(self):
        paths, _ = QFileDialog.getOpenFileNames(self, 'Choose files to add')
        self.copy_in([Path(p) for p in paths])

    def pick_folder(self):
        path = QFileDialog.getExistingDirectory(self, 'Choose a folder to add')
        if path:
            self.copy_in([Path(path)])

    def copy_in(self, paths):
        if (not paths or self.busy or not self.mounted or not self.rw.isChecked()
                or not self.mountButton.isEnabled() or not os.path.ismount(self.mount)):
            return
        task(self, 'Copying files to disk…', lambda:import_items(self.mount, self.folder, paths),
             lambda:self.refresh() if self.mounted else None)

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
                block = int(data['Filesystem block'].split()[0])
                capacity = int(data['Volume logical blocks'].split()[0])*block
                free = max(0, int(data['Free blocks'])-int(data['Always-free reserve']))*block
                free = min(capacity, free)
                flavor = ('Indexed PFS3' + (' + large files' if 'LARGEFILE' in data['Options'] else '')
                          if 'INDEXING' in data['Options'] else 'Large-file PFS2'
                          if 'LARGEFILE' in data['Options'] else data['Root disk type'].split()[0])
                parts.append((idx, dev, data['Volume name'].strip(), int(size), free, flavor, capacity))
            if not parts:
                raise ValueError('No PFS3 volumes')
            stat = path.stat()
        except Exception as exc:
            self.history()
            QMessageBox.warning(self, 'Cannot open image', str(exc))
            return
        self.image = path
        self.recent = ([str(path)]+[x for x in self.recent if x!=str(path)])[:15]
        self.settings.setValue('recent', self.recent)
        self.history()
        self.name.setText(path.name)
        self.name.setToolTip(str(path))
        self.volumes = parts
        self.update_image_usage(stat)
        self.diskControls.show()
        self.free.show()
        self.check.setEnabled(True)
        self.mountButton.setEnabled(True)
        self.select(min(selected, len(parts)-1))

    def select(self, i):
        self.selected = i
        while self.parts.count():
            old = self.parts.takeAt(0).widget()
            old.hide()
            old.deleteLater()
        for k, (idx, dev, name, size, free, _, capacity) in enumerate(self.volumes):
            b = UsageTile(('' if idx=='raw' else dev+'   ')+name, capacity, free, k==i)
            b.clicked.connect(lambda checked=False, k=k:self.select(k))
            self.parts.addWidget(b, max(1, size//1024))
        self.idx, dev, name, size, free, self.flavor, capacity = self.volumes[i]
        self.volume.setText(name+':')
        self.show_volume_usage(capacity, free)
        self.status.setText('Not open')
        self.status.setStyleSheet('')
        self.rw.setChecked(False)
        self.rw.setEnabled(self.image.suffix.lower()!='.bak')
        self.reset_browser('Select a volume, then click Browse files.')
        self.drop.setText('To add files, tick Allow changes before browsing.' if self.rw.isEnabled()
                          else 'Backup images can only be opened read-only.')
        self.note.setText('Read-only by default')

    def update_image_usage(self, stat=None):
        try:
            stat = stat if stat is not None else self.image.stat()
        except OSError:
            return
        text = f'{usage_size(stat.st_size)} virtual image capacity'
        if hasattr(stat, 'st_blocks'):
            text += f'  •  {usage_size(stat.st_blocks*512)} allocated on Linux'
        text += '  •  ' + ('Single volume' if self.volumes[0][0]=='raw' else 'Partitioned disk (PFS volumes)')
        self.desc.setText(text)
        self.desc.setToolTip('Virtual capacity is the image file length. Linux allocation is the host file’s allocated blocks; sparse files can occupy much less space.')

    def show_volume_usage(self, capacity, available):
        self.free.setText(f'{self.flavor}  •  {usage_size(capacity-available, capacity)} used (incl. reserved)'
                          f'  •  {usage_size(available, capacity)} free')
        self.free.setWordWrap(True)

    def update_mounted_usage(self):
        """Refresh the selected volume only; never interpret the host mount directory as the HDF."""
        self.last_usage_refresh = time.monotonic()
        if not self.mounted or not self.mountButton.isEnabled():
            return
        try:
            if not os.path.ismount(self.mount):
                return
            stat = os.statvfs(self.mount)
            block = stat.f_frsize or stat.f_bsize
            capacity = stat.f_blocks*block
            idx, dev, name, size, _, flavor, expected = self.volumes[self.selected]
            if capacity != expected or not os.path.ismount(self.mount):
                return
            available = max(0, min(capacity, stat.f_bavail*block))
        except OSError:
            return
        self.volumes[self.selected] = (idx, dev, name, size, available, flavor, capacity)
        self.parts.itemAt(self.selected).widget().set_usage(capacity, available)
        self.show_volume_usage(capacity, available)
        self.update_image_usage()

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
                self.status.setText('Closing…')
                self.files.setEnabled(False)
                for w in (self.explore, self.up, self.addFiles, self.addFolder):
                    w.setEnabled(False)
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
            self.mountButton.setText('Browse files')
            self.mountButton.setToolTip('Mount the selected volume to browse its files')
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
            self.mountButton.setText('Close disk')
            self.mountButton.setToolTip('Unmount the volume safely before using it in an emulator')
            self.status.setText('Open')
            self.status.setStyleSheet('color:#087e42')
            self.note.setText('Changes allowed — no automatic backup' if self.rw.isChecked() else 'Read-only')
            self.explore.setEnabled(True)
            self.drop.setText('Drop files or folders here to add them.' if self.rw.isChecked() else 'Browse files, or open in your file manager to copy them out.')
            self.refresh()
        elif self.mounted and not self.busy and time.monotonic()-self.last_usage_refresh >= 2:
            self.update_mounted_usage()

    def refresh(self):
        self.files.clear()
        try:
            if self.folder.parts:
                self.files.addItem(QListWidgetItem(themed_icon('go-up', browser_icon(self.mount)), '..'))
            for p in sorted((self.mount/self.folder).iterdir(), key=lambda x:(not x.is_dir(), x.name.casefold())):
                self.files.addItem(QListWidgetItem(browser_icon(p), p.name))
            self.files.setEnabled(True)
            self.navigation.show()
            self.location.setText('/'+'/'.join(self.folder.parts))
            self.up.setEnabled(bool(self.folder.parts))
            self.addFiles.setEnabled(self.mounted and self.rw.isChecked())
            self.addFolder.setEnabled(self.mounted and self.rw.isChecked())
            self.empty.setText('This folder is empty.')
            self.browser.setCurrentWidget(self.files if self.files.count() else self.empty)
            self.update_mounted_usage()
        except OSError as exc:
            self.note.setText(str(exc))

    def enter(self, item):
        if not self.mounted or not self.mountButton.isEnabled():
            return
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
                not self.process or (self.mounted and self.rw.isChecked() and self.mountButton.isEnabled())):
            event.setDropAction(Qt.CopyAction)
            event.accept()

    def dropEvent(self, event):
        urls = event.mimeData().urls()
        if self.busy or not urls or not all(u.isLocalFile() for u in urls):
            return
        paths = [Path(u.toLocalFile()) for u in urls]
        if not self.process and len(paths)==1:
            self.load(paths[0])
        elif self.mounted and self.rw.isChecked() and self.mountButton.isEnabled():
            self.copy_in(paths)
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

