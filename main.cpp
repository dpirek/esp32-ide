#include <gtk/gtk.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <functional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
constexpr int max_file_size = 2 * 1024 * 1024;
constexpr int max_log_chars = 160000;
constexpr const char* baud_labels[] = {"9600", "57600", "115200", "230400", "460800", "921600", nullptr};
constexpr speed_t baud_speeds[] = {B9600, B57600, B115200, B230400, B460800, B921600};

constexpr const char* css = R"CSS(
window { background: #171b20; color: #e0e7ef; }
window.ide-window, window.ide-window > decoration, window.ide-window > contents,
window.ide-window headerbar { border-radius: 0; }
headerbar, .toolbar { background: #222830; color: #e0e7ef; }
headerbar { border-bottom: 1px solid #39434e; box-shadow: none; }
.toolbar { min-height: 30px; padding: 4px 10px; border-bottom: 1px solid #39434e; }
.rail { background: #1c2229; padding: 7px; border-right: 1px solid #39434e; }
button.icon-action {
    min-width: 28px; min-height: 28px; padding: 0;
    border: 1px solid transparent; border-radius: 0; box-shadow: none;
    background: transparent; color: #dbe4ed;
}
.rail button.icon-action { min-width: 34px; min-height: 34px; }
button.icon-action:hover { background: #2b353f; border-color: #465665; }
button.icon-action:checked { background: #2b4052; border-color: #55748d; color: #a9d7ff; }
button.icon-action:active { background: #34516a; }
button.icon-action:disabled { color: #758392; }
button.icon-action:focus-visible { outline: 1px solid #93c7ff; outline-offset: -2px; }
.sidebar, .sidebar listview { background: #20262d; color: #e0e7ef; }
.sidebar row { padding: 4px 7px; }
.sidebar row:selected, textview text selection { background: #34516a; color: white; }
.section { font-size: 12px; font-weight: bold; letter-spacing: 1px; }
.muted { color: #aab8c8; }
textview, textview text { background: #171b20; color: #e0e7ef; }
.log, .log text { background: #13171b; color: #b9d9c7; }
.footer { padding: 5px 10px; background: #222830; border-top: 1px solid #39434e; }
.footer dropdown > button { border-radius: 0; }
paned > separator {
    margin: 0; padding: 0; border: 0; box-shadow: none;
    background: transparent linear-gradient(#39434e, #39434e) center no-repeat;
}
paned.horizontal > separator { min-width: 5px; background-size: 1px 100%; }
paned.vertical > separator { min-height: 5px; background-size: 100% 1px; }
paned > separator:hover { background-image: linear-gradient(#7398b5, #7398b5); }
)CSS";

GtkWidget* label(const char* text, const char* style = nullptr) {
    auto* widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), 0);
    if (style)
        gtk_widget_add_css_class(widget, style);
    return widget;
}

GtkWidget* scrolled(GtkWidget* child) {
    auto* widget = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(widget), child);
    gtk_widget_set_vexpand(widget, true);
    return widget;
}

void set_label(GtkWidget* widget, const std::string& text) {
    gtk_label_set_text(GTK_LABEL(widget), text.c_str());
}

std::string display_path(const fs::path& path) {
    char* display = g_filename_display_name(path.c_str());
    std::string result(display);
    g_free(display);
    return result;
}

std::string buffer_text(GtkTextBuffer* buffer) {
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer, &start, &end);
    char* text = gtk_text_buffer_get_text(buffer, &start, &end, true);
    std::string result(text);
    g_free(text);
    return result;
}

void save_file(const fs::path& path, const std::string& bytes) {
    struct stat info {};
    if (lstat(path.c_str(), &info) < 0)
        throw std::system_error(errno, std::generic_category());
    if (!S_ISREG(info.st_mode))
        throw std::runtime_error("Expected a regular file");
    std::string temp = (path.parent_path() / ".esp32-save-XXXXXX").string();
    int fd = mkstemp(temp.data());
    if (fd < 0)
        throw std::system_error(errno, std::generic_category());

    int error = fchmod(fd, info.st_mode & 0777) < 0 ? errno : 0;
    for (size_t offset = 0; !error && offset < bytes.size();) {
        auto count = write(fd, bytes.data() + offset, bytes.size() - offset);
        if (count > 0)
            offset += count;
        else if (count == 0 || errno != EINTR)
            error = count == 0 ? EIO : errno;
    }
    if (close(fd) < 0 && !error)
        error = errno;
    if (!error && rename(temp.c_str(), path.c_str()) < 0)
        error = errno;
    if (error) {
        unlink(temp.c_str());
        throw std::system_error(error, std::generic_category());
    }
}

struct Port {
    fs::path path;
    std::string description;
    bool esp;
    bool operator==(const Port& other) const {
        return path == other.path && description == other.description && esp == other.esp;
    }
};

std::vector<Port> usb_ports(const fs::path& devices = "/dev",
                            const fs::path& tty_class = "/sys/class/tty") {
    std::vector<Port> ports;
    std::error_code error;
    for (fs::directory_iterator it(devices, error), end; !error && it != end; it.increment(error)) {
        auto name = it->path().filename().string();
        if (name.rfind("ttyUSB", 0) != 0 && name.rfind("ttyACM", 0) != 0)
            continue;
        std::string product;
        bool esp = false;
        std::error_code sys_error;
        auto sys = fs::canonical(tty_class / name / "device", sys_error);
        while (!sys_error && sys != sys.root_path()) {
            std::ifstream vendor(sys / "idVendor");
            std::string id;
            if (vendor >> id) {
                esp = id == "303a";
                std::ifstream product_file(sys / "product");
                std::getline(product_file, product);
                break;
            }
            sys = sys.parent_path();
        }
        ports.push_back({it->path(), product, esp});
    }
    std::sort(ports.begin(), ports.end(), [](const Port& a, const Port& b) {
        return a.esp == b.esp ? a.path < b.path : a.esp;
    });
    return ports;
}

int open_serial(const fs::path& port, speed_t speed) {
    int fd = open(port.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category());
    termios settings {};
    if (flock(fd, LOCK_EX | LOCK_NB) == 0 && tcgetattr(fd, &settings) == 0) {
        cfmakeraw(&settings);
        settings.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
        settings.c_cflag |= CLOCAL | CREAD;
        if (cfsetispeed(&settings, speed) == 0 && cfsetospeed(&settings, speed) == 0 &&
            tcsetattr(fd, TCSANOW, &settings) == 0) {
            int lines = TIOCM_DTR | TIOCM_RTS;
            ioctl(fd, TIOCMBIC, &lines);
            return fd;
        }
    }
    int error = errno;
    close(fd);
    throw std::system_error(error, std::generic_category());
}

struct Editor {
    GtkWidget* window;
    GtkWidget* project_title;
    GtkWidget* file_title;
    GtkWidget* status;
    GtkWidget* usb_status;
    GtkWidget* save_button;
    GtkWidget* refresh_button;
    GtkWidget* run_button;
    GtkWidget* stop_button;
    GtkWidget* editor;
    GtkWidget* log_view;
    GtkWidget* follow;
    GtkDropDown* port_picker;
    GtkDropDown* baud_picker;
    GtkListView* explorer;
    GtkTextBuffer* code;
    GtkTextBuffer* log;
    GtkTextMark* log_end;
    fs::path project;
    fs::path current_file;
    bool bom = false;
    bool crlf = false;
    bool closing = false;
    bool confirming = false;
    int serial_fd = -1;
    fs::path active_port;
    std::vector<Port> ports;
    std::string serial_pending;
    guint port_timer = 0;
    guint serial_timer = 0;
    guint highlight_timer = 0;

    explicit Editor(GtkApplication* app) {
        window = gtk_application_window_new(app);
        gtk_widget_add_css_class(window, "ide-window");
        gtk_window_set_title(GTK_WINDOW(window), "ESP32 IDE");
        gtk_window_set_default_size(GTK_WINDOW(window), 1130, 780);
        g_signal_connect(window, "close-request", G_CALLBACK(+[](GtkWindow*, Editor* self) -> gboolean {
            if (!self->closing && gtk_text_buffer_get_modified(self->code)) {
                self->confirm([self] {
                    self->closing = true;
                    gtk_window_close(GTK_WINDOW(self->window));
                });
                return true;
            }
            return false;
        }), this);

        auto* header = gtk_header_bar_new();
        gtk_window_set_titlebar(GTK_WINDOW(window), header);
        run_button = icon_button("media-playback-start-symbolic", "Run serial monitor", &Editor::start_serial);
        stop_button = icon_button("media-playback-stop-symbolic", "Stop serial monitor", &Editor::stop_serial);
        gtk_header_bar_pack_start(GTK_HEADER_BAR(header), run_button);
        gtk_header_bar_pack_start(GTK_HEADER_BAR(header), stop_button);
        add_action("open-project", "<Primary>o", &Editor::choose_project, app);
        add_action("save", "<Primary>s", &Editor::save_action, app);

        auto* frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_window_set_child(GTK_WINDOW(window), frame);
        auto* layout = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_vexpand(layout, true);
        gtk_box_append(GTK_BOX(frame), layout);
        auto* rail = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
        gtk_widget_add_css_class(rail, "rail");
        gtk_accessible_update_property(GTK_ACCESSIBLE(rail), GTK_ACCESSIBLE_PROPERTY_LABEL,
            "Project actions", -1);
        gtk_box_append(GTK_BOX(layout), rail);
        gtk_box_append(GTK_BOX(rail), icon_button("folder-open-symbolic",
            "Open project (Ctrl+O)", &Editor::choose_project));
        save_button = icon_button("document-save-symbolic", "Save file (Ctrl+S)", &Editor::save_action);
        gtk_widget_set_sensitive(save_button, false);
        gtk_box_append(GTK_BOX(rail), save_button);
        refresh_button = icon_button("view-refresh-symbolic", "Refresh project files", &Editor::refresh_tree);
        gtk_widget_set_sensitive(refresh_button, false);
        gtk_box_append(GTK_BOX(rail), refresh_button);

        auto* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_hexpand(root, true);
        gtk_box_append(GTK_BOX(layout), root);
        auto* horizontal = GTK_PANED(gtk_paned_new(GTK_ORIENTATION_HORIZONTAL));
        gtk_widget_set_vexpand(GTK_WIDGET(horizontal), true);
        gtk_box_append(GTK_BOX(root), GTK_WIDGET(horizontal));
        gtk_paned_set_position(horizontal, 260);
        gtk_paned_set_resize_start_child(horizontal, false);
        auto* sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(sidebar, "sidebar");
        gtk_widget_set_size_request(sidebar, 190, -1);
        gtk_paned_set_start_child(horizontal, sidebar);

        auto* project_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(project_header, "toolbar");
        gtk_box_append(GTK_BOX(sidebar), project_header);
        project_title = label("PROJECT FILES", "section");
        gtk_label_set_ellipsize(GTK_LABEL(project_title), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(project_title, true);
        gtk_box_append(GTK_BOX(project_header), project_title);
        auto* factory = gtk_signal_list_item_factory_new();
        g_signal_connect(factory, "setup", G_CALLBACK(setup_row), nullptr);
        g_signal_connect(factory, "bind", G_CALLBACK(bind_row), nullptr);
        g_signal_connect(factory, "unbind", G_CALLBACK(+[](GtkSignalListItemFactory*, GtkListItem* item) {
            gtk_tree_expander_set_list_row(GTK_TREE_EXPANDER(gtk_list_item_get_child(item)), nullptr);
        }), nullptr);
        explorer = GTK_LIST_VIEW(gtk_list_view_new(nullptr, factory));
        gtk_list_view_set_single_click_activate(explorer, true);
        g_signal_connect(explorer, "activate", G_CALLBACK(+[](GtkListView*, guint index, Editor* self) {
            self->activate_file(index);
        }), this);
        gtk_box_append(GTK_BOX(sidebar), scrolled(GTK_WIDGET(explorer)));

        auto* vertical = GTK_PANED(gtk_paned_new(GTK_ORIENTATION_VERTICAL));
        gtk_paned_set_end_child(horizontal, GTK_WIDGET(vertical));
        gtk_paned_set_position(vertical, 460);
        gtk_paned_set_resize_end_child(vertical, false);
        auto* editor_pane = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_paned_set_start_child(vertical, editor_pane);
        file_title = label("Open a project folder to start editing", "toolbar");
        gtk_label_set_ellipsize(GTK_LABEL(file_title), PANGO_ELLIPSIZE_END);
        gtk_box_append(GTK_BOX(editor_pane), file_title);
        editor = text_view(false);
        code = gtk_text_view_get_buffer(GTK_TEXT_VIEW(editor));
        gtk_text_buffer_create_tag(code, "comment", "foreground", "#91a1af", nullptr);
        gtk_text_buffer_create_tag(code, "string", "foreground", "#accf91", nullptr);
        gtk_text_buffer_create_tag(code, "directive", "foreground", "#e0ba82", nullptr);
        gtk_text_buffer_create_tag(code, "keyword", "foreground", "#93c7ff", nullptr);
        g_signal_connect(code, "modified-changed", G_CALLBACK(+[](GtkTextBuffer*, Editor* self) {
            self->update_title();
        }), this);
        g_signal_connect(code, "changed", G_CALLBACK(+[](GtkTextBuffer*, Editor* self) {
            self->queue_highlight();
        }), this);
        gtk_box_append(GTK_BOX(editor_pane), scrolled(editor));

        auto* log_pane = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_paned_set_end_child(vertical, log_pane);
        gtk_widget_set_size_request(log_pane, -1, 145);
        auto* log_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(log_header, "toolbar");
        gtk_box_append(GTK_BOX(log_pane), log_header);
        auto* log_title = label("DEVICE LOG", "section");
        gtk_widget_set_hexpand(log_title, true);
        gtk_box_append(GTK_BOX(log_header), log_title);
        follow = gtk_toggle_button_new();
        gtk_button_set_icon_name(GTK_BUTTON(follow), "go-bottom-symbolic");
        gtk_widget_add_css_class(follow, "icon-action");
        describe_button(follow, "Auto-scroll");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(follow), true);
        g_signal_connect(follow, "toggled", G_CALLBACK(+[](GtkToggleButton* button, Editor* self) {
            if (gtk_toggle_button_get_active(button))
                gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(self->log_view), self->log_end);
        }), this);
        gtk_box_append(GTK_BOX(log_header), follow);
        gtk_box_append(GTK_BOX(log_header), icon_button("edit-clear-all-symbolic",
            "Clear device log", &Editor::clear_log));
        log_view = text_view(false);
        gtk_widget_add_css_class(log_view, "log");
        gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(log_view), false);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(log_view), GTK_WRAP_CHAR);
        log = gtk_text_view_get_buffer(GTK_TEXT_VIEW(log_view));
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(log, &end);
        log_end = gtk_text_buffer_create_mark(log, nullptr, &end, false);
        gtk_box_append(GTK_BOX(log_pane), scrolled(log_view));

        auto* footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_add_css_class(footer, "footer");
        gtk_box_append(GTK_BOX(frame), footer);
        gtk_box_append(GTK_BOX(footer), label("USB SERIAL", "section"));
        port_picker = GTK_DROP_DOWN(gtk_drop_down_new(nullptr, nullptr));
        gtk_accessible_update_property(GTK_ACCESSIBLE(port_picker), GTK_ACCESSIBLE_PROPERTY_LABEL,
            "USB serial port", -1);
        gtk_box_append(GTK_BOX(footer), GTK_WIDGET(port_picker));
        baud_picker = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(baud_labels));
        gtk_drop_down_set_selected(baud_picker, 2);
        gtk_accessible_update_property(GTK_ACCESSIBLE(baud_picker), GTK_ACCESSIBLE_PROPERTY_LABEL,
            "Serial baud rate", -1);
        gtk_box_append(GTK_BOX(footer), GTK_WIDGET(baud_picker));
        usb_status = label("", "muted");
        gtk_box_append(GTK_BOX(footer), usb_status);
        status = label("Ready", "muted");
        gtk_label_set_ellipsize(GTK_LABEL(status), PANGO_ELLIPSIZE_END);
        gtk_label_set_xalign(GTK_LABEL(status), 1);
        gtk_widget_set_hexpand(status, true);
        gtk_box_append(GTK_BOX(footer), status);
        refresh_ports();
        port_timer = g_timeout_add_seconds(1, +[](gpointer data) -> gboolean {
            static_cast<Editor*>(data)->refresh_ports();
            return G_SOURCE_CONTINUE;
        }, this);
        serial_timer = g_timeout_add(40, +[](gpointer data) -> gboolean {
            static_cast<Editor*>(data)->read_serial();
            return G_SOURCE_CONTINUE;
        }, this);
    }

    ~Editor() {
        for (auto timer : {port_timer, serial_timer, highlight_timer}) {
            if (timer)
                g_source_remove(timer);
        }
        if (serial_fd >= 0)
            close(serial_fd);
    }

    struct Command {
        Editor* editor;
        void (Editor::*method)();
        void run() { (editor->*method)(); }
    };

    static void free_command(gpointer data, GClosure*) {
        delete static_cast<Command*>(data);
    }

    static void describe_button(GtkWidget* button, const char* title) {
        gtk_widget_set_tooltip_text(button, title);
        gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
    }

    GtkWidget* icon_button(const char* icon, const char* title, void (Editor::*method)()) {
        auto* widget = gtk_button_new_from_icon_name(icon);
        gtk_widget_add_css_class(widget, "icon-action");
        describe_button(widget, title);
        g_signal_connect_data(widget, "clicked", G_CALLBACK(+[](GtkButton*, Command* command) {
            command->run();
        }), new Command{this, method}, free_command, G_CONNECT_DEFAULT);
        return widget;
    }

    void add_action(const char* name, const char* key, void (Editor::*method)(), GtkApplication* app) {
        auto* action = g_simple_action_new(name, nullptr);
        g_signal_connect_data(action, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, Command* command) {
            command->run();
        }), new Command{this, method}, free_command, G_CONNECT_DEFAULT);
        g_action_map_add_action(G_ACTION_MAP(window), G_ACTION(action));
        g_object_unref(action);
        const char* keys[] = {key, nullptr};
        gtk_application_set_accels_for_action(app, (std::string("win.") + name).c_str(), keys);
    }

    static GtkWidget* text_view(bool editable) {
        auto* view = GTK_TEXT_VIEW(gtk_text_view_new());
        gtk_text_view_set_monospace(view, true);
        gtk_text_view_set_editable(view, editable);
        gtk_text_view_set_left_margin(view, 12);
        gtk_text_view_set_right_margin(view, 12);
        gtk_text_view_set_top_margin(view, 10);
        gtk_text_view_set_bottom_margin(view, 10);
        return GTK_WIDGET(view);
    }

    void choose_project() {
        auto* chooser = gtk_file_dialog_new();
        gtk_file_dialog_set_title(chooser, "Open Project Folder");
        if (!project.empty()) {
            auto* folder = g_file_new_for_path(project.c_str());
            gtk_file_dialog_set_initial_folder(chooser, folder);
            g_object_unref(folder);
        }
        auto* window_ref = new GWeakRef;
        g_weak_ref_init(window_ref, G_OBJECT(window));
        gtk_file_dialog_select_folder(chooser, GTK_WINDOW(window), nullptr,
            +[](GObject* source, GAsyncResult* result, gpointer data) {
                auto* ref = static_cast<GWeakRef*>(data);
                auto* window = GTK_WINDOW(g_weak_ref_get(ref));
                g_weak_ref_clear(ref);
                delete ref;
                auto* folder = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, nullptr);
                if (window && gtk_window_get_application(window) && folder) {
                    auto* self = static_cast<Editor*>(g_object_get_data(G_OBJECT(window), "editor"));
                    self->request_project(folder);
                }
                g_clear_object(&folder);
                g_clear_object(&window);
            }, window_ref);
        g_object_unref(chooser);
    }

    void request_project(GFile* folder) {
        char* local = g_file_get_path(folder);
        if (!local) {
            set_label(status, "Choose a local project folder");
            return;
        }
        fs::path path(local);
        g_free(local);
        confirm([this, path] { open_project(path); });
    }

    void open_project(const fs::path& path) {
        try {
            auto* items = directory_items(path);
            project = path.lexically_normal();
            current_file.clear();
            gtk_text_buffer_set_text(code, "", 0);
            gtk_text_buffer_set_modified(code, false);
            gtk_text_view_set_editable(GTK_TEXT_VIEW(editor), false);
            gtk_widget_set_sensitive(save_button, false);
            gtk_widget_set_sensitive(refresh_button, true);
            auto name = project.filename();
            if (name.empty())
                name = project.parent_path().filename();
            set_label(project_title, display_path(name.empty() ? project : name));
            gtk_widget_set_tooltip_text(project_title, display_path(project).c_str());
            set_label(file_title, "Select a file to edit");
            gtk_widget_set_tooltip_text(file_title, nullptr);
            set_tree(items);
            set_label(status, display_path(project));
        } catch (const std::exception& error) {
            set_label(status, std::string("Cannot open folder: ") + error.what());
        }
    }

    static GListStore* directory_items(const fs::path& path) {
        struct Entry { fs::path path; bool folder; };
        std::vector<Entry> entries;
        for (const auto& entry : fs::directory_iterator(path)) {
            auto type = entry.symlink_status().type();
            if (type == fs::file_type::directory) {
                const auto name = entry.path().filename();
                if (name == ".git" || name == ".pio" || name == "build" ||
                    name == "managed_components" || name == "__pycache__")
                    continue;
                entries.push_back({entry.path(), true});
            } else if (type == fs::file_type::regular) {
                entries.push_back({entry.path(), false});
            }
        }
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            if (a.folder != b.folder)
                return a.folder;
            auto left = display_path(a.path.filename());
            auto right = display_path(b.path.filename());
            return g_utf8_collate(left.c_str(), right.c_str()) < 0;
        });
        auto* items = g_list_store_new(G_TYPE_FILE);
        for (const auto& entry : entries) {
            auto* file = g_file_new_for_path(entry.path.c_str());
            g_object_set_data(G_OBJECT(file), "directory", GINT_TO_POINTER(entry.folder));
            g_list_store_append(items, file);
            g_object_unref(file);
        }
        return items;
    }

    void set_tree(GListStore* items) {
        auto* tree = gtk_tree_list_model_new(G_LIST_MODEL(items), false, false,
            +[](gpointer item, gpointer data) -> GListModel* {
                if (!g_object_get_data(G_OBJECT(item), "directory"))
                    return nullptr;
                auto* self = static_cast<Editor*>(data);
                try {
                    return G_LIST_MODEL(directory_items(g_file_peek_path(G_FILE(item))));
                } catch (const std::exception& error) {
                    set_label(self->status, std::string("Cannot read folder: ") + error.what());
                    return nullptr;
                }
            }, this, nullptr);
        auto* selection = gtk_single_selection_new(G_LIST_MODEL(tree));
        gtk_single_selection_set_autoselect(selection, false);
        gtk_single_selection_set_selected(selection, GTK_INVALID_LIST_POSITION);
        gtk_list_view_set_model(explorer, GTK_SELECTION_MODEL(selection));
        g_object_unref(selection);
    }

    void refresh_tree() {
        try {
            set_tree(directory_items(project));
        } catch (const std::exception& error) {
            set_label(status, std::string("Cannot refresh project: ") + error.what());
        }
    }

    static void setup_row(GtkSignalListItemFactory*, GtkListItem* item) {
        auto* expander = GTK_TREE_EXPANDER(gtk_tree_expander_new());
        auto* content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
        gtk_box_append(GTK_BOX(content), gtk_image_new());
        auto* name = label("");
        gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
        gtk_box_append(GTK_BOX(content), name);
        gtk_tree_expander_set_child(expander, content);
        gtk_list_item_set_child(item, GTK_WIDGET(expander));
    }

    static void bind_row(GtkSignalListItemFactory*, GtkListItem* item) {
        auto* expander = GTK_TREE_EXPANDER(gtk_list_item_get_child(item));
        auto* row = GTK_TREE_LIST_ROW(gtk_list_item_get_item(item));
        gtk_tree_expander_set_list_row(expander, row);
        auto* file = G_FILE(gtk_tree_list_row_get_item(row));
        auto* content = gtk_tree_expander_get_child(expander);
        gtk_image_set_from_icon_name(GTK_IMAGE(gtk_widget_get_first_child(content)),
            g_object_get_data(G_OBJECT(file), "directory") ? "folder-symbolic" : "text-x-generic-symbolic");
        set_label(gtk_widget_get_last_child(content), display_path(fs::path(g_file_peek_path(file)).filename()));
        g_object_unref(file);
    }

    void activate_file(guint index) {
        auto* selection = gtk_list_view_get_model(explorer);
        auto* row = GTK_TREE_LIST_ROW(g_list_model_get_item(G_LIST_MODEL(selection), index));
        if (!row)
            return;
        auto* file = G_FILE(gtk_tree_list_row_get_item(row));
        fs::path path(g_file_peek_path(file));
        if (g_object_get_data(G_OBJECT(file), "directory"))
            gtk_tree_list_row_set_expanded(row, !gtk_tree_list_row_get_expanded(row));
        else if (path != current_file)
            confirm([this, path] { open_file(path); });
        g_object_unref(file);
        g_object_unref(row);
    }

    void open_file(const fs::path& path) {
        std::ifstream source(path, std::ios::binary);
        std::string text(max_file_size + 1, '\0');
        source.read(text.data(), text.size());
        text.resize(source.gcount());
        if (source.bad() || !source.is_open() || (!source && !source.eof())) {
            set_label(status, "Cannot read " + display_path(path.filename()));
            return;
        }
        if (text.size() > max_file_size || !g_utf8_validate(text.data(), text.size(), nullptr)) {
            set_label(status, "Only UTF-8 text files up to 2 MiB are supported");
            return;
        }
        current_file = path;
        bom = text.compare(0, 3, "\xef\xbb\xbf") == 0;
        if (bom)
            text.erase(0, 3);
        crlf = false;
        for (size_t newline = text.find('\n'); newline != std::string::npos;
             newline = text.find('\n', newline + 1)) {
            crlf = newline > 0 && text[newline - 1] == '\r';
            if (!crlf)
                break;
        }
        if (crlf) {
            std::string normalized;
            normalized.reserve(text.size());
            for (size_t i = 0; i < text.size(); ++i) {
                if (text[i] != '\r' || i + 1 == text.size() || text[i + 1] != '\n')
                    normalized += text[i];
            }
            text = std::move(normalized);
        }
        gtk_text_buffer_set_enable_undo(code, false);
        gtk_text_buffer_set_text(code, text.data(), text.size());
        gtk_text_buffer_set_enable_undo(code, true);
        gtk_text_buffer_set_modified(code, false);
        GtkTextIter top;
        gtk_text_buffer_get_start_iter(code, &top);
        gtk_text_buffer_place_cursor(code, &top);
        update_title();
        gtk_text_view_set_editable(GTK_TEXT_VIEW(editor), true);
        gtk_widget_grab_focus(editor);
        set_label(status, display_path(path));
    }

    void update_title() {
        if (current_file.empty())
            return;
        auto relative = display_path(current_file.lexically_relative(project));
        bool dirty = gtk_text_buffer_get_modified(code);
        set_label(file_title, dirty ? relative + "  •" : relative);
        gtk_widget_set_tooltip_text(file_title, relative.c_str());
        gtk_widget_set_sensitive(save_button, dirty);
    }

    void save_action() { save(); }

    bool save() {
        if (current_file.empty() || !gtk_text_buffer_get_modified(code))
            return true;
        std::string bytes = bom ? "\xef\xbb\xbf" : "";
        for (char ch : buffer_text(code)) {
            if (crlf && ch == '\n')
                bytes += '\r';
            bytes += ch;
        }
        try {
            save_file(current_file, bytes);
        } catch (const std::exception& error) {
            set_label(status, std::string("Cannot save: ") + error.what());
            return false;
        }
        gtk_text_buffer_set_modified(code, false);
        set_label(status, "Saved " + display_path(current_file.filename()));
        return true;
    }

    void confirm(std::function<void()> proceed) {
        if (!gtk_text_buffer_get_modified(code)) {
            proceed();
            return;
        }
        if (confirming)
            return;
        confirming = true;
        auto* dialog = gtk_alert_dialog_new("Save changes to %s?",
            display_path(current_file.filename()).c_str());
        const char* buttons[] = {"Cancel", "Discard", "Save", nullptr};
        gtk_alert_dialog_set_buttons(dialog, buttons);
        gtk_alert_dialog_set_cancel_button(dialog, 0);
        gtk_alert_dialog_set_default_button(dialog, 2);

        struct Confirmation {
            GWeakRef window_ref;
            std::function<void()> proceed;
            Confirmation(GtkWidget* window, std::function<void()> action)
                : proceed(std::move(action)) {
                g_weak_ref_init(&window_ref, G_OBJECT(window));
            }
            ~Confirmation() { g_weak_ref_clear(&window_ref); }
        };

        gtk_alert_dialog_choose(dialog, GTK_WINDOW(window), nullptr,
            +[](GObject* source, GAsyncResult* result, gpointer data) {
                std::unique_ptr<Confirmation> pending(static_cast<Confirmation*>(data));
                int response = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source), result, nullptr);
                auto* window = GTK_WINDOW(g_weak_ref_get(&pending->window_ref));
                if (window && gtk_window_get_application(window)) {
                    auto* self = static_cast<Editor*>(g_object_get_data(G_OBJECT(window), "editor"));
                    self->confirming = false;
                    if (response == 1 || (response == 2 && self->save()))
                        pending->proceed();
                }
                g_clear_object(&window);
            }, new Confirmation(window, std::move(proceed)));
        g_object_unref(dialog);
    }

    void queue_highlight() {
        if (highlight_timer)
            g_source_remove(highlight_timer);
        highlight_timer = g_timeout_add(180, +[](gpointer data) -> gboolean {
            auto* self = static_cast<Editor*>(data);
            self->highlight_timer = 0;
            self->highlight();
            return G_SOURCE_REMOVE;
        }, this);
    }

    void highlight() {
        GtkTextIter start, end;
        gtk_text_buffer_get_bounds(code, &start, &end);
        gtk_text_buffer_remove_all_tags(code, &start, &end);
        auto extension = current_file.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), g_ascii_tolower);
        const std::array<const char*, 8> extensions{".c", ".cpp", ".cc", ".h", ".hpp", ".ino", ".cxx", ".hh"};
        if (gtk_text_iter_get_offset(&end) >= 180000 ||
            std::find(extensions.begin(), extensions.end(), extension) == extensions.end())
            return;

        static GRegex* pattern = g_regex_new(
            R"REGEX((//[^\n]*|/\*[\s\S]*?\*/)|("(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*')|(^[ \t]*#[^\n]*)|\b(auto|bool|break|case|char|class|const|constexpr|continue|default|do|double|else|enum|false|float|for|if|int|long|namespace|nullptr|private|public|return|sizeof|static|struct|switch|true|typedef|uint8_t|uint16_t|uint32_t|using|void|volatile|while)\b)REGEX",
            static_cast<GRegexCompileFlags>(G_REGEX_MULTILINE | G_REGEX_OPTIMIZE), G_REGEX_MATCH_DEFAULT, nullptr);
        const std::array<const char*, 4> tags{"comment", "string", "directive", "keyword"};
        auto text = buffer_text(code);
        GMatchInfo* match;
        g_regex_match(pattern, text.c_str(), G_REGEX_MATCH_DEFAULT, &match);
        const char* previous = text.data();
        int offset = 0;
        while (g_match_info_matches(match)) {
            for (size_t group = 0; group < tags.size(); ++group) {
                int first, last;
                if (!g_match_info_fetch_pos(match, group + 1, &first, &last) || first < 0)
                    continue;
                offset += g_utf8_pointer_to_offset(previous, text.data() + first);
                gtk_text_buffer_get_iter_at_offset(code, &start, offset);
                offset += g_utf8_pointer_to_offset(text.data() + first, text.data() + last);
                gtk_text_buffer_get_iter_at_offset(code, &end, offset);
                gtk_text_buffer_apply_tag_by_name(code, tags[group], &start, &end);
                previous = text.data() + last;
                break;
            }
            g_match_info_next(match, nullptr);
        }
        g_match_info_free(match);
    }

    void refresh_ports() {
        auto detected = usb_ports();
        if (detected != ports || !gtk_drop_down_get_model(port_picker)) {
            auto old_index = gtk_drop_down_get_selected(port_picker);
            auto selected = old_index < ports.size() ? ports[old_index].path : fs::path{};
            ports = std::move(detected);
            auto* strings = gtk_string_list_new(nullptr);
            guint selection = 0;
            for (guint index = 0; index < ports.size(); ++index) {
                const auto& port = ports[index];
                auto name = port.path.filename().string();
                if (!port.description.empty())
                    name += "  ·  " + port.description;
                gtk_string_list_append(strings, name.c_str());
                if (port.path == selected)
                    selection = index;
            }
            if (ports.empty())
                gtk_string_list_append(strings, "No USB serial devices");
            gtk_drop_down_set_model(port_picker, G_LIST_MODEL(strings));
            gtk_drop_down_set_selected(port_picker, selection);
            g_object_unref(strings);
        }
        if (serial_fd >= 0 && std::none_of(ports.begin(), ports.end(), [this](const Port& port) {
            return port.path == active_port;
        }))
            disconnect_serial("Device unplugged");
        update_serial_controls();
    }

    void update_serial_controls() {
        bool connected = serial_fd >= 0;
        gtk_widget_set_sensitive(GTK_WIDGET(port_picker), !ports.empty() && !connected);
        gtk_widget_set_sensitive(GTK_WIDGET(baud_picker), !connected);
        gtk_widget_set_sensitive(run_button, !connected && !ports.empty());
        gtk_widget_set_sensitive(stop_button, connected);
        if (connected)
            set_label(usb_status, "Monitoring " + active_port.string());
        else if (ports.empty())
            set_label(usb_status, "No device detected");
        else
            set_label(usb_status, std::to_string(ports.size()) + " USB serial device" + (ports.size() == 1 ? "" : "s"));
    }

    void start_serial() {
        if (serial_fd >= 0)
            return;
        auto index = gtk_drop_down_get_selected(port_picker);
        auto baud = gtk_drop_down_get_selected(baud_picker);
        if (index >= ports.size() || baud >= std::size(baud_speeds))
            return;
        const auto& path = ports[index].path;
        try {
            serial_fd = open_serial(path, baud_speeds[baud]);
            active_port = path;
            append_log("\n[Connected to " + path.string() + " at " + baud_labels[baud] + " baud]\n");
            set_label(status, "Connected to " + path.string());
        } catch (const std::system_error& error) {
            auto message = "Cannot open " + path.string() + ": " + error.what();
            append_log("\n[" + message + "]\n");
            set_label(status, message);
        }
        update_serial_controls();
    }

    void stop_serial() {
        if (serial_fd >= 0)
            disconnect_serial("Monitor stopped");
    }

    void disconnect_serial(const std::string& reason) {
        close(serial_fd);
        serial_fd = -1;
        active_port.clear();
        if (!serial_pending.empty()) {
            append_log("�");
            serial_pending.clear();
        }
        append_log("\n[" + reason + "]\n");
        set_label(status, reason);
        update_serial_controls();
    }

    void read_serial() {
        if (serial_fd < 0)
            return;
        pollfd port{serial_fd, POLLIN, 0};
        if (poll(&port, 1, 0) <= 0)
            return;
        std::array<char, 8192> input{};
        auto count = read(serial_fd, input.data(), input.size());
        if (count > 0) {
            decode_serial(input.data(), count);
        } else if (port.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            disconnect_serial("Device disconnected");
        } else if (count < 0 && errno != EAGAIN && errno != EINTR) {
            disconnect_serial(std::string("Serial connection ended: ") + std::strerror(errno));
        }
    }

    void decode_serial(const char* bytes, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            if (bytes[i] != '\r' && bytes[i] != '\0')
                serial_pending += bytes[i];
        }
        std::string text;
        size_t offset = 0;
        while (offset < serial_pending.size()) {
            const char* cursor = serial_pending.data() + offset;
            auto ch = g_utf8_get_char_validated(cursor, serial_pending.size() - offset);
            if (ch == static_cast<gunichar>(-2))
                break;
            if (ch == static_cast<gunichar>(-1)) {
                text += "�";
                ++offset;
            } else {
                auto length = g_utf8_next_char(cursor) - cursor;
                text.append(cursor, length);
                offset += length;
            }
        }
        serial_pending.erase(0, offset);
        if (!text.empty())
            append_log(text);
    }

    void append_log(const std::string& text) {
        GtkTextIter start, end;
        gtk_text_buffer_get_end_iter(log, &end);
        gtk_text_buffer_insert(log, &end, text.data(), text.size());
        int excess = gtk_text_buffer_get_char_count(log) - max_log_chars;
        if (excess > 0) {
            gtk_text_buffer_get_start_iter(log, &start);
            gtk_text_buffer_get_iter_at_offset(log, &end, excess);
            gtk_text_buffer_delete(log, &start, &end);
        }
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(follow)))
            gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(log_view), log_end);
    }

    void clear_log() { gtk_text_buffer_set_text(log, "", 0); }
};

