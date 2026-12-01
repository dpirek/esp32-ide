#!/usr/bin/python3
"""A small native project editor and ESP32 serial monitor."""

import codecs
import os
import re
import stat
import sys
import tempfile
from pathlib import Path

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Gdk", "4.0")
from gi.repository import Gdk, Gio, GLib, Gtk
import serial
from serial.tools import list_ports


BAUD_RATES = ("9600", "57600", "115200", "230400", "460800", "921600")
HIDDEN_DIRS = {".git", ".pio", "build", "managed_components", "__pycache__"}
MAX_FILE_BYTES = 2 * 1024 * 1024
MAX_LOG_CHARS = 160_000
C_STYLE = {".c", ".cpp", ".cc", ".h", ".hpp", ".ino", ".cxx", ".hh"}
SYNTAX = re.compile(
    r'(?P<comment>//[^\n]*|/\*[\s\S]*?\*/)|'
    r'''(?P<string>"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*')|'''
    r'(?P<directive>^[ \t]*\#[^\n]*)|'
    r'\b(?P<keyword>auto|bool|break|case|char|class|const|constexpr|continue|'
    r'default|do|double|else|enum|false|float|for|if|int|long|namespace|nullptr|'
    r'private|public|return|sizeof|static|struct|switch|true|typedef|uint8_t|'
    r'uint16_t|uint32_t|using|void|volatile|while)\b',
    re.MULTILINE,
)

CSS = """
window { background: #171b20; color: #e0e7ef; }
headerbar, .toolbar { background: #222830; color: #e0e7ef; }
.toolbar { padding: 8px 12px; border-bottom: 1px solid #39434e; }
.sidebar, .sidebar listview { background: #20262d; color: #e0e7ef; }
.sidebar row:selected { background: #34516a; color: white; }
.sidebar row { padding: 4px 7px; }
.section { font-size: 12px; font-weight: bold; letter-spacing: 1px; }
.muted { color: #aab8c8; }
textview, textview text { background: #171b20; color: #e0e7ef; }
.log, .log text { background: #13171b; color: #b9d9c7; }
textview text selection { background: #34516a; color: white; }
.status { padding: 5px 12px; background: #222830; }
paned > separator { background: #39434e; }
"""


def label(text, style=None):
    widget = Gtk.Label(label=text, xalign=0)
    if style:
        widget.add_css_class(style)
    return widget


def button(text, callback):
    widget = Gtk.Button(label=text)
    widget.connect("clicked", callback)
    return widget


def scroll(child):
    widget = Gtk.ScrolledWindow()
    widget.set_child(child)
    widget.set_policy(Gtk.PolicyType.AUTOMATIC, Gtk.PolicyType.AUTOMATIC)
    return widget


