// Wallpaper for niri, with the desktop stats (stats.hpp) baked into it. Replaces waypaper + swaybg.
//   wallpaper              the daemon (niri starts it at login): draws the wallpaper on every monitor,
//                          the stats into the bottom-left of the first one
//   wallpaper pick         choose a wallpaper from ~/Pictures/wallpapers (Mod+P)
//   wallpaper set FILE     switch to FILE
//   wallpaper get          print the current wallpaper's path (used by hypr/lock.sh)
//   wallpaper style [S]    show or set the stats layout: gauges or graphs
// The choice is kept in $XDG_STATE_HOME/wallpaper/current; `set` and the picker write it and signal
// the daemon (SIGUSR1), which reloads the image into its existing surfaces. The daemon owns both the
// wallpaper and the stats surface (made after it, so on top), so switching never covers the stats.

#include "stats.hpp"

#include <glib-unix.h>
#include <gtk-layer-shell.h>

#include <atomic>
#include <csignal>
#include <filesystem>
#include <memory>
#include <thread>

namespace fs = std::filesystem;

static constexpr const char *NAME = "wallpaper";
static constexpr int STATS_MARGIN = 24; // from the left and bottom edges of the first monitor
static constexpr int ASSIST_TOP = 44;   // the assistant's status: below the bar, top right
static constexpr int THUMB_W = 320, THUMB_H = 180;

// ---- the current wallpaper ----

static std::string home() { return g_get_home_dir(); }
static std::string folder() { return home() + "/Pictures/wallpapers"; }
static std::string state_dir() { return std::string(g_get_user_state_dir()) + "/wallpaper"; }
static std::string state_path() { return state_dir() + "/current"; }
static std::string style_path() { return state_dir() + "/style"; }
static std::string pid_path() { return std::string(g_get_user_runtime_dir()) + "/wallpaper.pid"; }

static std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    return s;
}

static std::string slurp(const std::string &path) {
    std::ifstream f(path);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

static bool is_image(const fs::path &p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".webp";
}

static std::vector<std::string> images() {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto &e : fs::directory_iterator(folder(), ec))
        if (e.is_regular_file() && is_image(e.path()))
            out.push_back(e.path().string());
    std::sort(out.begin(), out.end());
    return out;
}

static std::string current() {
    std::string p = trim(slurp(state_path()));
    if (!p.empty())
        return p;
    // first run after waypaper: carry over its last pick
    std::ifstream ini(home() + "/.config/waypaper/config.ini");
    for (std::string line; std::getline(ini, line);)
        if (line.rfind("wallpaper = ", 0) == 0) {
            p = trim(line.substr(12));
            if (p.rfind("~/", 0) == 0)
                p = home() + p.substr(1);
            return p;
        }
    auto all = images();
    return all.empty() ? "" : all.front();
}

static pid_t daemon_pid() {
    pid_t pid = std::atoi(slurp(pid_path()).c_str());
    if (pid <= 0 || pid == getpid())
        return 0;
    // a stale file may name a pid that now belongs to something else
    return trim(slurp("/proc/" + std::to_string(pid) + "/comm")) == NAME ? pid : 0;
}

static Stats::Style current_style() {
    return trim(slurp(style_path())) == "graphs" ? Stats::Style::Graphs : Stats::Style::Gauges;
}

static void set_wallpaper(const std::string &path) {
    g_mkdir_with_parents(state_dir().c_str(), 0755);
    std::ofstream(state_path()) << path << "\n";
    if (pid_t pid = daemon_pid())
        kill(pid, SIGUSR1);
}

