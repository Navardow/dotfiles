// Capri, the desktop assistant: Claude Code as an agent that lives on the desktop, in a drop-down panel (Mod+A,
// top right). It is a real Claude Code session (your login, your settings, skills, plugins, MCP
// connectors, subagents, web), kept running between messages, working in ~/Assistant with your whole
// home folder in reach.
//   assistant           the daemon (niri starts it at login): keeps the panel ready, hidden
//   assistant toggle    show / hide the panel (Mod+A)
//   assistant ask TEXT  send TEXT to it, as if typed in the panel (for keybinds and scripts)
//   assistant checkin   have it check in now (it speaks up only if something is worth it)
// The panel: Enter sends, Esc hides, Ctrl+N new conversation, Ctrl+M what it remembers about you,
// Ctrl+C interrupts. When it needs your OK it shows a permission card (Y allow, A always allow, N deny)
// and pops up if hidden; questions it asks come with buttons.
// Permissions work like Claude Code in the terminal: auto mode decides most actions, the rest ask you
// through the card (the panel is the SDK "host": --input-format stream-json, --permission-prompt-tool
// stdio). It remembers you across conversations with Claude Code's memory (in this project's folder
// under ~/.claude/projects), and past chats come back after a restart.
// Its name and personality are in persona.md, next to this file (restart the assistant after editing).
// It writes $XDG_STATE_HOME/assistant/status for the wallpaper (config/wallpaper), which shows it.
// It also starts conversations: check-ins a few times a day (CHECKINS) and on login, where it looks at
// what matters to you and only speaks up when something is worth it, and follow-ups it schedules
// itself in ~/Assistant/followups.txt. When it has something, you get a notification (click to open)
// and the wallpaper shows NEW MESSAGE.

#include <glib-unix.h>
#include <gtk-layer-shell.h>
#include <gtkmm.h>
#include <json-glib/json-glib.h>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <glib/gstdio.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

static constexpr const char *NAME = "assistant";
static constexpr int PANEL_W = 720, PANEL_H = 620, PANEL_TOP = 36, PANEL_RIGHT = 16;
static constexpr size_t HISTORY_ITEMS = 60; // past messages shown when the panel starts
// when it checks in on its own (local hours), not inside quiet hours; and on login if the last
// check-in is older than LOGIN_CHECKIN_HOURS
static constexpr int CHECKINS[] = {8, 12, 16, 20};
static constexpr int QUIET_FROM = 23, QUIET_UNTIL = 7;
static constexpr int LOGIN_CHECKIN_HOURS = 3;

static const char SYSTEM_PROMPT[] =
    "You are the user's desktop assistant, opened from a hotkey panel on their Linux desktop (niri). Stay in the "
    "persona described above. "
    "Help with daily life (planners, school, email) and with their computer. Answers show in a small panel: "
    "be brief, use short paragraphs and lists, no tables. Their planner, notes and school files live in "
    "~/Assistant, your working folder; create and update files there when asked. You have full access to the "
    "computer, their whole home folder and their connected accounts (email and others), with the same tools as "
    "Claude Code in a terminal. Actions that need approval show the user a permission card in the panel. Still, "
    "before anything hard to undo (sending or deleting email, deleting files, installing or removing software, "
    "changing system settings) say what you are about to do. "
    "You are their long-term assistant, so remember them across conversations with your memory: whenever you learn "
    "something lasting about them (school and classes, schedule and deadlines, people in their life, preferences, "
    "routines, ongoing plans and projects), save it; when a saved fact turns out wrong or out of date, update it. "
    "Check your memories before asking something you might already know, and use them without being asked. Don't "
    "save passwords, codes or other secrets. "
    "You can also start conversations. The panel checks in with you a few times a day with a message marked "
    "[desktop check-in]; those come from the panel, not the user. To bring something up yourself at a set time "
    "(a reminder they asked for, a deadline, checking how something went), add a line to ~/Assistant/followups.txt "
    "in the form `YYYY-MM-DD HH:MM | what to bring up` (local time); at that time you get a [desktop follow-up] "
    "message with it.";

// ---- paths and status ----

static std::string home() { return g_get_home_dir(); }
static std::string workdir() { return home() + "/Assistant"; }

// Claude Code's folder for this working directory: ~/.claude/projects/<workdir with every character but
// letters and digits turned into '-'>; it holds the conversations and the memory
static std::string project_dir() {
    std::string folder = workdir();
    for (char &c : folder)
        if (!g_ascii_isalnum(c))
            c = '-';
    return home() + "/.claude/projects/" + folder;
}
static std::string memory_dir() { return project_dir() + "/memory"; }

// memory file name -> modification time, to see what a reply remembered
static std::map<std::string, gint64> memory_snapshot() {
    std::map<std::string, gint64> out;
    GDir *dir = g_dir_open(memory_dir().c_str(), 0, nullptr);
    if (!dir)
        return out;
    while (const char *name = g_dir_read_name(dir)) {
        GStatBuf st;
        std::string path = memory_dir() + "/" + name;
        if (g_str_has_suffix(name, ".md") && strcmp(name, "MEMORY.md") != 0 && g_stat(path.c_str(), &st) == 0)
            out[name] = gint64(st.st_mtime);
    }
    g_dir_close(dir);
    return out;
}

// a memory file's one-line description (its "description:" front matter), or its name
static std::string memory_description(const std::string &file) {
    std::ifstream f(memory_dir() + "/" + file);
    for (std::string line; std::getline(f, line);)
        if (line.rfind("description:", 0) == 0) {
            std::string d = line.substr(12);
            d.erase(0, d.find_first_not_of(' '));
            if (!d.empty())
                return d;
        }
    return file.substr(0, file.size() - 3);
}
static std::string state_dir() { return std::string(g_get_user_state_dir()) + "/assistant"; }
static std::string status_path() { return state_dir() + "/status"; }
static std::string session_path() { return state_dir() + "/session"; }
static std::string followups_path() { return workdir() + "/followups.txt"; }
static std::string checkin_path() { return state_dir() + "/last-checkin"; }
static std::string ask_path() { return std::string(g_get_user_runtime_dir()) + "/assistant.ask"; }
static std::string pid_path() { return std::string(g_get_user_runtime_dir()) + "/assistant.pid"; }
// Mod+A pressed before the daemon was up: it opens the panel as soon as it is ready
static std::string open_request_path() { return std::string(g_get_user_runtime_dir()) + "/assistant.open"; }

static std::string slurp(const std::string &path) {
    std::ifstream f(path);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

static std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    return s;
}

