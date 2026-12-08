#include "popup.hpp"

#include <glib-unix.h>
#include <gtk-layer-shell.h>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <unistd.h>

// cyberpunk, same palette as the bar (config/theme/palette.sh; hard-coded here, keep in sync)
static const char CSS[] = R"(
window { background: transparent; }
.card { background-color: #08061a; color: #d8dcff; border-radius: 2px;
        border: 1px solid rgba(0, 240, 255, 0.6); border-left: 3px solid #00f0ff;
        box-shadow: 0 0 6px rgba(0, 240, 255, 0.5);
        margin: 6px; padding: 8px 14px; opacity: 0; transition: opacity 250ms ease; }
.card.visible { opacity: 1; }
* { outline: none; font-family: "JetBrainsMono Nerd Font"; font-weight: 600; }
.dim { color: #6b6f9a; }
button { background: none; border: none; box-shadow: none; padding: 0; color: #00f0ff; }
button:hover { color: #b967ff; }
trough { min-height: 4px; border-radius: 0; background-image: none; background-color: #1a1430;
         border: 1px solid #3a3456; }
highlight { border-radius: 0; border: none;
            background-image: linear-gradient(to right, #b967ff, #00f0ff); }
slider { min-width: 10px; min-height: 14px; border-radius: 0; background: #00f0ff;
         border: none; box-shadow: 0 0 6px #00f0ff; }
)";

std::string icon(const std::string &name, double size) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "<span font='Material Symbols Rounded %g @FILL=1,wght=500'>%s</span>", size,
                  name.c_str());
    return buf;
}

Popup::Popup(std::optional<int> margin_right, Gtk::Orientation orientation) : card(orientation, 10) {
    if (auto rgba = win.get_screen()->get_rgba_visual())
        gtk_widget_set_visual(GTK_WIDGET(win.gobj()), rgba->gobj());
    GtkWindow *w = win.gobj();
    gtk_layer_init_for_window(w);
    gtk_layer_set_namespace(w, g_get_prgname());
    gtk_layer_set_layer(w, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_TOP, 6);
    if (margin_right) {
        gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_RIGHT, *margin_right);
    }

    card.get_style_context()->add_class("card");
    win.add(card);

    // hovering keeps it open; leaving closes it shortly after
    win.signal_enter_notify_event().connect([this](GdkEventCrossing *) {
        set_hover(true);
        return false;
    });
    win.signal_leave_notify_event().connect([this](GdkEventCrossing *e) {
        if (e->detail != GDK_NOTIFY_INFERIOR)
            set_hover(false);
        return false;
    });
}

bool Popup::visible() const { return card.get_style_context()->has_class("visible"); }

void Popup::set_hover(bool hovered) {
    hovered_ = hovered;
    schedule_hide(hovered ? 0 : 400);
}

void Popup::schedule_hide(unsigned ms) {
    hide_timer_.disconnect();
    if (ms)
        hide_timer_ = Glib::signal_timeout().connect([this] {
            hide();
            return false;
        }, ms);
}

void Popup::show(unsigned hide_after_ms) {
    win.show_all();
    // a frame after mapping, so the fade-in runs
    Glib::signal_idle().connect_once([this] { card.get_style_context()->add_class("visible"); });
    if (!hovered_)
        schedule_hide(hide_after_ms);
}

void Popup::hide() {
    hide_timer_.disconnect();
    card.get_style_context()->remove_class("visible");
    Glib::signal_timeout().connect_once([this] { // after the fade-out
        if (!visible())
            win.hide();
    }, 250);
}

void Popup::toggle() {
    if (visible())
        hide();
    else
        show(2500); // closes again if the mouse never reaches it
}

// ---- single instance: the daemon's pid lives in $XDG_RUNTIME_DIR/<name>.pid ----

static std::string read_file(const std::string &path) {
    char *text = nullptr;
    if (!g_file_get_contents(path.c_str(), &text, nullptr, nullptr))
        return {};
    std::string s = text;
    g_free(text);
    return s;
}

static pid_t running_daemon(const std::string &pid_path, const char *name) {
    pid_t pid = std::atoi(read_file(pid_path).c_str());
    if (pid <= 0 || pid == getpid())
        return 0;
    // a stale file may name a pid that now belongs to something else
    std::string comm = read_file("/proc/" + std::to_string(pid) + "/comm");
    if (!comm.empty() && comm.back() == '\n')
        comm.pop_back();
    return comm == name ? pid : 0;
}

static Popup *the_popup;

int run_popup(int argc, char **argv, const char *name, const std::function<std::unique_ptr<Popup>()> &make) {
    std::string pid_path = std::string(g_get_user_runtime_dir()) + "/" + name + ".pid";

    if (argc == 2 && std::strcmp(argv[1], "toggle") == 0) {
        if (pid_t pid = running_daemon(pid_path, name))
            kill(pid, SIGUSR1);
        return 0;
    }
    if (argc != 1) {
        std::fprintf(stderr, "usage: %s [toggle]\n", name);
        return 2;
    }
    if (running_daemon(pid_path, name)) {
        std::fprintf(stderr, "%s is already running\n", name);
        return 1;
    }

    g_set_prgname(name);
    Gtk::Main kit(argc, argv);
    g_unix_signal_add(SIGUSR1, [](gpointer) -> gboolean {
        the_popup->toggle();
        return G_SOURCE_CONTINUE;
    }, nullptr);
    auto quit = [](gpointer) -> gboolean {
        Gtk::Main::quit();
        return G_SOURCE_REMOVE;
    };
    g_unix_signal_add(SIGTERM, quit, nullptr);
    g_unix_signal_add(SIGINT, quit, nullptr);

    std::string pid_text = std::to_string(getpid()) + "\n";
    g_file_set_contents(pid_path.c_str(), pid_text.c_str(), -1, nullptr);

    auto css = Gtk::CssProvider::create();
    css->load_from_data(CSS);
    Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), css, 600);

    auto popup = make();
    the_popup = popup.get();
    Gtk::Main::run();

    if (std::atoi(read_file(pid_path).c_str()) == getpid())
        unlink(pid_path.c_str());
    return 0;
}