class EditorWindow(Gtk.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="ESP32 IDE")
        self.set_default_size(1130, 780)
        self.project = None
        self.current_file = None
        self.newline = "\n"
        self.bom = False
        self.ports = []
        self.device = None
        self.device_path = None
        self.decoder = None
        self.highlight_job = 0
        self.closing = False

        header = Gtk.HeaderBar()
        header.pack_start(button("Open Project…", self.choose_project))
        self.save_button = button("Save", lambda *_: self.save())
        self.save_button.set_sensitive(False)
        header.pack_start(self.save_button)
        self.set_titlebar(header)

        root = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self.set_child(root)
        toolbar = Gtk.Box(spacing=10)
        toolbar.add_css_class("toolbar")
        root.append(toolbar)
        toolbar.append(label("USB SERIAL", "section"))
        self.port_picker = Gtk.DropDown.new_from_strings(["No USB serial devices"])
        self.port_picker.set_size_request(230, -1)
        self.port_picker.connect("notify::selected", self.update_serial_controls)
        toolbar.append(self.port_picker)
        self.baud_picker = Gtk.DropDown.new_from_strings(BAUD_RATES)
        self.baud_picker.set_selected(2)
        toolbar.append(self.baud_picker)
        self.connect_button = button("Connect", self.toggle_serial)
        toolbar.append(self.connect_button)
        self.usb_status = label("", "muted")
        toolbar.append(self.usb_status)

        outer = Gtk.Paned(orientation=Gtk.Orientation.HORIZONTAL)
        outer.set_vexpand(True)
        root.append(outer)
        sidebar = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        sidebar.add_css_class("sidebar")
        sidebar.set_size_request(190, -1)
        outer.set_start_child(sidebar)
        outer.set_resize_start_child(False)
        outer.set_position(260)

        project_header = Gtk.Box(spacing=8)
        project_header.add_css_class("toolbar")
        sidebar.append(project_header)
        self.project_title = label("PROJECT FILES", "section")
        self.project_title.set_ellipsize(3)
        self.project_title.set_hexpand(True)
        project_header.append(self.project_title)
        self.refresh_button = button("Refresh", lambda *_: self.populate_tree())
        self.refresh_button.set_sensitive(False)
        project_header.append(self.refresh_button)

        factory = Gtk.SignalListItemFactory()
        factory.connect("setup", self.setup_tree_item)
        factory.connect("bind", self.bind_tree_item)
        factory.connect("unbind", self.unbind_tree_item)
        self.file_list = Gtk.ListView(factory=factory, single_click_activate=True)
        self.file_list.connect("activate", self.activate_file)
        file_scroll = scroll(self.file_list)
        file_scroll.set_vexpand(True)
        sidebar.append(file_scroll)

        main = Gtk.Paned(orientation=Gtk.Orientation.VERTICAL)
        outer.set_end_child(main)
        main.set_position(480)
        main.set_resize_end_child(False)
        editor_panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        main.set_start_child(editor_panel)
        self.file_title = label("Open a project folder to start editing")
        self.file_title.add_css_class("toolbar")
        self.file_title.set_ellipsize(3)
        editor_panel.append(self.file_title)
        self.editor = Gtk.TextView(monospace=True, editable=False)
        self.editor.set_left_margin(12)
        self.editor.set_right_margin(12)
        self.editor.set_top_margin(10)
        self.editor.set_bottom_margin(10)
        self.buffer = self.editor.get_buffer()
        self.buffer.connect("modified-changed", self.update_file_title)
        self.buffer.connect("changed", self.queue_highlight)
        for name, color in {
            "comment": "#91a1af", "string": "#accf91",
            "directive": "#e0ba82", "keyword": "#93c7ff",
        }.items():
            self.buffer.create_tag(name, foreground=color)
        editor_scroll = scroll(self.editor)
        editor_scroll.set_vexpand(True)
        editor_panel.append(editor_scroll)

        log_panel = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        main.set_end_child(log_panel)
        log_panel.set_size_request(-1, 145)
        log_header = Gtk.Box(spacing=8)
        log_header.add_css_class("toolbar")
        log_panel.append(log_header)
        log_title = label("DEVICE LOG", "section")
        log_title.set_hexpand(True)
        log_header.append(log_title)
        self.follow = Gtk.CheckButton(label="Auto-scroll", active=True)
        log_header.append(self.follow)
        log_header.append(button("Clear", lambda *_: self.log_buffer.set_text("")))
        log = Gtk.TextView(monospace=True, editable=False, cursor_visible=False)
        log.add_css_class("log")
        log.set_left_margin(12)
        log.set_right_margin(12)
        log.set_top_margin(8)
        log.set_wrap_mode(Gtk.WrapMode.CHAR)
        self.log_view = log
        self.log_buffer = log.get_buffer()
        self.log_end = self.log_buffer.create_mark(None, self.log_buffer.get_end_iter(), False)
        log_scroll = scroll(log)
        log_scroll.set_vexpand(True)
        log_panel.append(log_scroll)

        self.status = label("Ready", "muted")
        self.status.add_css_class("status")
        root.append(self.status)
        self.connect("close-request", self.on_close)
        self.refresh_ports()
        self.port_timer = GLib.timeout_add_seconds(1, self.refresh_ports)
        self.read_timer = GLib.timeout_add(40, self.read_serial)

    def choose_project(self, *_):
        chooser = Gtk.FileChooserNative.new(
            "Open Project Folder", self, Gtk.FileChooserAction.SELECT_FOLDER, "Open", "Cancel"
        )
        if self.project:
            chooser.set_current_folder(Gio.File.new_for_path(str(self.project)))
        chooser.connect("response", self.project_chosen)
        chooser.show()

    def project_chosen(self, chooser, response):
        folder = chooser.get_file() if response == Gtk.ResponseType.ACCEPT else None
        chooser.destroy()
        if folder and folder.get_path():
            self.confirm_changes(lambda: self.open_project(Path(folder.get_path())))

    def open_project(self, path):
        try:
            items = self.list_directory(path)
        except OSError as error:
            self.status.set_text(f"Cannot open folder: {error}")
            return
        self.project = path
        self.project_title.set_text(path.name or str(path))
        self.project_title.set_tooltip_text(str(path))
        self.refresh_button.set_sensitive(True)
        self.current_file = None
        self.buffer.set_text("")
        self.buffer.set_modified(False)
        self.editor.set_editable(False)
        self.file_title.set_text("Select a file to edit")
        self.file_title.set_tooltip_text(None)
        self.save_button.set_sensitive(False)
        self.populate_tree(items)
        self.status.set_text(str(path))

    @staticmethod
    def list_directory(path):
        entries = []
        for entry in path.iterdir():
            if entry.is_symlink():
                continue
            is_directory = entry.is_dir()
            if is_directory and entry.name in HIDDEN_DIRS:
                continue
            if is_directory or entry.is_file():
                entries.append((not is_directory, entry.name.casefold(), entry))
        model = Gio.ListStore.new(Gtk.StringObject)
        for is_file, _, entry in sorted(entries):
            item = Gtk.StringObject.new(entry.name)
            item.path = entry
            item.is_directory = not is_file
            model.append(item)
        return model

    def populate_tree(self, items=None):
        try:
            if items is None:
                items = self.list_directory(self.project)
        except OSError as error:
            self.status.set_text(f"Cannot refresh project: {error}")
            return
        self.tree = Gtk.TreeListModel.new(items, False, False, self.directory_children)
        selection = Gtk.SingleSelection.new(self.tree)
        selection.set_autoselect(False)
        selection.set_selected(Gtk.INVALID_LIST_POSITION)
        self.file_list.set_model(selection)

    def directory_children(self, item):
        if item.is_directory:
            try:
                return self.list_directory(item.path)
            except OSError as error:
                self.status.set_text(f"Cannot read folder: {error}")
        return None

    @staticmethod
    def setup_tree_item(_factory, row):
        expander = Gtk.TreeExpander()
        content = Gtk.Box(spacing=7)
        content.append(Gtk.Image())
        name = label("")
        name.set_ellipsize(3)
        content.append(name)
        expander.set_child(content)
        row.set_child(expander)

    @staticmethod
    def bind_tree_item(_factory, row):
        expander = row.get_child()
        tree_row = row.get_item()
        item = tree_row.get_item()
        expander.set_list_row(tree_row)
        content = expander.get_child()
        icon = "folder-symbolic" if item.is_directory else "text-x-generic-symbolic"
        content.get_first_child().set_from_icon_name(icon)
        content.get_last_child().set_text(item.get_string())

    @staticmethod
    def unbind_tree_item(_factory, row):
        row.get_child().set_list_row(None)

    def activate_file(self, _view, position):
        row = self.tree.get_row(position)
        item = row.get_item()
        if item.is_directory:
            row.set_expanded(not row.get_expanded())
        elif item.path != self.current_file:
            self.confirm_changes(lambda: self.open_file(item.path))

    def open_file(self, path):
        try:
            with path.open("rb") as file:
                data = file.read(MAX_FILE_BYTES + 1)
            if len(data) > MAX_FILE_BYTES or b"\0" in data:
                raise ValueError("Only text files up to 2 MiB are supported")
            source = data.decode("utf-8-sig")
        except (OSError, ValueError) as error:
            self.status.set_text(f"Cannot open {path.name}: {error}")
            return
        self.current_file = path
        self.bom = data.startswith(codecs.BOM_UTF8)
        self.newline = "\r\n" if "\r\n" in source and "\n" not in source.replace("\r\n", "") else "\n"
        self.buffer.set_enable_undo(False)
        self.buffer.set_text(source.replace("\r\n", "\n") if self.newline == "\r\n" else source)
        self.buffer.set_enable_undo(True)
        self.buffer.set_modified(False)
        self.buffer.place_cursor(self.buffer.get_start_iter())
        self.update_file_title()
        self.editor.set_editable(True)
        self.editor.grab_focus()
        self.status.set_text(str(path))

    def update_file_title(self, *_):
        if self.current_file:
            relative = str(self.current_file.relative_to(self.project))
            modified = self.buffer.get_modified()
            self.file_title.set_text(f"{relative}  •" if modified else relative)
            self.file_title.set_tooltip_text(relative)
            self.save_button.set_sensitive(modified)

    def save(self):
        if not self.current_file or not self.buffer.get_modified():
            return True
        path = self.current_file
        temporary = None
        try:
            mode = stat.S_IMODE(path.stat().st_mode)
            source = self.buffer.get_text(*self.buffer.get_bounds(), True)
            with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
                temporary = Path(file.name)
                os.fchmod(file.fileno(), mode)
                file.write(source.replace("\n", self.newline).encode(
                    "utf-8-sig" if self.bom else "utf-8"
                ))
            temporary.replace(path)
        except OSError as error:
            self.status.set_text(f"Cannot save {path.name}: {error}")
            return False
        finally:
            if temporary:
                temporary.unlink(missing_ok=True)
        self.buffer.set_modified(False)
        self.status.set_text(f"Saved {path.name}")
        return True

    def confirm_changes(self, proceed):
        if not self.buffer.get_modified():
            proceed()
            return
        dialog = Gtk.MessageDialog(
            transient_for=self, modal=True, text=f"Save changes to {self.current_file.name}?"
        )
        dialog.add_button("Cancel", Gtk.ResponseType.CANCEL)
        dialog.add_button("Discard", Gtk.ResponseType.REJECT)
        dialog.add_button("Save", Gtk.ResponseType.ACCEPT)
        dialog.set_default_response(Gtk.ResponseType.ACCEPT)

        def respond(_dialog, response):
            dialog.destroy()
            if response == Gtk.ResponseType.REJECT or (
                response == Gtk.ResponseType.ACCEPT and self.save()
            ):
                proceed()

        dialog.connect("response", respond)
        dialog.present()

    def queue_highlight(self, *_):
        if self.highlight_job:
            GLib.source_remove(self.highlight_job)
        self.highlight_job = GLib.timeout_add(180, self.highlight)

    def highlight(self):
        self.highlight_job = 0
        start, end = self.buffer.get_bounds()
        self.buffer.remove_all_tags(start, end)
        if self.current_file and self.current_file.suffix.lower() in C_STYLE and end.get_offset() < 180_000:
            for match in SYNTAX.finditer(self.buffer.get_text(start, end, True)):
                self.buffer.apply_tag_by_name(
                    match.lastgroup,
                    self.buffer.get_iter_at_offset(match.start()),
                    self.buffer.get_iter_at_offset(match.end()),
                )
        return GLib.SOURCE_REMOVE

    def refresh_ports(self):
        previous = self.port_picker.get_selected()
        selected = self.ports[previous][0] if previous < len(self.ports) else None
        ports = [
            (port.device, port.description, port.vid != 0x303A)
            for port in list_ports.comports()
            if port.vid is not None or port.device.startswith(("/dev/ttyACM", "/dev/ttyUSB"))
        ]
        ports.sort(key=lambda port: (port[2], port[0]))
        if ports != self.ports:
            self.ports = ports
            names = [f"{Path(path).name}  ·  {description}" for path, description, _ in ports]
            self.port_picker.set_model(Gtk.StringList.new(names or ["No USB serial devices"]))
            self.port_picker.set_selected(next(
                (index for index, port in enumerate(ports) if port[0] == selected), 0
            ))
        if self.device and all(path != self.device_path for path, _, _ in ports):
            self.disconnect_serial("Device unplugged")
        self.update_serial_controls()
        return GLib.SOURCE_CONTINUE

    def update_serial_controls(self, *_):
        connected = self.device is not None
        self.port_picker.set_sensitive(bool(self.ports) and not connected)
        self.baud_picker.set_sensitive(not connected)
        self.connect_button.set_sensitive(connected or bool(self.ports))
        self.connect_button.set_label("Disconnect" if connected else "Connect")
        if connected:
            self.usb_status.set_text(f"Monitoring {self.device_path}")
        elif self.ports:
            count = len(self.ports)
            self.usb_status.set_text(f"{count} USB serial device{'s' if count != 1 else ''}")
        else:
            self.usb_status.set_text("No device detected")

    def toggle_serial(self, *_):
        if self.device:
            self.disconnect_serial("Monitor disconnected")
            return
        index = self.port_picker.get_selected()
        if index >= len(self.ports):
            return
        path = self.ports[index][0]
        baud = int(BAUD_RATES[self.baud_picker.get_selected()])
        try:
            device = serial.Serial(baudrate=baud, timeout=0, exclusive=True)
            device.dtr = False
            device.rts = False
            device.port = path
            device.open()
        except (OSError, serial.SerialException) as error:
            self.append_log(f"\n[Cannot open {path}: {error}]\n")
            self.status.set_text(f"Cannot open {path}")
            return
        self.device = device
        self.device_path = path
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.append_log(f"\n[Connected to {path} at {baud} baud]\n")
        self.status.set_text(f"Connected to {path}")
        self.update_serial_controls()

    def disconnect_serial(self, reason):
        if self.device:
            self.device.close()
            self.device = None
            self.device_path = None
            self.append_log(self.decoder.decode(b"", final=True) + f"\n[{reason}]\n")
            self.status.set_text(reason)
            self.update_serial_controls()

    def read_serial(self):
        if self.device:
            try:
                data = self.device.read(8192)
            except (OSError, serial.SerialException) as error:
                self.disconnect_serial(f"Serial connection ended: {error}")
            else:
                if data:
                    self.append_log(self.decoder.decode(data))
        return GLib.SOURCE_CONTINUE

    def append_log(self, message):
        self.log_buffer.insert(self.log_buffer.get_end_iter(), message.replace("\r", "").replace("\0", ""))
        excess = self.log_buffer.get_char_count() - MAX_LOG_CHARS
        if excess > 0:
            self.log_buffer.delete(self.log_buffer.get_start_iter(), self.log_buffer.get_iter_at_offset(excess))
        if self.follow.get_active():
            self.log_view.scroll_mark_onscreen(self.log_end)

    def on_close(self, *_):
        if self.buffer.get_modified() and not self.closing:
            self.confirm_changes(self.close_window)
            return True
        self.disconnect_serial("Monitor disconnected")
        for timer in (self.port_timer, self.read_timer, self.highlight_job):
            if timer:
                GLib.source_remove(timer)
        return False

    def close_window(self):
        self.closing = True
        self.close()