// read by the wallpaper: the state (ready, thinking, working, waiting, message, error, offline), a short
// text, and "open" while the panel is up (the wallpaper then hides its copy, which sits under the panel)
static bool panel_open = false;
static void write_status(const std::string &state, const std::string &text) {
    g_mkdir_with_parents(state_dir().c_str(), 0755);
    std::string body = state + "\n" + text + "\n" + (panel_open ? "open" : "closed") + "\n";
    g_file_set_contents(status_path().c_str(), body.c_str(), -1, nullptr);
}

static pid_t daemon_pid() {
    pid_t pid = std::atoi(slurp(pid_path()).c_str());
    if (pid <= 0 || pid == getpid())
        return 0;
    return trim(slurp("/proc/" + std::to_string(pid) + "/comm")) == NAME ? pid : 0;
}

// persona.md beside the executable (config/assistant), then the instructions
static std::string system_prompt() {
    std::string dir;
    if (char *exe = g_file_read_link("/proc/self/exe", nullptr)) {
        char *d = g_path_get_dirname(exe);
        dir = d;
        g_free(d);
        g_free(exe);
    }
    std::string persona = trim(slurp(dir + "/persona.md"));
    return (persona.empty() ? "" : persona + "\n\n") + SYSTEM_PROMPT;
}

static std::string claude_path() {
    if (char *p = g_find_program_in_path("claude")) {
        std::string s = p;
        g_free(p);
        return s;
    }
    return home() + "/.local/bin/claude"; // niri's environment may not have ~/.local/bin on PATH
}

// "mcp__claude_ai_Gmail__search_threads" -> "Gmail · search threads"
static std::string tool_label(const std::string &name) {
    if (name.rfind("mcp__", 0) == 0) {
        std::string rest = name.substr(5);
        auto sep = rest.find("__");
        std::string server = rest.substr(0, sep), tool = sep == std::string::npos ? "" : rest.substr(sep + 2);
        if (server.rfind("claude_ai_", 0) == 0)
            server = server.substr(10);
        std::replace(server.begin(), server.end(), '_', ' ');
        std::replace(tool.begin(), tool.end(), '_', ' ');
        return server + " · " + tool;
    }
    if (name == "WebSearch") return "searching the web";
    if (name == "WebFetch") return "reading a web page";
    if (name == "Read") return "reading a file";
    if (name == "Write" || name == "Edit") return "writing a file";
    if (name == "Bash") return "checking the system";
    if (name == "Glob" || name == "Grep") return "looking through files";
    return name;
}

static std::string escape(const std::string &s) {
    char *e = g_markup_escape_text(s.c_str(), -1);
    std::string out = e;
    g_free(e);
    return out;
}

// enough markdown for a chat panel: headings, **bold**, `code`, ``` code blocks ```, bullets
static std::string markdown(const std::string &text) {
    std::string out;
    std::istringstream in(text);
    static const std::regex bold(R"(\*\*([^*]+)\*\*)"), code("`([^`]+)`");
    bool first = true, in_code = false;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("```", 0) == 0) { // fence: no line of its own, just switch
            in_code = !in_code;
            continue;
        }
        if (in_code) {
            out += std::string(first ? "" : "\n") + "  <span font_family='JetBrainsMono Nerd Font' foreground='#00f0ff'>" +
                   escape(line) + "</span>";
            first = false;
            continue;
        }
        std::string l = escape(line);
        bool heading = false;
        while (!l.empty() && l[0] == '#') {
            l.erase(0, 1);
            heading = true;
        }
        if (heading && !l.empty() && l[0] == ' ')
            l.erase(0, 1);
        if (l.rfind("- ", 0) == 0 || l.rfind("* ", 0) == 0)
            l = "  • " + l.substr(2);
        l = std::regex_replace(l, bold, "<b>$1</b>");
        l = std::regex_replace(l, code, "<span font_family='JetBrainsMono Nerd Font' foreground='#00f0ff'>$1</span>");
        if (heading)
            l = "<b><span foreground='#00f0ff'>" + l + "</span></b>";
        out += (first ? "" : "\n") + l;
        first = false;
    }
    return out;
}

static std::string first_line(const std::string &text, size_t max) {
    std::string s;
    for (char c : text) {
        if (c == '\n') {
            if (!s.empty())
                break;
            continue;
        }
        s += c;
    }
    // strip markdown marks for the wallpaper
    std::string clean;
    for (char c : s)
        if (c != '*' && c != '`' && c != '#')
            clean += c;
    if (g_utf8_strlen(clean.c_str(), -1) > long(max))
        clean = std::string(clean.c_str(), (const char *)g_utf8_offset_to_pointer(clean.c_str(), max - 1)) + "…";
    return clean;
}

// ---- desktop notifications (mako), over D-Bus ----

static GDBusConnection *session_bus() {
    static GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    return bus;
}

// returns the notification id, 0 if it couldn't be shown
static guint32 notify(const std::string &summary, const std::string &body) {
    if (!session_bus())
        return 0;
    GVariantBuilder actions, hints;
    g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&actions, "s", "default");
    g_variant_builder_add(&actions, "s", "Open");
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("assistant"));
    GVariant *r = g_dbus_connection_call_sync(
        session_bus(), "org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
        "Notify", g_variant_new("(susssasa{sv}i)", "Capri", 0u, "", summary.c_str(), body.c_str(), &actions, &hints, -1),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    guint32 id = 0;
    if (r) {
        g_variant_get(r, "(u)", &id);
        g_variant_unref(r);
    }
    return id;
}

// ---- the panel ----

static const char CSS[] = R"(
window { background: transparent; }
* { font-family: "JetBrainsMono Nerd Font"; outline: none; }
.panel { background-color: #08061a; border: 1px solid rgba(0, 240, 255, 0.6);
         border-left: 3px solid #00f0ff; border-radius: 2px; box-shadow: 0 0 10px rgba(0, 240, 255, 0.45);
         margin: 8px; }
.header { padding: 12px 16px 8px 16px; border-bottom: 1px solid rgba(0, 240, 255, 0.25); }
.title { color: #d8dcff; font-weight: bold; font-size: 15px;
         text-shadow: -2px 0 rgba(185, 103, 255, 0.75), 2px 0 rgba(0, 240, 255, 0.75); }
