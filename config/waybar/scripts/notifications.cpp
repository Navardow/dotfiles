// Notification center for waybar, on top of mako's history (talks to mako over D-Bus).
//   notifications watch    waybar custom module: streams json; unread notifications slide past
//                          next to the bell, one after another
//   notifications status   one-shot json, for scripts
//   notifications list     show notifications in fuzzel and mark them read
//   notifications clear    hide everything shown so far
//   notifications dnd      toggle do-not-disturb

#include "fuzzel.hpp"

#include <glib-unix.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <unistd.h>
#include <vector>

// the unread ticker: each notification slides right-to-left through a fixed-width box, then the next
static constexpr long TICKER_WIDTH = 32;      // characters visible at once
static constexpr long TICKER_MAX_CHARS = 90;  // longer notifications are cut short (the tooltip has more)
static constexpr unsigned FRAME_MS = 120;     // one character step; lower is faster
#define TICKER_COLOR "#00f0ff" // neon cyan highlight (config/theme/palette.sh); monospace so the width holds
// Material Symbols Rounded ligatures (filled, weight 500), 12pt (16px) like the tray icons
static const char BELL[] = "<span font='Material Symbols Rounded 12 @FILL=1,wght=500'>notifications</span>";
static const char BELL_OFF[] = "<span font='Material Symbols Rounded 12 @FILL=1,wght=500'>notifications_off</span>";
static const char DND[] = "do-not-disturb";

static const char MAKO_BUS[] = "org.freedesktop.Notifications";
static const char MAKO_PATH[] = "/fr/emersion/Mako";
static const char MAKO_IFACE[] = "fr.emersion.Mako";

static GDBusConnection *bus;

struct Notification {
    guint32 id;
    std::string app, summary, body;
};

static GVariant *mako(const char *method, GVariant *args = nullptr, const char *iface = MAKO_IFACE) {
    GError *err = nullptr;
    GVariant *r = g_dbus_connection_call_sync(bus, MAKO_BUS, MAKO_PATH, iface, method, args, nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
    g_clear_error(&err); // mako not running: treat as empty
    return r;
}

// ---- state: mako has no way to clear its history, so we remember the newest read/cleared id
// ourselves. mako restarts ids at 1, so the marker is tied to mako's pid. ----

struct State {
    guint32 pid = 0, seen = 0, cleared = 0;
};

static std::string state_path() { return std::string(g_get_user_runtime_dir()) + "/notification-center.state"; }

static guint32 mako_pid() {
    GError *err = nullptr;
    GVariant *r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                              "GetConnectionUnixProcessID", g_variant_new("(s)", MAKO_BUS),
                                              G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
    g_clear_error(&err);
    guint32 pid = 0;
    if (r) {
        g_variant_get(r, "(u)", &pid);
        g_variant_unref(r);
    }
    return pid;
}

static State load_state() {
    State s;
    guint32 pid = mako_pid();
    char *text = nullptr;
    if (g_file_get_contents(state_path().c_str(), &text, nullptr, nullptr)) {
        if (std::sscanf(text, "%u %u %u", &s.pid, &s.seen, &s.cleared) != 3 || s.pid != pid)
            s = {};
        g_free(text);
    }
    s.pid = pid;
    return s;
}

// tells every running `notifications watch` (one per bar) to redraw now
static void poke_watchers() {
    DIR *proc = opendir("/proc");
    if (!proc)
        return;
    while (dirent *e = readdir(proc)) {
        pid_t pid = std::atoi(e->d_name);
        if (pid <= 0 || pid == getpid())
            continue;
        char path[64], *args = nullptr;
        gsize len = 0;
        std::snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
        if (!g_file_get_contents(path, &args, &len, nullptr))
            continue;
        // argv is NUL-separated: <.../notifications> watch
        std::string argv0 = args;
        bool watcher = argv0.size() + 1 < len && std::strcmp(args + argv0.size() + 1, "watch") == 0 &&
                       g_str_has_suffix(argv0.c_str(), "notifications");
        g_free(args);
        if (watcher)
            kill(pid, SIGUSR1);
    }
    closedir(proc);
}

static void save_state(const State &s) {
    char text[64];
    std::snprintf(text, sizeof text, "%u %u %u\n", s.pid, s.seen, s.cleared);
    g_file_set_contents(state_path().c_str(), text, -1, nullptr);
    poke_watchers();
}

// on screen + expired, newest first, minus anything cleared
static std::vector<Notification> notifications(const State &s) {
    std::vector<Notification> out;
    for (const char *method : {"ListNotifications", "ListHistory"}) {
        GVariant *r = mako(method);
        if (!r)
            continue;
        GVariant *list = g_variant_get_child_value(r, 0);
        GVariantIter iter;
        g_variant_iter_init(&iter, list);
        while (GVariant *n = g_variant_iter_next_value(&iter)) {
            guint32 id = 0;
            g_variant_lookup(n, "id", "u", &id);
            if (id > s.cleared)
                out.push_back({id, dict_string(n, "app-name"), dict_string(n, "summary"), dict_string(n, "body")});
            g_variant_unref(n);
        }
        g_variant_unref(list);
        g_variant_unref(r);
    }
    std::sort(out.begin(), out.end(), [](auto &a, auto &b) { return a.id > b.id; });
    out.erase(std::unique(out.begin(), out.end(), [](auto &a, auto &b) { return a.id == b.id; }), out.end());
    return out;
}

static std::vector<std::string> modes() {
    std::vector<std::string> out;
    GVariant *r = mako("Get", g_variant_new("(ss)", MAKO_IFACE, "Modes"), "org.freedesktop.DBus.Properties");
    if (!r)
        return out;
    GVariant *v = nullptr;
    g_variant_get(r, "(v)", &v);
    GVariantIter iter;
    g_variant_iter_init(&iter, v);
    const char *m;
    while (g_variant_iter_next(&iter, "&s", &m))
        out.emplace_back(m);
    g_variant_unref(v);
    g_variant_unref(r);
    return out;
}

static bool dnd_on() {
    auto m = modes();
    return std::find(m.begin(), m.end(), DND) != m.end();
}

// ---- text ----

// "discord · someone (#channel) — message", on one line, without discord's invisible isolate marks
static std::string one_line(const Notification &n) {
    std::string text = n.app + " · " + n.summary;
    if (!n.body.empty())
        text += " — " + n.body;
    std::string out;
    bool space = false;
    for (const char *p = text.c_str(); *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (c == 0x2068 || c == 0x2069)
            continue;
        if (g_unichar_isspace(c)) {
            space = !out.empty();
            continue;
        }
        if (space)
            out += ' ';
        space = false;
        out.append(p, g_utf8_next_char(p) - p);
    }
    return out;
}

static std::string truncate(const std::string &s, long chars) {
    if (g_utf8_strlen(s.c_str(), -1) <= chars)
        return s;
    const char *end = g_utf8_offset_to_pointer(s.c_str(), chars - 1);
    return std::string(s.c_str(), end) + "…";
}

static std::string markup_escape(const std::string &s) {
    char *e = g_markup_escape_text(s.c_str(), -1);
    std::string out = e;
    g_free(e);
    return out;
}

static std::string json_escape(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out += char(c);
            }
        }
    }
    return out;
}