// `path` scaled to cover w×h pixels, centered and cropped, on black; null if it can't be read
static Cairo::RefPtr<Cairo::ImageSurface> load_cover(const std::string &path, int w, int h) {
    int iw = 0, ih = 0;
    if (!gdk_pixbuf_get_file_info(path.c_str(), &iw, &ih) || iw <= 0 || ih <= 0)
        return {};
    double s = std::max(double(w) / iw, double(h) / ih);
    int sw = std::max(w, int(std::ceil(iw * s))), sh = std::max(h, int(std::ceil(ih * s)));
    GError *err = nullptr;
    GdkPixbuf *scaled = gdk_pixbuf_new_from_file_at_scale(path.c_str(), sw, sh, FALSE, &err);
    if (!scaled) {
        g_clear_error(&err);
        return {};
    }
    auto out = Cairo::ImageSurface::create(Cairo::FORMAT_RGB24, w, h);
    auto cr = Cairo::Context::create(out);
    cr->set_source_rgb(0, 0, 0);
    cr->paint();
    gdk_cairo_set_source_pixbuf(cr->cobj(), scaled, -(sw - w) / 2.0, -(sh - h) / 2.0);
    cr->paint();
    g_object_unref(scaled); // only the screen-sized copy is kept
    return out;
}

// ---- the daemon ----

class Daemon {
public:
    Daemon() {
        path = current();
        stats.style = current_style();
        read_assistant();
        // the desktop assistant (config/assistant) writes its status here; show it as it changes
        std::string dir = std::string(g_get_user_state_dir()) + "/assistant";
        g_mkdir_with_parents(dir.c_str(), 0755);
        try {
            assistant_monitor = Gio::File::create_for_path(dir)->monitor_directory();
            assistant_monitor->signal_changed().connect(
                [this](const Glib::RefPtr<Gio::File> &, const Glib::RefPtr<Gio::File> &, Gio::FileMonitorEvent) {
                    read_assistant();
                    assist_area.queue_draw();
                });
        } catch (const Glib::Error &) {
        }
        build();
        auto display = Gdk::Display::get_default();
        display->signal_monitor_added().connect([this](const Glib::RefPtr<Gdk::Monitor> &) { rebuild_soon(); });
        display->signal_monitor_removed().connect([this](const Glib::RefPtr<Gdk::Monitor> &) { rebuild_soon(); });
        Glib::signal_timeout().connect([this] { stats.sample(); return true; }, INTERVAL_MS);
        // redraws follow the frame clock, i.e. niri's frame callbacks, at most every FRAME_MS: niri
        // stops sending those while windows cover the desktop, so then this costs nothing
        stats_area.add_tick_callback([this](const Glib::RefPtr<Gdk::FrameClock> &clock) {
            gint64 t = clock->get_frame_time();
            if (t - last_frame >= gint64(FRAME_MS) * 1000) {
                last_frame = t;
                stats.animate();
                stats_area.queue_draw();
                if (stats.assistant_busy()) // the pulsing dot; otherwise it redraws only on changes
                    assist_area.queue_draw();
            }
            return true;
        });
    }

    // a new wallpaper: load it into the existing surfaces, so their stacking never changes
    void reload() {
        stats.style = current_style();
        path = current();
        for (auto &o : outputs) {
            load(*o);
            o->area.queue_draw();
        }
    }

private:
    struct Output {
        Gtk::Window win;
        Gtk::DrawingArea area;
        Glib::RefPtr<Gdk::Monitor> monitor;
        Cairo::RefPtr<Cairo::ImageSurface> image;
    };
    // the wallpaper never redraws unless it changes; the stats sit in a small surface of their own over
    // it, created after the wallpaper's, so they stay on top (same layer, later surface wins)
    std::vector<std::unique_ptr<Output>> outputs;
    std::unique_ptr<Gtk::Window> stats_win, assist_win;
    Gtk::DrawingArea stats_area, assist_area;
    sigc::connection assist_conn;
    Stats stats;
    std::string path;
    sigc::connection rebuild_timer;
    gint64 last_frame = 0;
    Glib::RefPtr<Gio::FileMonitor> assistant_monitor;

    void read_assistant() {
        std::istringstream in(slurp(std::string(g_get_user_state_dir()) + "/assistant/status"));
        std::string state, text;
        std::string open;
        std::getline(in, state);
        std::getline(in, text);
        std::getline(in, open);
        stats.assistant_state = state.empty() ? "offline" : state;
        stats.assistant_text = text;
        stats.assistant_hidden = open == "open"; // the panel is up over this spot
    }