class EspApplication(Gtk.Application):
    def __init__(self):
        super().__init__(application_id="io.github.esp32ide.Editor", flags=Gio.ApplicationFlags.HANDLES_OPEN)
        for name, key, method in (
            ("save", "<Primary>s", "save"),
            ("open-project", "<Primary>o", "choose_project"),
        ):
            action = Gio.SimpleAction.new(name, None)
            action.connect("activate", self.run_window_action, method)
            self.add_action(action)
            self.set_accels_for_action(f"app.{name}", [key])

    def run_window_action(self, _action, _parameter, method):
        window = self.get_active_window()
        if window:
            getattr(window, method)()

    def do_startup(self):
        Gtk.Application.do_startup(self)
        provider = Gtk.CssProvider()
        provider.load_from_data(CSS.encode())
        Gtk.StyleContext.add_provider_for_display(
            Gdk.Display.get_default(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
        )

    def do_activate(self):
        window = self.get_active_window() or EditorWindow(self)
        window.present()

    def do_open(self, files, _count, _hint):
        self.activate()
        path = files[0].get_path()
        window = self.get_active_window()
        if path and Path(path).is_dir():
            window.confirm_changes(lambda: window.open_project(Path(path)))
        else:
            window.status.set_text("Choose a local project folder")


if __name__ == "__main__":
    sys.exit(EspApplication().run(sys.argv))