// ---- what the bar shows ----

struct Line {
    std::string ticker, full; // shortened for the bar, and whole for the tooltip
};

struct View {
    bool dnd = false;
    size_t total = 0;
    std::vector<Line> unread; // newest first
    guint32 newest = 0;       // newest notification id, read or not
};

static View load_view() {
    View v;
    State s = load_state();
    v.dnd = dnd_on();
    auto items = notifications(s);
    v.total = items.size();
    v.newest = items.empty() ? 0 : items.front().id;
    for (auto &n : items)
        if (n.id > s.seen) {
            std::string line = one_line(n);
            v.unread.push_back({truncate(line, TICKER_MAX_CHARS), truncate(line, 300)});
        }
    return v;
}

// number of frames one line takes to slide all the way through
static long frames(const std::string &line) { return g_utf8_strlen(line.c_str(), -1) + TICKER_WIDTH; }

// one marquee frame: a TICKER_WIDTH-character window, `offset` steps into
// <TICKER_WIDTH blanks> line <TICKER_WIDTH blanks>. The text enters on the right, slides left and
// leaves, and the box stays the same width the whole time (the bar font is monospace).
static std::string frame(const std::string &line, long offset) {
    std::vector<std::string> chars;
    for (const char *p = line.c_str(); *p; p = g_utf8_next_char(p))
        chars.emplace_back(p, g_utf8_next_char(p) - p);
    std::string out;
    for (long i = offset - TICKER_WIDTH; i < offset; i++)
        out += i >= 0 && i < long(chars.size()) ? chars[i] : " ";
    return out;
}