    void rebuild_soon() { // monitors come and go in bursts; settle first
        rebuild_timer.disconnect();
        rebuild_timer = Glib::signal_timeout().connect([this] {
            build();
            return false;
        }, 300);
    }

    static void layer(Gtk::Window &win, const Glib::RefPtr<Gdk::Monitor> &monitor) {
        GtkWindow *w = win.gobj();
        gtk_layer_init_for_window(w);
        gtk_layer_set_monitor(w, monitor->gobj());
        gtk_layer_set_namespace(w, NAME);
        // background layer, ignoring exclusive zones: niri's place-within-backdrop rule then keeps it
        // in the backdrop in the overview (Mod+O), like any wallpaper
        gtk_layer_set_layer(w, GTK_LAYER_SHELL_LAYER_BACKGROUND);
        gtk_layer_set_exclusive_zone(w, -1);
        gtk_layer_set_keyboard_mode(w, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        win.signal_realize().connect_notify([&win] { // clicks go through
            auto empty = Cairo::Region::create();
            gtk_widget_input_shape_combine_region(GTK_WIDGET(win.gobj()), empty->cobj());
        }, true);
    }

    void build() {
        if (stats_win)
            stats_win->remove();
        stats_win.reset();
        if (assist_win)
            assist_win->remove();
        assist_win.reset();
        outputs.clear();
        auto display = Gdk::Display::get_default();
        for (int i = 0; i < display->get_n_monitors(); i++) {
            auto o = std::make_unique<Output>();
            o->monitor = display->get_monitor(i);
            layer(o->win, o->monitor);
            for (auto edge : {GTK_LAYER_SHELL_EDGE_LEFT, GTK_LAYER_SHELL_EDGE_RIGHT, GTK_LAYER_SHELL_EDGE_TOP,
                              GTK_LAYER_SHELL_EDGE_BOTTOM})
                gtk_layer_set_anchor(o->win.gobj(), edge, TRUE);
            o->win.add(o->area);
            Output *op = o.get();
            o->area.signal_draw().connect([op](const Cairo::RefPtr<Cairo::Context> &cr) {
                if (op->image)
                    cr->set_source(op->image, 0, 0);
                else
                    cr->set_source_rgb(0, 0, 0);
                cr->paint();
                return true;
            });
            load(*o);
            o->win.show_all();
            outputs.push_back(std::move(o));
        }
        if (outputs.empty())
            return;

        // stats: bottom-left of the first monitor, transparent apart from what Stats draws
        stats_win = std::make_unique<Gtk::Window>();
        if (auto rgba = stats_win->get_screen()->get_rgba_visual())
            gtk_widget_set_visual(GTK_WIDGET(stats_win->gobj()), rgba->gobj());
        stats_win->set_app_paintable(true);
        layer(*stats_win, outputs.front()->monitor);
        GtkWindow *w = stats_win->gobj();
        gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
        gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
        gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_LEFT, STATS_MARGIN);
        gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_BOTTOM, STATS_MARGIN);
        stats_area.set_size_request(W, H);
        if (!stats_conn)
            stats_conn = stats_area.signal_draw().connect([this](const Cairo::RefPtr<Cairo::Context> &cr) {
                cr->set_operator(Cairo::OPERATOR_SOURCE);
                cr->set_source_rgba(0, 0, 0, 0);
                cr->paint();
                cr->set_operator(Cairo::OPERATOR_OVER);
                stats.draw(cr);
                return true;
            });
        stats_win->add(stats_area);
        stats_win->show_all();