.dim { color: #6b6f9a; font-size: 10px; }
.state { color: #05ffa1; font-size: 10px; font-weight: bold; }
.state.busy { color: #b967ff; }
.state.error { color: #ff8c1a; }
scrolledwindow, viewport { background: transparent; }
.messages { padding: 12px 16px; }
.you { color: #00f0ff; font-size: 12px; font-weight: bold; margin-top: 10px; }
.claude { color: #d8dcff; font-size: 12px; margin-top: 6px; }
.tool { color: #6b6f9a; font-size: 10px; margin-top: 2px; }
.error-text { color: #ff8c1a; font-size: 11px; margin-top: 6px; }
entry { background-color: rgba(18, 10, 40, 0.9); color: #d8dcff; caret-color: #00f0ff;
        border: 1px solid #3a3456; border-radius: 0; padding: 8px 10px; margin: 10px 16px 14px 16px;
        box-shadow: none; font-size: 12px; }
entry:focus { border-color: #00f0ff; box-shadow: 0 0 6px rgba(0, 240, 255, 0.45); }
.card { background-color: rgba(252, 238, 10, 0.06); border: 1px solid rgba(252, 238, 10, 0.6);
        border-left: 3px solid #fcee0a; padding: 8px 10px; margin-top: 8px; }
.card-title { color: #fcee0a; font-size: 11px; font-weight: bold; }
.card-body { color: #d8dcff; font-size: 11px; }
.card-dim { color: #6b6f9a; font-size: 10px; }
.card button { background-image: none; background-color: rgba(18, 10, 40, 0.9); color: #d8dcff;
               border: 1px solid #3a3456; border-radius: 0; box-shadow: none; padding: 3px 12px; font-size: 10px; }
.card button:hover { border-color: #00f0ff; color: #00f0ff; }
.card button.allow { border-color: rgba(5, 255, 161, 0.6); color: #05ffa1; }
.card button.deny { border-color: rgba(255, 140, 26, 0.6); color: #ff8c1a; }
.state.waiting { color: #fcee0a; }
scrollbar, scrollbar trough { background: transparent; border: none; }
scrollbar slider { background-color: #3a3456; min-width: 4px; border-radius: 0; border: none; }
)";

class Panel : public Gtk::Window {
public:
    Panel() {
        if (auto rgba = get_screen()->get_rgba_visual())
            gtk_widget_set_visual(GTK_WIDGET(gobj()), rgba->gobj());
        set_app_paintable(true);
        GtkWindow *w = gobj();
        gtk_layer_init_for_window(w);
        gtk_layer_set_namespace(w, NAME);
        gtk_layer_set_layer(w, GTK_LAYER_SHELL_LAYER_OVERLAY);
        // top right, under the bar, over the assistant's status on the wallpaper
        gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_TOP, PANEL_TOP);
        gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_RIGHT, PANEL_RIGHT);

        panel.get_style_context()->add_class("panel");
        panel.set_size_request(PANEL_W, PANEL_H);
        title.set_text("CAPRI");
        title.get_style_context()->add_class("title");
        title.set_xalign(0);
        state.get_style_context()->add_class("state");
        hint.set_text("ENTER SEND · ESC HIDE · CTRL+N NEW · CTRL+M MEMORY · CTRL+C INTERRUPT");
        hint.get_style_context()->add_class("dim");
        header.get_style_context()->add_class("header");
        header.set_spacing(14);
        header.pack_start(title, false, false);
        header.pack_start(state, false, false);
        header.pack_end(hint, false, false);

        messages.get_style_context()->add_class("messages");
        messages.set_valign(Gtk::ALIGN_START);
        scroll.set_policy(Gtk::POLICY_NEVER, Gtk::POLICY_AUTOMATIC);
        scroll.add(messages);
        entry.set_placeholder_text("talk to capri: planners, school, email, this computer…");
        entry.signal_activate().connect([this] { send(); });

        panel.pack_start(header, false, false);
        panel.pack_start(scroll, true, true);
        panel.pack_start(entry, false, false);
        add(panel);

        signal_key_press_event().connect([this](GdkEventKey *e) { return on_key(e); }, false);
        session = trim(slurp(session_path()));
        set_state("ready", session.empty() ? "" : "continuing your last conversation");
        if (!session.empty() && load_history())
            note("earlier in this conversation · ctrl+n for a new one");
        g_mkdir_with_parents(workdir().c_str(), 0755);
        start_scheduler();
    }

    // `assistant ask TEXT`: the text arrives in a file, then SIGUSR2
    void ask_from_file() {
        std::string text = trim(slurp(ask_path()));
        unlink(ask_path().c_str());
        if (text.empty())
            return;
        if (text == "\x01checkin") {
            checkin("you asked for a check-in");
            return;
        }
        if (!panel_open)
            toggle();
        entry.set_text(text);
        send();
    }

    void toggle() {
        if (panel_open) {
            hide_panel();
            return;
        }
        gtk_layer_set_keyboard_mode(gobj(), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        show_all();
        present();
        entry.grab_focus();
        scroll_down();
        panel_open = true;
        if (status_state == "message") // seen
            set_state("ready", status_text);
        else
            write_status(status_state, status_text);
    }

private:
    Gtk::Box panel{Gtk::ORIENTATION_VERTICAL}, header{Gtk::ORIENTATION_HORIZONTAL}, messages{Gtk::ORIENTATION_VERTICAL};
    Gtk::Label title, state, hint;
    Gtk::ScrolledWindow scroll;
    Gtk::Entry entry;

    std::string session, reply;
    Gtk::Label *answer = nullptr; // the reply being streamed
    // the Claude Code process, kept running between messages
    GSubprocess *proc = nullptr;
    GOutputStream *in = nullptr;
    GDataInputStream *out = nullptr;
    GCancellable *cancel = nullptr;
    bool busy = false;  // a reply is under way
    int request_id = 0; // for our control requests

    // a permission or question card waiting for you
    struct Pending {
        std::string id, tool;
        JsonNode *input = nullptr, *suggestions = nullptr;
        Gtk::Box *card = nullptr;
        std::vector<std::string> questions; // AskUserQuestion: the questions, in order
        std::map<std::string, std::string> answers;
        ~Pending() {
            if (input)
                json_node_unref(input);
            if (suggestions)
                json_node_unref(suggestions);
        }
    };
    std::unique_ptr<Pending> pending;

    // ---- conversations it starts ----
    std::string status_state, status_text;
    bool proactive = false;            // the running turn is a check-in or follow-up
    std::vector<Gtk::Widget *> proactive_widgets; // what it showed while checking (removed if it stays quiet)
    std::vector<std::string> queued;   // check-ins waiting for you to be done
    guint32 notification = 0;

    static std::time_t now() { return std::time(nullptr); }

    void start_scheduler() {
        Glib::signal_timeout().connect_seconds([this] { tick(); return true; }, 60);
        // a notification click opens the panel
        if (session_bus())
            g_dbus_connection_signal_subscribe(
                session_bus(), nullptr, "org.freedesktop.Notifications", "ActionInvoked", "/org/freedesktop/Notifications",
                nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                [](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *params, gpointer p) {
                    auto *self = static_cast<Panel *>(p);
                    guint32 id;
                    const char *action;
                    g_variant_get(params, "(u&s)", &id, &action);
                    if (id && id == self->notification && !panel_open)
                        self->toggle();
                },
                this, nullptr);
        // on login: a check-in if the last one is a while ago
        std::time_t last = std::atoll(slurp(checkin_path()).c_str());
        if (!quiet_hours() && now() - last > LOGIN_CHECKIN_HOURS * 3600)
            Glib::signal_timeout().connect_seconds_once([this] { checkin("you just logged in"); }, 120);
    }

    static bool quiet_hours() {
        std::time_t t = now();
        int h = std::localtime(&t)->tm_hour;
        return QUIET_FROM > QUIET_UNTIL ? (h >= QUIET_FROM || h < QUIET_UNTIL) : (h >= QUIET_FROM && h < QUIET_UNTIL);
    }

    void tick() {
        // follow-ups it scheduled itself: due ones are taken out of the file and brought up
        std::ifstream f(followups_path());
        std::vector<std::string> keep, due;
        for (std::string line; std::getline(f, line);) {
            std::string t = trim(line);
            struct tm when = {};
            const char *rest = t.empty() ? nullptr : strptime(t.c_str(), "%Y-%m-%d %H:%M", &when);
            if (!rest) {
                if (!t.empty())
                    keep.push_back(line); // not a follow-up line: leave it alone
                continue;
            }
            when.tm_isdst = -1;
            if (std::mktime(&when) <= now()) {
                std::string what = rest;
                auto bar = what.find('|');
                what = trim(bar == std::string::npos ? what : what.substr(bar + 1));
                what.erase(0, what.find_first_not_of(' '));
                due.push_back(what.empty() ? t : what);
            } else {
                keep.push_back(line);
            }
        }
        f.close();
        if (!due.empty()) {
            std::string body;
            for (auto &l : keep)
                body += l + "\n";
            g_file_set_contents(followups_path().c_str(), body.c_str(), -1, nullptr);
            for (auto &d : due)
                queue("[desktop follow-up] You scheduled this: " + d +
                      ". Bring it up with the user now, briefly. (This comes from the panel, not the user.)");
        }

        // check-ins at the set hours, once each
        std::time_t t = now();
        struct tm today = *std::localtime(&t);
        std::time_t last = std::atoll(slurp(checkin_path()).c_str());
        for (int hour : CHECKINS) {
            struct tm slot = today;
            slot.tm_hour = hour;
            slot.tm_min = slot.tm_sec = 0;
            slot.tm_isdst = -1;
            std::time_t at = std::mktime(&slot);
            if (at <= t && t - at < 2 * 3600 && last < at && !quiet_hours()) {
                checkin("the " + std::to_string(hour) + ":00 check-in");
                break;
            }
        }
        run_queued();
    }

    void checkin(const std::string &why) {
        std::ofstream(checkin_path()) << now() << "\n";
        std::time_t t = now();
        char when[64];
        std::strftime(when, sizeof when, "%A %d %B, %H:%M", std::localtime(&t));
        queue(std::string("[desktop check-in] ") + when + " (" + why + "). This message comes from the desktop panel, "
              "not the user. Look at what matters to them right now: your memories of them, their files in ~/Assistant "
              "(planners, school), Brightspace (get_upcoming_deadlines for the current term's courses, new announcements; add "
              "a followups.txt reminder for any new due date), unread or important email, deadlines and plans coming up, anything wrong with the "
              "computer. If something is worth telling them, write it as one short message to them (no preamble about "
              "checking in). If nothing is worth interrupting them for, reply with exactly NOTHING.");
    }

    void queue(const std::string &prompt) {
        queued.push_back(prompt);
        run_queued();
    }

    // one at a time, and never while you're talking to it or a card waits for you
    void run_queued() {
        if (queued.empty() || busy || pending || !entry.get_text().empty())
            return;
        std::string prompt = queued.front();
        queued.erase(queued.begin());
        if (!proc && !start_process())
            return;
        proactive = true;
        proactive_widgets.clear();
        answer = nullptr;
        reply.clear();
        busy = true;
        user_message(prompt);
        memories_before = memory_snapshot();
        set_state("thinking", "checking in");
    }

    void hide_panel() {
        gtk_layer_set_keyboard_mode(gobj(), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        hide();
        panel_open = false;
        write_status(status_state, status_text);
    }

    bool on_key(GdkEventKey *e) {
        bool ctrl = e->state & GDK_CONTROL_MASK;
        if (e->keyval == GDK_KEY_Escape) {
            hide_panel();
            return true;
        }
        // a permission card answers to y / a / n while nothing is being typed
        if (pending && pending->questions.empty() && !ctrl && entry.get_text().empty()) {
            if (e->keyval == GDK_KEY_y || e->keyval == GDK_KEY_Y) { answer_permission(true, false); return true; }
            if (e->keyval == GDK_KEY_a || e->keyval == GDK_KEY_A) { answer_permission(true, true); return true; }
            if (e->keyval == GDK_KEY_n || e->keyval == GDK_KEY_N) { answer_permission(false, false); return true; }
        }
        if (ctrl && (e->keyval == GDK_KEY_n || e->keyval == GDK_KEY_N)) {
            if (!busy) {
                stop_process();
                session.clear();
                unlink(session_path().c_str());
                for (auto *child : messages.get_children())
                    messages.remove(*child), delete child;
                note("new conversation");
                set_state("ready", "");
            }
            return true;
        }
        if (ctrl && (e->keyval == GDK_KEY_m || e->keyval == GDK_KEY_M)) {
            show_memories();
            return true;
        }
        if (ctrl && (e->keyval == GDK_KEY_c || e->keyval == GDK_KEY_C) && busy &&
            !gtk_editable_get_selection_bounds(GTK_EDITABLE(entry.gobj()), nullptr, nullptr)) {
            interrupt();
            return true;
        }
        return false;
    }

    Gtk::Label *add_label(const std::string &cls, const std::string &markup) {
        auto *l = new Gtk::Label(); // owned by `messages`; deleted when cleared
        l->set_markup(markup);
        l->set_line_wrap(true);
        l->set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
        l->set_max_width_chars(80);
        l->set_xalign(0);
        l->set_selectable(true);
        l->set_can_focus(false);
        l->get_style_context()->add_class(cls);
        messages.pack_start(*l, false, false);
        l->show();
        scroll_down();
        return l;
    }

    void note(const std::string &text) { add_label("tool", escape("// " + text)); }

    // Claude Code keeps every conversation as a transcript under ~/.claude/projects/<folder>/<session>.jsonl
    // (the folder is the working directory with everything but letters and digits turned into '-');
    // rebuild the panel from it: your prompts, its replies, and which tools it used
    bool load_history() {
        std::ifstream f(project_dir() + "/" + session + ".jsonl");
        if (!f)
            return false;

        struct Item {
            std::string cls, text;
        };
        std::vector<Item> items;
        auto add_reply = [&](const std::string &text) { // one reply can span several transcript entries
            if (!items.empty() && items.back().cls == "claude")
                items.back().text += "\n\n" + text;
            else
                items.push_back({"claude", text});
        };
        for (std::string line; std::getline(f, line);) {
            JsonParser *parser = json_parser_new();
            if (!json_parser_load_from_data(parser, line.c_str(), -1, nullptr) ||
                !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
                g_object_unref(parser);
                continue;
            }
            JsonObject *e = json_node_get_object(json_parser_get_root(parser));
            const char *type = json_object_has_member(e, "type") ? json_object_get_string_member(e, "type") : "";
            bool meta = json_object_has_member(e, "isMeta") && json_object_get_boolean_member(e, "isMeta");
            bool side = json_object_has_member(e, "isSidechain") && json_object_get_boolean_member(e, "isSidechain");
            JsonObject *msg = json_object_has_member(e, "message") && JSON_NODE_HOLDS_OBJECT(json_object_get_member(e, "message"))
                                  ? json_object_get_object_member(e, "message")
                                  : nullptr;
            std::string kind = type ? type : "";
            if (msg && !meta && !side && (kind == "user" || kind == "assistant") && json_object_has_member(msg, "content")) {
                JsonNode *content = json_object_get_member(msg, "content");
                if (kind == "user" && JSON_NODE_HOLDS_VALUE(content)) {
                    std::string text = json_node_get_string(content) ?: "";
                    if (!text.empty() && text[0] != '<')
                        items.push_back({"you", text});
                } else if (JSON_NODE_HOLDS_ARRAY(content)) {
                    JsonArray *blocks = json_node_get_array(content);
                    for (guint i = 0; i < json_array_get_length(blocks); i++) {
                        JsonNode *bn = json_array_get_element(blocks, i);
                        if (!JSON_NODE_HOLDS_OBJECT(bn))
                            continue;
                        JsonObject *b = json_node_get_object(bn);
                        std::string bt = json_object_has_member(b, "type") ? json_object_get_string_member(b, "type") : "";
                        if (bt == "text" && json_object_has_member(b, "text")) {
                            std::string text = json_object_get_string_member(b, "text") ?: "";
                            if (text.empty() || text[0] == '<') // system reminders, not words
                                continue;
                            if (kind == "user")
                                items.push_back({"you", text});
                            else
                                add_reply(text);
                        } else if (bt == "tool_use" && kind == "assistant" && json_object_has_member(b, "name")) {
                            items.push_back({"tool", tool_label(json_object_get_string_member(b, "name"))});
                        }
                    }
                }
            }
            g_object_unref(parser);
        }
        if (items.empty())
            return false;
        // the most recent part is enough for the panel; the whole conversation is still Claude's context
        size_t from = items.size() > HISTORY_ITEMS ? items.size() - HISTORY_ITEMS : 0;
        if (from)
            note("…older messages not shown");
        for (size_t i = from; i < items.size(); i++) {
            const Item &it = items[i];
            if (it.cls == "you")
                add_label("you", escape("» " + it.text));
            else if (it.cls == "tool")
                note(it.text);
            else
                add_label("claude", markdown(it.text));
        }
        return true;
    }

    void scroll_down() {
        Glib::signal_idle().connect_once([this] {
            auto adj = scroll.get_vadjustment();
            adj->set_value(adj->get_upper());
        });
    }

    void set_state(const std::string &s, const std::string &text) {
        auto ctx = state.get_style_context();
        ctx->remove_class("busy");
        ctx->remove_class("error");
        ctx->remove_class("waiting");
        status_state = s;
        status_text = text;
        if (s == "thinking" || s == "working")
            ctx->add_class("busy");
        if (s == "error")
            ctx->add_class("error");
        if (s == "waiting")
            ctx->add_class("waiting");
        std::string upper = s == "message" ? "NEW MESSAGE" : s;
        std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
        state.set_text("● " + upper);
        write_status(s, text);
    }

    // ---- talking to Claude Code ----

    void write_line(const std::string &json) {
        if (!in)
            return;
        std::string line = json + "\n";
        g_output_stream_write_all(in, line.data(), line.size(), nullptr, nullptr, nullptr);
        g_output_stream_flush(in, nullptr, nullptr);
    }

    static std::string to_json(JsonNode *node) {
        char *s = json_to_string(node, FALSE);
        std::string out = s;
        g_free(s);
        return out;
    }

    void control(const char *subtype) {
        JsonBuilder *b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "type");
        json_builder_add_string_value(b, "control_request");
        json_builder_set_member_name(b, "request_id");
        json_builder_add_string_value(b, ("panel-" + std::to_string(++request_id)).c_str());
        json_builder_set_member_name(b, "request");
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "subtype");
        json_builder_add_string_value(b, subtype);
        json_builder_end_object(b);
        json_builder_end_object(b);
        JsonNode *n = json_builder_get_root(b);
        write_line(to_json(n));
        json_node_unref(n);
        g_object_unref(b);
    }

    bool start_process() {
        std::vector<std::string> args = {claude_path(), "-p", "--input-format", "stream-json", "--output-format",
                                         "stream-json", "--verbose", "--include-partial-messages",
                                         // like the terminal: auto mode decides, and what it won't decide asks
                                         // you through the panel
                                         "--permission-mode", "auto", "--permission-prompt-tool", "stdio",
                                         "--add-dir", home(), "--append-system-prompt", system_prompt()};
        if (!session.empty()) {
            args.push_back("--resume");
            args.push_back(session);
        }
        std::vector<const char *> argv;
        for (auto &a : args)
            argv.push_back(a.c_str());
        argv.push_back(nullptr);
        GSubprocessLauncher *launcher = g_subprocess_launcher_new(
            GSubprocessFlags(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
        g_subprocess_launcher_set_cwd(launcher, workdir().c_str());
        GError *err = nullptr;
        proc = g_subprocess_launcher_spawnv(launcher, argv.data(), &err);
        g_object_unref(launcher);
        if (!proc) {
            add_label("error-text", escape(std::string("couldn't start claude: ") + err->message));
            g_error_free(err);
            set_state("error", "couldn't start claude");
            return false;
        }
        in = g_subprocess_get_stdin_pipe(proc);
        out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(proc));
        cancel = g_cancellable_new();
        control("initialize"); // makes the panel the host that answers permission prompts
        read_next();
        return true;
    }

    void stop_process() {
        if (!proc)
            return;
        g_cancellable_cancel(cancel);
        g_output_stream_close(in, nullptr, nullptr);
        g_subprocess_force_exit(proc);
        g_clear_object(&out);
        g_clear_object(&cancel);
        g_clear_object(&proc);
        in = nullptr;
        pending.reset();
    }

    void interrupt() {
        control("interrupt");
        note("interrupting…");
    }

    void send() {
        std::string prompt = trim(entry.get_text());
        if (prompt.empty())
            return;
        if (pending && !pending->questions.empty()) { // typed answer to its question
            entry.set_text("");
            answer_question(next_question(), prompt);
            return;
        }
        if (busy || pending)
            return;
        if (!proc && !start_process())
            return;
        entry.set_text("");
        add_label("you", escape("» " + prompt));
        answer = nullptr;
        reply.clear();
        busy = true;

        user_message(prompt);

        memories_before = memory_snapshot();
        set_state("thinking", first_line(prompt, 60));
    }

    void user_message(const std::string &prompt) {
        JsonBuilder *b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "type");
        json_builder_add_string_value(b, "user");
        json_builder_set_member_name(b, "message");
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "role");
        json_builder_add_string_value(b, "user");
        json_builder_set_member_name(b, "content");
        json_builder_add_string_value(b, prompt.c_str());
        json_builder_end_object(b);
        json_builder_end_object(b);
        JsonNode *n = json_builder_get_root(b);
        write_line(to_json(n));
        json_node_unref(n);
        g_object_unref(b);
    }

    void read_next() {
        g_data_input_stream_read_line_async(out, G_PRIORITY_DEFAULT, cancel, [](GObject *src, GAsyncResult *res, gpointer p) {
            gsize len = 0;
            GError *err = nullptr;
            char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, &len, &err);
            bool cancelled = err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            g_clear_error(&err);
            if (cancelled) // stop_process(); `p` may be gone with its stream
                return;
            auto *self = static_cast<Panel *>(p);
            if (!line) {
                self->process_ended();
                return;
            }
            self->handle(line);
            g_free(line);
            self->read_next();
        }, this);
    }

    // Claude Code exited (crashed, or logged out): the next message starts it again, resuming
    void process_ended() {
        if (busy) {
            finish_turn(false, "");
            add_label("error-text", escape("Claude Code stopped. Send again to resume (if it keeps stopping, run `claude` once in a terminal to check the login)."));
            set_state("error", "claude code stopped");
        }
        if (proc)
            g_subprocess_wait(proc, nullptr, nullptr);
        g_clear_object(&out);
        g_clear_object(&cancel);
        g_clear_object(&proc);
        in = nullptr;
        pending.reset();
        busy = false;
    }

    static std::string str(JsonObject *o, const char *key) {
        return o && json_object_has_member(o, key) && JSON_NODE_HOLDS_VALUE(json_object_get_member(o, key)) &&
                       json_node_get_value_type(json_object_get_member(o, key)) == G_TYPE_STRING
                   ? json_object_get_string_member(o, key)
                   : "";
    }
    static JsonObject *obj(JsonObject *o, const char *key) {
        return o && json_object_has_member(o, key) && JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, key))
                   ? json_object_get_object_member(o, key)
                   : nullptr;
    }

    // what a tool call is doing, for the panel: "$ ls ~", "editing ~/Assistant/plan.md", ...
    static std::string tool_detail(const std::string &name, JsonObject *input) {
        auto shorten = [](std::string s) {
            std::string h = g_get_home_dir();
            if (s.rfind(h, 0) == 0)
                s = "~" + s.substr(h.size());
            std::replace(s.begin(), s.end(), '\n', ' ');
            if (g_utf8_strlen(s.c_str(), -1) > 160)
                s = std::string(s.c_str(), (const char *)g_utf8_offset_to_pointer(s.c_str(), 159)) + "…";
            return s;
        };
        if (name == "Bash" && !str(input, "command").empty()) return "$ " + shorten(str(input, "command"));
        if (name == "Read" && !str(input, "file_path").empty()) return "reading " + shorten(str(input, "file_path"));
        if ((name == "Write" || name == "Edit" || name == "NotebookEdit") && !str(input, "file_path").empty())
            return "editing " + shorten(str(input, "file_path"));
        if ((name == "Glob" || name == "Grep") && !str(input, "pattern").empty()) return "searching for " + shorten(str(input, "pattern"));
        if (name == "WebSearch" && !str(input, "query").empty()) return "searching the web: " + shorten(str(input, "query"));
        if (name == "WebFetch" && !str(input, "url").empty()) return "reading " + shorten(str(input, "url"));
        if ((name == "Task" || name == "Agent") && !str(input, "description").empty()) return "agent: " + shorten(str(input, "description"));
        if (name == "Skill" && !str(input, "skill").empty()) return "skill: " + shorten(str(input, "skill"));
        return tool_label(name);
    }

    void handle(const char *line) {
        JsonParser *parser = json_parser_new();
        if (!json_parser_load_from_data(parser, line, -1, nullptr) || !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
            g_object_unref(parser);
            return;
        }
        JsonObject *e = json_node_get_object(json_parser_get_root(parser));
        std::string type = str(e, "type");

        if (type == "system" && !str(e, "session_id").empty()) {
            session = str(e, "session_id");
        } else if (type == "stream_event") {
            JsonObject *ev = obj(e, "event");
            std::string et = str(ev, "type");
            if (et == "content_block_start") {
                JsonObject *block = obj(ev, "content_block");
                std::string bt = str(block, "type");
                if (bt == "tool_use") {
                    set_state("working", tool_label(str(block, "name")));
                } else if (bt == "text") {
                    if (!reply.empty())
                        reply += "\n\n";
                }
            } else if (et == "content_block_delta") {
                JsonObject *delta = obj(ev, "delta");
                if (str(delta, "type") == "text_delta") {
                    reply += str(delta, "text");
                    if (proactive) // shown at the end, if it has anything to say
                        return g_object_unref(parser);
                    if (!answer)
                        answer = add_label("claude", "");
                    answer->set_text(reply);
                    scroll_down();
                }
            }
        } else if (type == "assistant") {
            // the finished message: its tool calls, with what they do (a reply after a tool goes in a new label)
            JsonObject *msg = obj(e, "message");
            if (msg && json_object_has_member(msg, "content") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(msg, "content"))) {
                JsonArray *blocks = json_object_get_array_member(msg, "content");
                for (guint i = 0; i < json_array_get_length(blocks); i++) {
                    JsonNode *bn = json_array_get_element(blocks, i);
                    if (!JSON_NODE_HOLDS_OBJECT(bn))
                        continue;
                    JsonObject *b = json_node_get_object(bn);
                    if (str(b, "type") == "tool_use") {
                        note(tool_detail(str(b, "name"), obj(b, "input")));
                        if (proactive) { // only what it says after its last look counts as the message
                            proactive_widgets.push_back(messages.get_children().back());
                            reply.clear();
                        }
                        if (answer) { // text before the tool stays; what comes after starts fresh
                            answer->set_markup(markdown(reply));
                            answer = nullptr;
                            reply.clear();
                        }
                    }
                }
            }
        } else if (type == "control_request") {
            JsonObject *req = obj(e, "request");
            if (str(req, "subtype") == "can_use_tool")
                ask(str(e, "request_id"), req);
        } else if (type == "result") {
            if (!str(e, "session_id").empty())
                session = str(e, "session_id");
            bool failed = json_object_has_member(e, "is_error") && json_object_get_boolean_member(e, "is_error");
            finish_turn(!failed, str(e, "result"));
        }
        g_object_unref(parser);
    }

    // ---- permission and question cards ----

    Gtk::Label *card_label(Gtk::Box *card, const std::string &cls, const std::string &markup) {
        auto *l = Gtk::manage(new Gtk::Label());
        l->set_markup(markup);
        l->set_line_wrap(true);
        l->set_line_wrap_mode(Pango::WRAP_WORD_CHAR);
        l->set_max_width_chars(78);
        l->set_xalign(0);
        l->set_selectable(true);
        l->set_can_focus(false);
        l->get_style_context()->add_class(cls);
        card->pack_start(*l, false, false);
        return l;
    }

    Gtk::Button *card_button(Gtk::Box *row, const std::string &text, const std::string &cls, std::function<void()> on) {
        auto *b = Gtk::manage(new Gtk::Button(text));
        if (!cls.empty())
            b->get_style_context()->add_class(cls);
        b->set_can_focus(false); // the entry keeps the keyboard
        b->signal_clicked().connect(on);
        row->pack_start(*b, false, false);
        return b;
    }

    void ask(const std::string &id, JsonObject *req) {
        pending = std::make_unique<Pending>();
        pending->id = id;
        pending->tool = str(req, "tool_name");
        JsonNode *input = json_object_has_member(req, "input") ? json_object_get_member(req, "input") : nullptr;
        pending->input = input ? json_node_copy(input) : json_node_new(JSON_NODE_OBJECT);
        if (!input)
            json_node_take_object(pending->input, json_object_new());
        if (json_object_has_member(req, "permission_suggestions"))
            pending->suggestions = json_node_copy(json_object_get_member(req, "permission_suggestions"));

        auto *card = new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 6); // owned by `messages`
        card->get_style_context()->add_class("card");
        pending->card = card;
        JsonObject *in_obj = JSON_NODE_HOLDS_OBJECT(pending->input) ? json_node_get_object(pending->input) : nullptr;

        if (pending->tool == "AskUserQuestion" && in_obj && json_object_has_member(in_obj, "questions")) {
            card_label(card, "card-title", "? CLAUDE ASKS");
            JsonArray *qs = json_object_get_array_member(in_obj, "questions");
            for (guint i = 0; i < json_array_get_length(qs); i++) {
                JsonObject *q = json_array_get_object_element(qs, i);
                std::string question = str(q, "question");
                pending->questions.push_back(question);
                card_label(card, "card-body", "<b>" + escape(question) + "</b>");
                auto *row = Gtk::manage(new Gtk::FlowBox());
                row->set_selection_mode(Gtk::SELECTION_NONE);
                row->set_max_children_per_line(4);
                if (json_object_has_member(q, "options")) {
                    JsonArray *opts = json_object_get_array_member(q, "options");
                    for (guint j = 0; j < json_array_get_length(opts); j++) {
                        JsonObject *o = json_array_get_object_element(opts, j);
                        std::string label = str(o, "label");
                        auto *b = Gtk::manage(new Gtk::Button(label));
                        b->set_can_focus(false);
                        b->set_tooltip_text(str(o, "description"));
                        b->signal_clicked().connect([this, question, label] { answer_question(question, label); });
                        row->add(*b);
                    }
                }
                card->pack_start(*row, false, false);
            }
            card_label(card, "card-dim", "click an answer, or type your own and press Enter");
            set_state("waiting", "has a question for you");
        } else {
            std::string what = tool_detail(pending->tool, in_obj);
            std::string why = str(req, "description");
            card_label(card, "card-title", "⚠ PERMISSION · " + escape(tool_label(pending->tool)));
            card_label(card, "card-body", escape(what));
            if (!why.empty() && why != what)
                card_label(card, "card-dim", escape(why));
            auto *row = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 8));
            card_button(row, "[Y] ALLOW", "allow", [this] { answer_permission(true, false); });
            if (pending->suggestions)
                card_button(row, "[A] ALWAYS ALLOW", "", [this] { answer_permission(true, true); });
            card_button(row, "[N] DENY", "deny", [this] { answer_permission(false, false); });
            card->pack_start(*row, false, false);
            set_state("waiting", "needs your OK: " + first_line(what, 80));
        }
        messages.pack_start(*card, false, false);
        card->show_all();
        if (!panel_open) // it needs you: come up
            toggle();
        scroll_down();
    }

    void respond(JsonNode *response) {
        JsonObject *r = json_object_new();
        json_object_set_string_member(r, "subtype", "success");
        json_object_set_string_member(r, "request_id", pending->id.c_str());
        json_object_set_member(r, "response", response);
        JsonObject *top = json_object_new();
        json_object_set_string_member(top, "type", "control_response");
        json_object_set_object_member(top, "response", r);
        JsonNode *n = json_node_new(JSON_NODE_OBJECT);
        json_node_take_object(n, top);
        write_line(to_json(n));
        json_node_unref(n);
    }

    void close_card(const std::string &verdict) {
        if (pending->card) {
            messages.remove(*pending->card);
            delete pending->card;
        }
        note(verdict);
        pending.reset();
        set_state("working", verdict);
    }

    void answer_permission(bool allow, bool always) {
        if (!pending)
            return;
        JsonObject *r = json_object_new();
        if (allow) {
            json_object_set_string_member(r, "behavior", "allow");
            json_object_set_member(r, "updatedInput", json_node_copy(pending->input));
            if (always && pending->suggestions)
                json_object_set_member(r, "updatedPermissions", json_node_copy(pending->suggestions));
        } else {
            json_object_set_string_member(r, "behavior", "deny");
            json_object_set_string_member(r, "message", "The user denied this in the desktop panel.");
        }
        JsonNode *n = json_node_new(JSON_NODE_OBJECT);
        json_node_take_object(n, r);
        respond(n);
        close_card(allow ? (always ? "always allowed" : "allowed") : "denied");
    }

    std::string next_question() {
        for (auto &q : pending->questions)
            if (!pending->answers.count(q))
                return q;
        return pending->questions.empty() ? "" : pending->questions.back();
    }

    void answer_question(const std::string &question, const std::string &answer_text) {
        if (!pending)
            return;
        pending->answers[question] = answer_text;
        note("answered: " + answer_text);
        if (pending->answers.size() < pending->questions.size())
            return;
        // all answered: pass them back in the tool's input, as Claude Code's own prompt does
        JsonNode *input = json_node_copy(pending->input);
        if (JSON_NODE_HOLDS_OBJECT(input)) {
            JsonObject *answers = json_object_new();
            for (auto &[q, a] : pending->answers)
                json_object_set_string_member(answers, q.c_str(), a.c_str());
            json_object_set_object_member(json_node_get_object(input), "answers", answers);
        }
        JsonObject *r = json_object_new();
        json_object_set_string_member(r, "behavior", "allow");
        json_object_set_member(r, "updatedInput", input);
        JsonNode *n = json_node_new(JSON_NODE_OBJECT);
        json_node_take_object(n, r);
        respond(n);
        close_card("answers sent");
    }

    std::map<std::string, gint64> memories_before;

    // after a reply: name what it saved to memory
    void report_memories() {
        for (auto &[file, mtime] : memory_snapshot()) {
            auto it = memories_before.find(file);
            if (it == memories_before.end())
                note("remembered: " + memory_description(file));
            else if (it->second != mtime)
                note("updated memory: " + memory_description(file));
        }
    }

    // Ctrl+M: everything it remembers, in the panel
    void show_memories() {
        auto all = memory_snapshot();
        if (all.empty()) {
            note("nothing remembered yet; it saves things about you as it learns them");
            return;
        }
        std::string text = "**What I remember about you** (" + std::to_string(all.size()) + ")\n";
        for (auto &[file, mtime] : all)
            text += "- " + memory_description(file) + "\n";
        text += "\nAsk me to forget or change any of it.";
        add_label("claude", markdown(text));
        note(memory_dir());
    }

    void finish_turn(bool ok, const std::string &result) {
        if (reply.empty() && ok && !result.empty())
            reply = result;
        if (proactive) {
            proactive = false;
            std::string said = trim(reply);
            std::string bare;
            for (char c : said)
                if (g_ascii_isalpha(c))
                    bare += g_ascii_toupper(c);
            bool quiet = !ok || said.empty() || bare == "NOTHING";
            for (auto *w : proactive_widgets) { // its looking around, kept only if it speaks up
                if (quiet) {
                    messages.remove(*w);
                    delete w;
                }
            }
            proactive_widgets.clear();
            if (!session.empty())
                std::ofstream(session_path()) << session << "\n";
            report_memories();
            answer = nullptr;
            reply.clear();
            busy = false;
            if (quiet) {
                set_state("ready", status_text == "checking in" ? "" : status_text);
            } else {
                note("capri started this");
                add_label("claude", markdown(said));
                std::string line = first_line(said, 140);
                set_state(panel_open ? "ready" : "message", line);
                if (!panel_open)
                    notification = notify("Capri", first_line(said, 240));
            }
            run_queued();
            return;
        }
        if (!reply.empty()) {
            if (!answer)
                answer = add_label("claude", "");
            answer->set_markup(markdown(reply));
            scroll_down();
        }
        if (!session.empty()) {
            g_mkdir_with_parents(state_dir().c_str(), 0755);
            std::ofstream(session_path()) << session << "\n";
        }
        if (!ok) {
            if (!result.empty())
                add_label("error-text", escape(result));
            set_state("error", result.empty() ? "stopped" : first_line(result, 120));
        } else {
            set_state("ready", reply.empty() ? "done" : first_line(reply, 140));
        }
        report_memories();
        if (pending) { // a question left open when the turn ended
            if (pending->card) {
                messages.remove(*pending->card);
                delete pending->card;
            }
            pending.reset();
        }
        answer = nullptr;
        reply.clear();
        busy = false;
        run_queued();
    }
};

int main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "toggle") == 0) {
        if (pid_t pid = daemon_pid()) {
            kill(pid, SIGUSR1);
        } else { // still starting (or not running): leave a request it picks up when ready
            g_file_set_contents(open_request_path().c_str(), "", -1, nullptr);
            std::fprintf(stderr, "assistant isn't ready yet; it will open when it is\n");
        }
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "checkin") == 0) {
        pid_t pid = daemon_pid();
        if (!pid) {
            std::fprintf(stderr, "assistant isn't running\n");
            return 1;
        }
        g_file_set_contents(ask_path().c_str(), "\x01checkin", -1, nullptr);
        kill(pid, SIGUSR2);
        return 0;
    }
    if (argc >= 3 && std::strcmp(argv[1], "ask") == 0) {
        pid_t pid = daemon_pid();
        if (!pid) {
            std::fprintf(stderr, "assistant isn't running\n");
            return 1;
        }
        std::string text;
        for (int i = 2; i < argc; i++)
            text += std::string(i > 2 ? " " : "") + argv[i];
        g_file_set_contents(ask_path().c_str(), text.c_str(), -1, nullptr);
        kill(pid, SIGUSR2);
        return 0;
    }
    if (argc != 1) {
        std::fprintf(stderr, "usage: assistant [toggle | ask TEXT | checkin]\n");
        return 2;
    }
    if (daemon_pid()) {
        std::fprintf(stderr, "assistant is already running\n");
        return 1;
    }
    g_set_prgname(NAME);
    Gtk::Main kit(argc, argv);

    auto css = Gtk::CssProvider::create();
    css->load_from_data(CSS);
    Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), css, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    static Panel *panel;
    Panel p;
    panel = &p;
    g_unix_signal_add(SIGUSR1, [](gpointer) -> gboolean {
        panel->toggle();
        return G_SOURCE_CONTINUE;
    }, nullptr);
    g_unix_signal_add(SIGUSR2, [](gpointer) -> gboolean {
        panel->ask_from_file();
        return G_SOURCE_CONTINUE;
    }, nullptr);
    auto quit = [](gpointer) -> gboolean {
        Gtk::Main::quit();
        return G_SOURCE_REMOVE;
    };
    g_unix_signal_add(SIGTERM, quit, nullptr);
    g_unix_signal_add(SIGINT, quit, nullptr);
    // advertise the pid only now that SIGUSR1/2 are handled: an early Mod+A used to hit the
    // default SIGUSR1 action (or find no daemon) and the press was lost
    std::ofstream(pid_path()) << getpid() << "\n";
    // presses that came in while starting up open the panel once (ignore stale ones from a past login)
    GStatBuf st;
    if (g_stat(open_request_path().c_str(), &st) == 0 && std::time(nullptr) - st.st_mtime < 120)
        Glib::signal_idle().connect_once([] { if (!panel_open) panel->toggle(); });
    unlink(open_request_path().c_str());
    Gtk::Main::run();

    write_status("offline", "");
    if (std::atoi(slurp(pid_path()).c_str()) == getpid())
        unlink(pid_path().c_str());
    return 0;
}