Editor* activate(GtkApplication* app) {
    for (auto* item = gtk_application_get_windows(app); item; item = item->next) {
        auto* window = GTK_WINDOW(item->data);
        auto* editor = static_cast<Editor*>(g_object_get_data(G_OBJECT(window), "editor"));
        if (editor) {
            gtk_window_present(window);
            return editor;
        }
    }
    auto* editor = new Editor(app);
    g_object_set_data_full(G_OBJECT(editor->window), "editor", editor, +[](gpointer data) {
        delete static_cast<Editor*>(data);
    });
    gtk_window_present(GTK_WINDOW(editor->window));
    return editor;
}

int main(int argc, char** argv) {
    auto* app = gtk_application_new("io.github.esp32ide.Editor", G_APPLICATION_HANDLES_OPEN);
    g_signal_connect(app, "startup", G_CALLBACK(+[](GtkApplication*) {
        auto* provider = gtk_css_provider_new();
        gtk_css_provider_load_from_string(provider, css);
        gtk_style_context_add_provider_for_display(gdk_display_get_default(),
            GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(provider);
    }), nullptr);
    g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication* app) {
        activate(app);
    }), nullptr);
    g_signal_connect(app, "open", G_CALLBACK(+[](GtkApplication* app, GFile** files, int count, const char*) {
        if (count > 0)
            activate(app)->request_project(files[0]);
    }), nullptr);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