// waybar json for the notification `current` at marquee position `offset`
static std::string render(const View &v, size_t current, long offset) {
    std::string text, tooltip, cls;
    if (v.dnd) {
        text = BELL_OFF;
        tooltip = "Do not disturb";
        cls = "dnd";
    } else {
        tooltip = std::to_string(v.unread.size()) + " unread · " + std::to_string(v.total) + " total";
        if (v.unread.empty()) {
            text = BELL;
        } else {
            const Line &l = v.unread[current % v.unread.size()];
            text = std::string(BELL) + " " + std::to_string(v.unread.size()) + " <span font_family='JetBrainsMono Nerd Font' color='" TICKER_COLOR "'>" +
                   markup_escape(frame(l.ticker, offset)) + "</span>";
            tooltip += "\n\n" + markup_escape(l.full);
            cls = "unread";
        }
    }
    return "{\"text\":\"" + json_escape(text) + "\",\"tooltip\":\"" + json_escape(tooltip) + "\",\"class\":\"" + cls +
           "\"}";
}

// ---- commands ----

static View view;
static size_t current; // which unread notification is sliding through
static long offset;    // how far it has slid
static std::string last_printed;

static void print_view() {
    std::string json = render(view, current, offset);
    if (json == last_printed)
        return;
    std::puts(json.c_str());
    std::fflush(stdout);
    last_printed = json;
}

static void reload() {
    guint32 before = view.newest;
    view = load_view();
    if (view.newest > before) { // a new notification: slide it in right away
        current = 0;
        offset = 0;
    }
    if (view.unread.empty())
        current = offset = 0;
    else
        current %= view.unread.size();
    print_view();
}

static int watch() {
    GMainLoop *loop = g_main_loop_new(nullptr, FALSE);
    view = load_view();
    print_view();

    g_timeout_add(FRAME_MS, [](gpointer) -> gboolean {
        if (view.dnd || view.unread.empty())
            return G_SOURCE_CONTINUE;
        if (++offset > frames(view.unread[current].ticker)) { // slid out: on to the next one
            offset = 0;
            current++;
            reload();
        } else {
            print_view();
        }
        return G_SOURCE_CONTINUE;
    }, nullptr);
    // list/clear/dnd ran: redraw now
    g_unix_signal_add(SIGUSR1, [](gpointer) -> gboolean {
        reload();
        return G_SOURCE_CONTINUE;
    }, nullptr);
    // a notification arrived or closed
    g_dbus_connection_signal_subscribe(
        bus, MAKO_BUS, "org.freedesktop.DBus.Properties", "PropertiesChanged", MAKO_PATH, MAKO_IFACE,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, gpointer) { reload(); },
        nullptr, nullptr);
    // in case a change slipped past (mako restarted, ...)
    g_timeout_add_seconds(10, [](gpointer) -> gboolean {
        reload();
        return G_SOURCE_CONTINUE;
    }, nullptr);

    g_main_loop_run(loop);
    return 0;
}

static void show_list() {
    State s = load_state();
    auto items = notifications(s);
    if (!items.empty()) {
        s.seen = std::max(s.seen, items.front().id);
        save_state(s);
    }
    std::vector<std::string> lines;
    for (auto &n : items)
        lines.push_back(one_line(n));
    if (lines.empty())
        lines.push_back("No notifications");
    fuzzel({"--prompt", "Notifications: ", "--width", "60"}, lines);
}

static void clear() {
    State s = load_state();
    auto items = notifications(s);
    if (!items.empty())
        s.seen = s.cleared = items.front().id;
    save_state(s);
}

static void toggle_dnd() {
    auto m = modes();
    auto it = std::find(m.begin(), m.end(), DND);
    if (it != m.end())
        m.erase(it);
    else
        m.emplace_back(DND);
    if (m.empty())
        m.emplace_back("default");
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    for (auto &x : m)
        g_variant_builder_add(&b, "s", x.c_str());
    if (GVariant *r = mako("SetModes", g_variant_new("(as)", &b)))
        g_variant_unref(r);
    poke_watchers();
}

int main(int argc, char **argv) {
    GError *err = nullptr;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!bus) {
        std::fprintf(stderr, "notifications: %s\n", err->message);
        return 1;
    }
    std::string cmd = argc > 1 ? argv[1] : "status";
    if (cmd == "watch")
        return watch();
    if (cmd == "status")
        std::puts(render(load_view(), 0, TICKER_WIDTH).c_str()); // first notification, at the left edge
    else if (cmd == "list")
        show_list();
    else if (cmd == "clear")
        clear();
    else if (cmd == "dnd")
        toggle_dnd();
    else {
        std::fprintf(stderr, "usage: notifications [watch|status|list|clear|dnd]\n");
        return 2;
    }
    return 0;
}