        // the assistant's status: top right of the first monitor, under the bar
        assist_win = std::make_unique<Gtk::Window>();
        if (auto rgba = assist_win->get_screen()->get_rgba_visual())
            gtk_widget_set_visual(GTK_WIDGET(assist_win->gobj()), rgba->gobj());
        assist_win->set_app_paintable(true);
        layer(*assist_win, outputs.front()->monitor);
        GtkWindow *aw = assist_win->gobj();
        gtk_layer_set_anchor(aw, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_anchor(aw, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_margin(aw, GTK_LAYER_SHELL_EDGE_TOP, ASSIST_TOP);
        gtk_layer_set_margin(aw, GTK_LAYER_SHELL_EDGE_RIGHT, STATS_MARGIN);
        assist_area.set_size_request(ASSIST_W, ASSIST_H);
        if (!assist_conn)
            assist_conn = assist_area.signal_draw().connect([this](const Cairo::RefPtr<Cairo::Context> &cr) {
                cr->set_operator(Cairo::OPERATOR_SOURCE);
                cr->set_source_rgba(0, 0, 0, 0);
                cr->paint();
                cr->set_operator(Cairo::OPERATOR_OVER);
                stats.draw_assistant(cr);
                return true;
            });
        assist_win->add(assist_area);
        assist_win->show_all();
    }
    sigc::connection stats_conn;

    void load(Output &o) {
        Gdk::Rectangle g;
        o.monitor->get_geometry(g);
        int scale = o.monitor->get_scale_factor();
        o.image = load_cover(path, g.get_width() * scale, g.get_height() * scale);
        if (o.image)
            cairo_surface_set_device_scale(o.image->cobj(), scale, scale);
    }
};

static int run_daemon(int argc, char **argv) {
    if (daemon_pid()) {
        std::fprintf(stderr, "wallpaper is already running\n");
        return 1;
    }
    g_set_prgname(NAME);
    Gtk::Main kit(argc, argv);
    std::ofstream(pid_path()) << getpid() << "\n";

    static Daemon *daemon;
    Daemon d;
    daemon = &d;
    g_unix_signal_add(SIGUSR1, [](gpointer) -> gboolean {
        daemon->reload();
        return G_SOURCE_CONTINUE;
    }, nullptr);
    auto quit = [](gpointer) -> gboolean {
        Gtk::Main::quit();
        return G_SOURCE_REMOVE;
    };
    g_unix_signal_add(SIGTERM, quit, nullptr);
    g_unix_signal_add(SIGINT, quit, nullptr);
    Gtk::Main::run();

    if (std::atoi(slurp(pid_path()).c_str()) == getpid())
        unlink(pid_path().c_str());
    return 0;
}

// ---- the picker ----

static const char PICKER_CSS[] = R"(
window { background-color: #08061a; color: #d8dcff; }
* { font-family: "JetBrainsMono Nerd Font"; outline: none; }
.header { padding: 14px 18px 10px 18px; border-bottom: 1px solid rgba(0, 240, 255, 0.25); }
.title { color: #d8dcff; font-weight: bold; font-size: 17px;
         text-shadow: -2px 0 rgba(185, 103, 255, 0.75), 2px 0 rgba(0, 240, 255, 0.75); }
.dim { color: #6b6f9a; font-size: 10px; }
.accent { color: #00f0ff; font-size: 10px; font-weight: bold; }
scrolledwindow, viewport { background: transparent; }
flowbox { padding: 12px; }
flowboxchild { padding: 6px; margin: 4px; border-radius: 2px; background-color: rgba(18, 10, 40, 0.7);
               border: 1px solid #2a2440; }
flowboxchild:hover { border-color: #b967ff; }
flowboxchild:selected, flowboxchild:focus { background-color: rgba(0, 240, 255, 0.08); border-color: #00f0ff;
                                            box-shadow: 0 0 8px rgba(0, 240, 255, 0.55); }
flowboxchild.current { border-left: 3px solid #00f0ff; }
.name { color: #d8dcff; font-size: 10px; padding-top: 5px; }
flowboxchild.current .name { color: #00f0ff; }
.footer { padding: 8px 18px; border-top: 1px solid rgba(0, 240, 255, 0.25); }
scrollbar, scrollbar trough { background: transparent; border: none; }
scrollbar slider { background-color: #3a3456; min-width: 4px; border-radius: 0; border: none; }
scrollbar slider:hover { background-color: #b967ff; }
)";

static std::string thumb_path(const std::string &image) {
    std::error_code ec;
    auto mtime = fs::last_write_time(image, ec).time_since_epoch().count();
    std::string key = image + ":" + std::to_string(mtime) + ":" + std::to_string(THUMB_W);
    char *sum = g_compute_checksum_for_string(G_CHECKSUM_MD5, key.c_str(), -1);
    std::string p = std::string(g_get_user_cache_dir()) + "/wallpaper/" + sum + ".png";
    g_free(sum);
    return p;
}

class Picker : public Gtk::Window {
public:
    Picker() {
        set_title("Wallpapers");
        set_default_size(1080, 700);

        title.set_text("WALLPAPER//SELECT");
        title.get_style_context()->add_class("title");
        title.set_xalign(0);
        where.set_text(folder());
        where.get_style_context()->add_class("dim");
        where.set_xalign(1);
        header.get_style_context()->add_class("header");
        header.pack_start(title, true, true);
        header.pack_start(where, false, false);

        files = images();
        active = current();
        grid.set_selection_mode(Gtk::SELECTION_SINGLE);
        grid.set_activate_on_single_click(true);
        grid.set_homogeneous(true);
        grid.set_min_children_per_line(2);
        grid.set_max_children_per_line(6);
        grid.set_valign(Gtk::ALIGN_START);
        for (auto &f : files) {
            auto *box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL));
            auto *img = Gtk::manage(new Gtk::Image());
            img->set_size_request(THUMB_W, THUMB_H);
            auto *name = Gtk::manage(new Gtk::Label(fs::path(f).filename().string()));
            name->set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
            name->set_max_width_chars(30);
            name->get_style_context()->add_class("name");
            box->pack_start(*img, false, false);
            box->pack_start(*name, false, false);
            auto *child = Gtk::manage(new Gtk::FlowBoxChild());
            child->add(*box);
            grid.add(*child);
            thumbs.push_back(img);
            children.push_back(child);
        }
        grid.signal_child_activated().connect([this](Gtk::FlowBoxChild *c) { pick(c->get_index()); });
        scroll.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        scroll.add(grid);

        hint.set_text(files.empty() ? "no images in " + folder()
                                    : std::to_string(files.size()) + " WALLPAPERS  ·  HJKL / ARROWS MOVE  ·  ↵ / CLICK SET  ·  ESC CLOSE");
        hint.get_style_context()->add_class("dim");
        hint.set_xalign(0);
        now_label.get_style_context()->add_class("accent");
        now_label.set_xalign(1);
        footer.get_style_context()->add_class("footer");
        footer.pack_start(hint, true, true);
        footer.pack_start(now_label, false, false);

        root.pack_start(header, false, false);
        root.pack_start(scroll, true, true);
        root.pack_start(footer, false, false);
        add(root);
        mark_active();

        signal_key_press_event().connect([this](GdkEventKey *e) {
            if (e->keyval == GDK_KEY_Escape || e->keyval == GDK_KEY_q) {
                hide();
                return true;
            }
            // vim keys move like the arrows: h/l along a row, j/k between rows
            GtkMovementStep step = GTK_MOVEMENT_VISUAL_POSITIONS;
            int count = 0;
            switch (e->keyval) {
            case GDK_KEY_h: count = -1; break;
            case GDK_KEY_l: count = 1; break;
            case GDK_KEY_j: step = GTK_MOVEMENT_DISPLAY_LINES; count = 1; break;
            case GDK_KEY_k: step = GTK_MOVEMENT_DISPLAY_LINES; count = -1; break;
            default: return false;
            }
            gboolean handled = FALSE;
            g_signal_emit_by_name(grid.gobj(), "move-cursor", step, count, &handled);
            return true;
        }, false);

        worker = std::thread([this] { load_thumbs(); });
        show_all();
        for (size_t i = 0; i < files.size(); i++)
            if (files[i] == active) {
                grid.select_child(*children[i]);
                children[i]->grab_focus();
            }
    }

    ~Picker() override {
        stop = true;
        if (worker.joinable())
            worker.join();
    }

private:
    Gtk::Box root{Gtk::ORIENTATION_VERTICAL}, header{Gtk::ORIENTATION_HORIZONTAL}, footer{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Label title, where, hint, now_label;
    Gtk::ScrolledWindow scroll;
    Gtk::FlowBox grid;
    std::vector<std::string> files;
    std::vector<Gtk::Image *> thumbs;
    std::vector<Gtk::FlowBoxChild *> children;
    std::string active;
    std::thread worker;
    std::atomic<bool> stop{false};

    void pick(int i) {
        if (i < 0 || size_t(i) >= files.size())
            return;
        active = files[i];
        set_wallpaper(active);
        mark_active();
    }

    void mark_active() {
        for (size_t i = 0; i < files.size(); i++) {
            auto ctx = children[i]->get_style_context();
            if (files[i] == active)
                ctx->add_class("current");
            else
                ctx->remove_class("current");
        }
        now_label.set_text("ACTIVE: " + fs::path(active).filename().string());
    }

    struct Thumb {
        Picker *self;
        size_t index;
        GdkPixbuf *pixbuf;
    };

    // one at a time, off the main thread; cached in ~/.cache/wallpaper
    void load_thumbs() {
        g_mkdir_with_parents((std::string(g_get_user_cache_dir()) + "/wallpaper").c_str(), 0755);
        for (size_t i = 0; i < files.size() && !stop; i++) {
            std::string cached = thumb_path(files[i]);
            GdkPixbuf *pb = gdk_pixbuf_new_from_file(cached.c_str(), nullptr);
            if (!pb)
                if (auto surface = load_cover(files[i], THUMB_W, THUMB_H)) {
                    pb = gdk_pixbuf_get_from_surface(surface->cobj(), 0, 0, THUMB_W, THUMB_H);
                    if (pb)
                        gdk_pixbuf_save(pb, cached.c_str(), "png", nullptr, nullptr);
                }
            if (!pb)
                continue;
            g_idle_add([](gpointer p) -> gboolean {
                auto *t = static_cast<Thumb *>(p);
                if (!t->self->stop)
                    t->self->thumbs[t->index]->set(Glib::wrap(t->pixbuf, true));
                g_object_unref(t->pixbuf);
                delete t;
                return G_SOURCE_REMOVE;
            }, new Thumb{this, i, pb});
        }
    }
};

static int run_picker(int argc, char **argv) {
    g_set_prgname("wallpaper-picker"); // the app-id niri's window rule matches
    Gtk::Main kit(argc, argv);
    auto css = Gtk::CssProvider::create();
    css->load_from_data(PICKER_CSS);
    Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), css, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    Picker picker;
    Gtk::Main::run(picker);
    return 0;
}

int main(int argc, char **argv) {
    std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd.empty())
        return run_daemon(argc, argv);
    if (cmd == "pick")
        return run_picker(1, argv);
    if (cmd == "get") {
        std::puts(current().c_str());
        return 0;
    }
    if (cmd == "style") {
        if (argc == 2) {
            std::puts(current_style() == Stats::Style::Graphs ? "graphs" : "gauges");
            return 0;
        }
        std::string style = argv[2];
        if (style != "graphs" && style != "gauges") {
            std::fprintf(stderr, "wallpaper: style is gauges or graphs\n");
            return 2;
        }
        g_mkdir_with_parents(state_dir().c_str(), 0755);
        std::ofstream(style_path()) << style << "\n";
        if (pid_t pid = daemon_pid())
            kill(pid, SIGUSR1);
        return 0;
    }
    if (cmd == "set" && argc == 3) {
        std::error_code ec;
        fs::path p = fs::canonical(argv[2], ec);
        if (ec || !fs::is_regular_file(p) || !is_image(p)) {
            std::fprintf(stderr, "wallpaper: not an image: %s\n", argv[2]);
            return 1;
        }
        set_wallpaper(p.string());
        return 0;
    }
    std::fprintf(stderr, "usage: wallpaper [pick | set FILE | get | style [gauges|graphs]]\n");
    return 2;
}
