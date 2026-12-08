// The desktop stats, drawn into the wallpaper by wallpaper.cpp (bottom-left of the first monitor):
// CPU (with per-core bars), memory + swap, temperature, network, disk and power, with two-minute
// history graphs. Same cyberpunk palette as the bar (config/waybar/styles/global.css). Reads /proc
// and /sys directly once a second (Stats::sample); Stats::animate runs every frame in between, so the
// graphs scroll and the numbers ease instead of jumping.
#pragma once

#include <gtkmm.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fstream>
#include <glob.h>
#include <sstream>
#include <unordered_map>
#include <string>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <vector>

static constexpr int W = 600, H = 760;          // size of the stats area
static constexpr int ASSIST_W = 600, ASSIST_H = 76; // the assistant's status (top right)
static constexpr int MARGIN = 24;               // from the screen's left and bottom edges
static constexpr int HISTORY = 120;             // samples per graph
static constexpr unsigned INTERVAL_MS = 1000;   // one sample a second, so the graphs cover two minutes
static constexpr unsigned FRAME_MS = 66;        // redraws in between (15 fps): scrolling and easing
static constexpr double EASE_SECONDS = 0.3;     // how quickly the numbers and bars follow a new sample
static constexpr double HOT = 75, CRITICAL = 90; // °C, the bar's warning/critical thresholds
static constexpr const char *FONT = "JetBrainsMono Nerd Font";
static constexpr const char *DISK = "/";
// how much it blends into the wallpaper: the whole widget's opacity, and the darkness behind it
static constexpr double OPACITY = 0.92, BACKING = 0.7;

// CPU package temperature, the same sensors the bar's temperature module uses (first that exists)
static const char *TEMP_PATHS[] = {
    "/sys/devices/pci0000:00/0000:00:18.3/hwmon/hwmon*/temp1_input", // AMD k10temp
    "/sys/devices/platform/coretemp.0/hwmon/hwmon*/temp1_input",     // Intel coretemp
};

struct Color {
    double r, g, b;
};
static constexpr Color CYAN{0, 0.941, 1}, PURPLE{0.725, 0.404, 1}, BLUE{0.239, 0.482, 1}, YELLOW{0.988, 0.933, 0.039},
    GREEN{0.020, 1, 0.631}, ORANGE{1, 0.549, 0.102}, TEXT{0.847, 0.863, 1}, DIM{0.420, 0.435, 0.604};

// ---- reading the system ----

static std::vector<std::string> glob_paths(const std::string &pattern) {
    std::vector<std::string> out;
    glob_t g;
    if (glob(pattern.c_str(), 0, nullptr, &g) == 0)
        for (size_t i = 0; i < g.gl_pathc; i++)
            out.emplace_back(g.gl_pathv[i]);
    globfree(&g);
    return out;
}

static double read_number(const std::string &path) {
    std::ifstream f(path);
    double v;
    return f >> v ? v : NAN;
}

static std::string read_line(const std::string &path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

struct Sample {
    double cpu = NAN, ghz = NAN;
    std::vector<double> cores;
    double load[3] = {NAN, NAN, NAN};
    int procs = 0;
    double uptime = NAN;
    double ram = NAN, ram_used = NAN, ram_total = NAN;
    double swap = NAN, swap_used = NAN, swap_total = NAN;
    double temp = NAN;
    std::string iface;
    double rx = NAN, tx = NAN; // bytes/s
    double disk = NAN, disk_used = NAN, disk_total = NAN;
    double battery = NAN, watts = NAN;
    std::string battery_status;
};

class Sampler {
public:
    Sample read() {
        Sample s;
        read_cpu(s);
        read_memory(s);
        read_network(s);

        std::ifstream loadavg("/proc/loadavg");
        std::string running;
        loadavg >> s.load[0] >> s.load[1] >> s.load[2] >> running;
        if (auto slash = running.find('/'); slash != std::string::npos)
            s.procs = std::atoi(running.c_str() + slash + 1);
        s.uptime = read_number("/proc/uptime");

        if (temp_path.empty())
            for (const char *pattern : TEMP_PATHS)
                if (auto found = glob_paths(pattern); !found.empty()) {
                    temp_path = found.front();
                    break;
                }
        if (!temp_path.empty())
            s.temp = read_number(temp_path) / 1000;

        struct statvfs fs;
        if (statvfs(DISK, &fs) == 0 && fs.f_blocks) {
            double total = double(fs.f_blocks) * fs.f_frsize, avail = double(fs.f_bavail) * fs.f_frsize,
                   used = total - double(fs.f_bfree) * fs.f_frsize;
            s.disk_total = total / (1 << 30);
            s.disk_used = used / (1 << 30);
            s.disk = 100 * used / (used + avail); // like df: reserved blocks don't count as free
        }

        if (auto bats = glob_paths("/sys/class/power_supply/BAT*"); !bats.empty()) {
            const std::string &b = bats.front();
            s.battery = read_number(b + "/capacity");
            s.battery_status = read_line(b + "/status");
            double uw = read_number(b + "/power_now");
            if (std::isnan(uw))
                uw = read_number(b + "/current_now") * read_number(b + "/voltage_now") / 1e6;
            s.watts = uw / 1e6;
        }
        return s;
    }

private:
    struct Times {
        unsigned long long idle = 0, total = 0;
    };
    std::vector<Times> prev_cpu;
    std::string temp_path;
    unsigned long long prev_rx = 0, prev_tx = 0;
    gint64 prev_net_time = 0;

    void read_cpu(Sample &s) {
        std::ifstream stat("/proc/stat");
        std::string line;
        std::vector<Times> now;
        std::vector<double> usage;
        while (std::getline(stat, line) && line.rfind("cpu", 0) == 0) {
            std::istringstream in(line);
            std::string label;
            unsigned long long v[8] = {};
            in >> label;
            for (auto &x : v)
                in >> x;
            Times t{v[3] + v[4], 0};
            for (auto x : v)
                t.total += x;
            size_t i = now.size();
            double u = NAN;
            if (i < prev_cpu.size() && t.total > prev_cpu[i].total)
                u = 100.0 * (1.0 - double(t.idle - prev_cpu[i].idle) / double(t.total - prev_cpu[i].total));
            now.push_back(t);
            usage.push_back(u);
        }
        prev_cpu = now;
        if (!usage.empty()) {
            s.cpu = usage[0];
            s.cores.assign(usage.begin() + 1, usage.end());
        }

        double khz = 0;
        int n = 0;
        for (auto &p : glob_paths("/sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq"))
            if (double f = read_number(p); !std::isnan(f)) {
                khz += f;
                n++;
            }
        if (n)
            s.ghz = khz / n / 1e6;
    }

    void read_memory(Sample &s) {
        // used = total - available, like the bar's memory module
        std::ifstream mem("/proc/meminfo");
        std::string key, rest;
        double value, total = NAN, avail = NAN, swap_total = NAN, swap_free = NAN;
        while (mem >> key >> value) {
            std::getline(mem, rest);
            if (key == "MemTotal:") total = value;
            else if (key == "MemAvailable:") avail = value;
            else if (key == "SwapTotal:") swap_total = value;
            else if (key == "SwapFree:") swap_free = value;
        }
        constexpr double GIB = 1048576; // kB
        if (!std::isnan(total) && !std::isnan(avail)) {
            s.ram_total = total / GIB;
            s.ram_used = (total - avail) / GIB;
            s.ram = 100 * s.ram_used / s.ram_total;
        }
        if (!std::isnan(swap_total) && !std::isnan(swap_free)) {
            s.swap_total = swap_total / GIB;
            s.swap_used = (swap_total - swap_free) / GIB;
            s.swap = swap_total > 0 ? 100 * s.swap_used / s.swap_total : 0;
        }
    }

    void read_network(Sample &s) {
        // the interface with the default route
        std::ifstream route("/proc/net/route");
        std::string line;
        std::getline(route, line); // header
        while (std::getline(route, line)) {
            std::istringstream in(line);
            std::string name, dest;
            in >> name >> dest;
            if (dest == "00000000") {
                s.iface = name;
                break;
            }
        }
        if (s.iface.empty())
            return;

        std::ifstream dev("/proc/net/dev");
        while (std::getline(dev, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            std::string name = line.substr(0, colon);
            name.erase(0, name.find_first_not_of(' '));
            if (name != s.iface)
                continue;
            std::istringstream in(line.substr(colon + 1));
            unsigned long long v[9] = {};
            for (auto &x : v)
                in >> x;
            gint64 t = g_get_monotonic_time();
            if (prev_net_time && v[0] >= prev_rx && v[8] >= prev_tx) {
                double dt = double(t - prev_net_time) / 1e6;
                s.rx = double(v[0] - prev_rx) / dt;
                s.tx = double(v[8] - prev_tx) / dt;
            }
            prev_rx = v[0];
            prev_tx = v[8];
            prev_net_time = t;
            return;
        }
    }
};

// ---- formatting ----

static std::string fmt(const char *f, double v) {
    if (std::isnan(v))
        return "--";
    char buf[64];
    std::snprintf(buf, sizeof buf, f, v);
    return buf;
}

static std::string rate(double bytes) {
    if (std::isnan(bytes))
        return "--";
    const char *units[] = {"B/s", "KiB/s", "MiB/s", "GiB/s"};
    int u = 0;
    while (bytes >= 1024 && u < 3) {
        bytes /= 1024;
        u++;
    }
    return fmt(u == 0 ? "%.0f " : bytes < 10 ? "%.1f " : "%.0f ", bytes) + units[u];
}

static std::string duration(double seconds) {
    if (std::isnan(seconds))
        return "--";
    long s = long(seconds), d = s / 86400, h = s % 86400 / 3600, m = s % 3600 / 60;
    char buf[32];
    if (d)
        std::snprintf(buf, sizeof buf, "%ldd %02ldh %02ldm", d, h, m);
    else
        std::snprintf(buf, sizeof buf, "%02ldh %02ldm", h, m);
    return buf;
}

static Color heat(double percent) { // per-core bars: cyan, then yellow, then orange
    return percent >= 90 ? ORANGE : percent >= 70 ? YELLOW : CYAN;
}

// ---- drawing ----

class Stats {
public:
    Stats() {
        struct utsname u;
        if (uname(&u) == 0)
            kernel = u.release;
        host = g_get_host_name();
        sample();
        shown = now;
    }

    // read the system (every INTERVAL_MS)
    void sample() {
        now = sampler.read();
        push(cpu_h, now.cpu);
        push(ram_h, now.ram);
        push(temp_h, now.temp);
        push(rx_h, now.rx);
        push(tx_h, now.tx);
        sampled_at = g_get_monotonic_time();
        frame++;
    }

    // move the shown values towards the latest sample (every FRAME_MS)
    void animate() {
        gint64 t = g_get_monotonic_time();
        double k = last_frame ? 1 - std::exp(-double(t - last_frame) / 1e6 / EASE_SECONDS) : 1;
        last_frame = t;
        Sample next = now; // strings and counts as they are; the numbers below eased
        for (auto [field, value] : {std::pair{&next.cpu, shown.cpu}, {&next.ram, shown.ram}, {&next.swap, shown.swap},
                                    {&next.temp, shown.temp}, {&next.rx, shown.rx}, {&next.tx, shown.tx},
                                    {&next.disk, shown.disk}, {&next.battery, shown.battery}})
            *field = ease(value, *field, k);
        for (size_t i = 0; i < next.cores.size(); i++)
            if (i < shown.cores.size())
                next.cores[i] = ease(shown.cores[i], next.cores[i], k);
        shown = next;

        double target = 1024; // network graph scale: the busiest moment on screen, at least 1 KiB/s
        for (auto *h : {&rx_h, &tx_h})
            for (double v : *h)
                if (!std::isnan(v))
                    target = std::max(target, v);
        peak = ease(peak, target, k);
    }

    // two layouts, switched with `wallpaper style graphs|gauges`; same header and footer
    enum class Style { Graphs, Gauges };
    Style style = Style::Gauges;
    // the desktop assistant's status (config/assistant writes it): ready, thinking, working, waiting (for
    // your OK), message (it started a conversation), error, offline
    std::string assistant_state = "offline", assistant_text;
    bool assistant_hidden = false; // while its panel is open on top of this spot
    void draw(const Cairo::RefPtr<Cairo::Context> &context);
    // the assistant's status, drawn on its own (top right of the desktop)
    void draw_assistant(const Cairo::RefPtr<Cairo::Context> &context);
    bool assistant_busy() const {
        return assistant_state == "thinking" || assistant_state == "working" || assistant_state == "waiting" ||
               assistant_state == "message";
    }

private:
    void assistant();
    void header();
    void footer(double y);
    void draw_graphs(); // history graphs, segmented bars
    void draw_gauges(); // radial gauges
    void gauge(double cx, double cy, double r, double thick, double percent, Color c, int segments, bool scale);
    // the gauges' tracks, scales and rings never change: drawn once into gauge_layer (pass 1), then each
    // frame draws only what moves on top of it (pass 2)
    int gauge_pass = 0;
    Cairo::RefPtr<Cairo::ImageSurface> gauge_layer;
    size_t gauge_layer_cores = 0;

private:
    Sampler sampler;
    Sample now, shown; // the latest sample, and what is drawn (easing towards it)
    std::deque<double> cpu_h, ram_h, temp_h, rx_h, tx_h;
    std::string kernel, host;
    unsigned frame = 0;
    gint64 sampled_at = 0, last_frame = 0;
    double peak = 1024;
    Cairo::RefPtr<Cairo::Context> cr; // only while drawing

    static double ease(double from, double to, double k) {
        if (std::isnan(from) || std::isnan(to))
            return to;
        return from + (to - from) * k;
    }

    // how far the graphs have scrolled towards the newest sample: 0 just after it, 1 a second later
    double phase() const {
        return std::clamp(double(g_get_monotonic_time() - sampled_at) / (INTERVAL_MS * 1000.0), 0.0, 1.0);
    }

    static void push(std::deque<double> &h, double v) {
        h.push_back(v);
        while (h.size() > HISTORY)
            h.pop_front();
    }

    void set(Color c, double a = 1) { cr->set_source_rgba(c.r, c.g, c.b, a); }

    void rect(double x, double y, double w, double h, Color c, double a = 1) {
        if (gauge_pass == 1)
            return;
        set(c, a);
        cr->rectangle(x, y, w, h);
        cr->fill();
    }

    // Text is laid out and drawn (with its glow) once into a small surface, then reused every frame
    // until that exact string, size and color is no longer drawn; this is most of the drawing work.
    struct Rendered {
        Cairo::RefPtr<Cairo::ImageSurface> surface;
        int width;
        unsigned used; // frame it was last drawn in
    };
    std::unordered_map<std::string, Rendered> text_cache;
    unsigned draw_count = 0;
    static constexpr int PAD = 3; // room for the glow

    template <typename Paint>
    int cached(const std::string &key, const std::string &s, int size, bool bold, double x, double y, int align,
               Paint paint) {
        auto it = text_cache.find(key);
        if (it == text_cache.end()) {
            double sx = 1, sy = 1;
            cairo_surface_get_device_scale(cr->get_target()->cobj(), &sx, &sy);
            auto measure = Pango::Layout::create(cr);
            measure->set_text(s);
            measure->set_font_description(
                Pango::FontDescription(std::string(FONT) + (bold ? " Bold " : " ") + std::to_string(size)));
            int w, h;
            measure->get_pixel_size(w, h);
            auto surface = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, int((w + 2 * PAD) * sx), int((h + 2 * PAD) * sy));
            cairo_surface_set_device_scale(surface->cobj(), sx, sy);
            auto c = Cairo::Context::create(surface);
            auto layout = Pango::Layout::create(c);
            layout->set_text(s);
            layout->set_font_description(measure->get_font_description());
            paint(c, layout);
            it = text_cache.emplace(key, Rendered{surface, w, 0}).first;
        }
        it->second.used = draw_count;
        if (align == RIGHT)
            x -= it->second.width;
        else if (align == CENTER)
            x -= it->second.width / 2.0;
        cr->set_source(it->second.surface, x - PAD, y - PAD);
        cr->paint();
        return it->second.width;
    }

    // returns the text's width
    static constexpr int LEFT = 0, RIGHT = 1, CENTER = 2;
    int text(const std::string &s, double x, double y, int size, Color c, bool bold = false, double glow = 0,
             int align = LEFT) {
        if (gauge_pass == 1)
            return 0;
        char key[96];
        std::snprintf(key, sizeof key, "%d|%d|%.3f|%.3f|%.3f|%.2f|", size, bold, c.r, c.g, c.b, glow);
        return cached(key + s, s, size, bold, x, y, align,
                      [&](const Cairo::RefPtr<Cairo::Context> &t, const Glib::RefPtr<Pango::Layout> &layout) {
                          if (glow > 0) { // a soft neon halo: the text smeared around itself, faintly
                              t->set_source_rgba(c.r, c.g, c.b, glow);
                              for (double dx = -2; dx <= 2; dx++)
                                  for (double dy = -2; dy <= 2; dy++)
                                      if (dx || dy) {
                                          t->move_to(PAD + dx, PAD + dy);
                                          layout->show_in_cairo_context(t);
                                      }
                          }
                          t->set_source_rgba(c.r, c.g, c.b, 1);
                          t->move_to(PAD, PAD);
                          layout->show_in_cairo_context(t);
                      });
    }

    // title with a chromatic-aberration fringe: purple to the left, cyan to the right; returns its width
    int glitch_text(const std::string &s, double x, double y, int size) {
        if (gauge_pass == 1)
            return 0;
        return cached("glitch|" + std::to_string(size) + "|" + s, s, size, true, x, y, LEFT,
                      [&](const Cairo::RefPtr<Cairo::Context> &t, const Glib::RefPtr<Pango::Layout> &layout) {
                          for (auto [dx, c] : {std::pair{-2.0, PURPLE}, std::pair{2.0, CYAN}}) {
                              t->set_source_rgba(c.r, c.g, c.b, 0.75);
                              t->move_to(PAD + dx, PAD);
                              layout->show_in_cairo_context(t);
                          }
                          t->set_source_rgba(TEXT.r, TEXT.g, TEXT.b, 1);
                          t->move_to(PAD, PAD);
                          layout->show_in_cairo_context(t);
                      });
    }

    // forget text that wasn't drawn this frame (old numbers), so the cache stays small
    void prune_text_cache() {
        for (auto it = text_cache.begin(); it != text_cache.end();)
            it = it->second.used == draw_count ? std::next(it) : text_cache.erase(it);
    }

    // "[01] CPU ───────────────╴▪" ; returns the y below it
    double section(double y, const char *num, const char *name, Color c, const std::string &right = "") {
        double x = 26;
        x += text(std::string("[") + num + "]", x, y, 8, c, true) + 8;
        x += text(name, x, y, 8, TEXT, true) + 10;
        double end = W - 26;
        if (!right.empty())
            end -= text(right, end, y, 8, DIM, false, 0, true) + 10;
        rect(x, y + 7, end - x - 12, 1, c, 0.25);
        rect(end - 6, y + 5, 6, 5, c, 0.8);
        return y + 22;
    }

    // L-shaped brackets on the four corners of a box
    void brackets(double x, double y, double w, double h, Color c, double len = 8) {
        set(c, 0.7);
        cr->set_line_width(1.5);
        for (auto [cx, cy, sx, sy] : {std::tuple{x, y, 1, 1}, std::tuple{x + w, y, -1, 1}, std::tuple{x, y + h, 1, -1},
                                      std::tuple{x + w, y + h, -1, -1}}) {
            cr->move_to(cx + sx * len, cy);
            cr->line_to(cx, cy);
            cr->line_to(cx, cy + sy * len);
        }
        cr->stroke();
    }

    void grid(double x, double y, double w, double h, Color c) {
        set(DIM, 0.12);
        cr->set_line_width(1);
        for (int i = 1; i < 4; i++) {
            cr->move_to(x, std::round(y + h * i / 4) + 0.5);
            cr->line_to(x + w, std::round(y + h * i / 4) + 0.5);
        }
        for (int i = 1; i < 8; i++) {
            cr->move_to(std::round(x + w * i / 8) + 0.5, y);
            cr->line_to(std::round(x + w * i / 8) + 0.5, y + h);
        }
        cr->stroke();
        brackets(x, y, w, h, c);
    }

    // one history line: filled area fading downwards, a glowing line, a dot on the newest value
    void series(const std::deque<double> &hist, double lo, double hi, double x, double y, double w, double h, Color c,
                bool fill = true) {
        // the newest sample starts one step past the right edge and scrolls in over a second, so the
        // line moves steadily instead of jumping once a second; drawn clipped to the graph
        double step = w / (HISTORY - 2), p = phase(), right = x + w;
        auto ypos = [&](double v) { return y + h * (1 - std::clamp((v - lo) / (hi - lo), 0.0, 1.0)); };
        std::vector<std::pair<double, double>> pts;
        size_t n = hist.size();
        for (size_t i = 0; i < n; i++) {
            if (std::isnan(hist[i]))
                continue;
            pts.emplace_back(right - double(n - 1 - i) * step + (1 - p) * step, ypos(hist[i]));
        }
        if (pts.size() < 2)
            return;
        cr->save();
        cr->rectangle(x, y - 6, w + 6, h + 12);
        cr->clip();
        if (fill) {
            auto grad = Cairo::LinearGradient::create(0, y, 0, y + h);
            grad->add_color_stop_rgba(0, c.r, c.g, c.b, 0.35);
            grad->add_color_stop_rgba(1, c.r, c.g, c.b, 0);
            cr->move_to(pts.front().first, y + h);
            for (auto [px, py] : pts)
                cr->line_to(px, py);
            cr->line_to(pts.back().first, y + h);
            cr->close_path();
            cr->set_source(grad);
            cr->fill();
        }
        cr->set_line_join(Cairo::LINE_JOIN_ROUND);
        for (auto [width, alpha] : {std::pair{6.0, 0.12}, std::pair{1.6, 1.0}}) { // glow, then the line
            cr->move_to(pts.front().first, pts.front().second);
            for (auto [px, py] : pts)
                cr->line_to(px, py);
            set(c, alpha);
            cr->set_line_width(width);
            cr->stroke();
        }
        // the dot rides the line at the right edge
        auto [x1, y1] = pts[pts.size() - 2];
        auto [x2, y2] = pts.back();
        double ly = x2 > x1 ? y1 + (y2 - y1) * std::clamp((right - x1) / (x2 - x1), 0.0, 1.0) : y2;
        set(c, 0.25);
        cr->arc(right, ly, 5, 0, 2 * M_PI);
        cr->fill();
        set(c);
        cr->arc(right, ly, 2.5, 0, 2 * M_PI);
        cr->fill();
        cr->restore();
    }

    // horizontal bar made of blocks; the lit ones glow
    void hbar(double x, double y, double w, double h, double percent, Color c) {
        constexpr double BLOCK = 6, GAP = 2;
        int n = int((w + GAP) / (BLOCK + GAP));
        int lit = std::isnan(percent) ? 0 : int(std::round(std::clamp(percent, 0.0, 100.0) / 100 * n));
        for (int i = 0; i < n; i++) {
            double bx = x + i * (BLOCK + GAP);
            if (i < lit) {
                rect(bx - 1, y - 1, BLOCK + 2, h + 2, c, 0.15);
                rect(bx, y, BLOCK, h, c, i == lit - 1 ? 1 : 0.85);
            } else {
                rect(bx, y, BLOCK, h, c, 0.1);
            }
        }
    }

    // one vertical block bar per core
    void core_bars(double x, double y, double w, double h) {
        size_t n = shown.cores.size();
        if (!n)
            return;
        double col = w / n, bw = std::max(2.0, col - 3);
        constexpr double SEG = 3, GAP = 1;
        int segs = int((h + GAP) / (SEG + GAP));
        for (size_t i = 0; i < n; i++) {
            double u = std::isnan(shown.cores[i]) ? 0 : shown.cores[i];
            int lit = int(std::ceil(u / 100 * segs));
            double bx = x + i * col;
            for (int s = 0; s < segs; s++) {
                double sy = y + h - (s + 1) * (SEG + GAP) + GAP;
                double level = 100.0 * (s + 1) / segs;
                rect(bx, sy, bw, SEG, s < lit ? heat(level) : DIM, s < lit ? 0.9 : 0.12);
            }
        }
        text(fmt("%.0f", double(n)) + " THREADS", x + w, y + h + 4, 7, DIM, false, 0, true);
    }

    // a fake barcode from the hostname, for decoration, ending at x_right
    void barcode(double x_right, double y, double width, double h) {
        unsigned hash = 2166136261u;
        for (char ch : host)
            hash = (hash ^ (unsigned char)ch) * 16777619u;
        for (double bx = x_right - width;;) {
            hash = hash * 1103515245u + 12345u;
            double bw = 1 + (hash >> 16) % 3;
            if (bx + bw > x_right)
                break;
            if ((hash >> 20) & 1)
                rect(bx, y, bw, h, DIM, 0.6);
            bx += bw + 1;
        }
    }

    // no box: the stats sit straight on the wallpaper, like the bar. Only a soft dark haze behind them,
    // an ellipse that fades to nothing well inside the window, so there is no edge anywhere; it keeps
    // the text legible on bright wallpapers.
    // rendered once, then reused
    Cairo::RefPtr<Cairo::ImageSurface> haze_surface;
    void haze() {
        if (!haze_surface) {
            double sx = 1, sy = 1;
            cairo_surface_get_device_scale(cr->get_target()->cobj(), &sx, &sy);
            haze_surface = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, int(W * sx), int(H * sy));
            cairo_surface_set_device_scale(haze_surface->cobj(), sx, sy);
            // soft backing: a superellipse (|u|^N + |v|^N = 1 touches the edge midpoints), full BACKING
            // inside r < INNER, easing to 0 at r = 1, so every contour of the fade is rounded, not boxy
            const double N = 3.0, INNER = 0.5;
            int pw = haze_surface->get_width(), ph = haze_surface->get_height();
            int stride = haze_surface->get_stride();
            unsigned char *data = haze_surface->get_data();
            for (int y = 0; y < ph; y++)
                for (int x = 0; x < pw; x++) {
                    double u = std::abs((x + 0.5) / sx / (W / 2.0) - 1), v = std::abs((y + 0.5) / sy / (H / 2.0) - 1);
                    double r = std::pow(std::pow(u, N) + std::pow(v, N), 1 / N);
                    double t = std::clamp((1 - r) / (1 - INNER), 0.0, 1.0);
                    t = t * t * (3 - 2 * t); // smoothstep
                    reinterpret_cast<uint32_t *>(data + y * stride)[x] = uint32_t(BACKING * t * 255 + 0.5) << 24;
                }
            haze_surface->mark_dirty();
        }
        cr->set_source(haze_surface, 0, 0);
        cr->paint();
    }

};

inline void Stats::draw(const Cairo::RefPtr<Cairo::Context> &context) {
    cr = context;
    draw_count++;
    cr->push_group(); // everything is drawn, then laid onto the wallpaper at OPACITY
    haze();
    header();
    if (style == Style::Gauges) {
        if (!gauge_layer || gauge_layer_cores != shown.cores.size()) {
            double sx = 1, sy = 1;
            cairo_surface_get_device_scale(cr->get_target()->cobj(), &sx, &sy);
            gauge_layer = Cairo::ImageSurface::create(Cairo::FORMAT_ARGB32, int(W * sx), int(H * sy));
            cairo_surface_set_device_scale(gauge_layer->cobj(), sx, sy);
            auto frame_cr = cr;
            cr = Cairo::Context::create(gauge_layer);
            gauge_pass = 1;
            draw_gauges();
            cr = frame_cr;
            gauge_layer_cores = shown.cores.size();
        }
        cr->set_source(gauge_layer, 0, 0);
        cr->paint();
        gauge_pass = 2;
        draw_gauges();
        gauge_pass = 0;
    } else
        draw_graphs();
    cr->pop_group_to_source();
    cr->paint_with_alpha(OPACITY);
    prune_text_cache();
    cr.clear();
}

inline void Stats::header() {
    const double L = 26, R = W - 26;
    // ---- header ----
    int title_w = glitch_text("SYS//MONITOR", L, 22, 17);
    bool blink = frame % 2;
    rect(L + title_w + 8, 26, 9, 18, CYAN, blink ? 0.9 : 0.15); // cursor
    text(host, R, 20, 9, CYAN, true, 0, true);
    text("LINUX " + kernel, R, 36, 7, DIM, false, 0, true);
    text("NODE ONLINE  ·  UP " + duration(shown.uptime), L, 50, 7, GREEN);
    rect(L, 68, R - L, 1, CYAN, 0.35);
    for (int i = 0; i <= 24; i++) // ruler ticks
        rect(L + (R - L) * i / 24, 69, 1, i % 4 ? 3 : 6, CYAN, 0.35);
}

inline void Stats::footer(double y) {
    const double L = 26, R = W - 26;
    rect(L, y, R - L, 1, CYAN, 0.25);
    char clock[16];
    std::time_t t = std::time(nullptr);
    std::strftime(clock, sizeof clock, "%H:%M:%S", std::localtime(&t));
    text(clock, L, y + 8, 10, CYAN, true, 0.04);
    text("// NEON.SYS v2.077", L + 90, y + 10, 7, DIM);
    barcode(R, y + 9, 120, 14);
}

inline void Stats::draw_graphs() {
    const double L = 26, R = W - 26, GX = 230, GW = R - GX; // left column, graph column
    double y = 86;

    // ---- CPU ----
    y = section(y, "01", "CPU", CYAN, fmt("%.2f GHz", shown.ghz));
    text(fmt("%.0f", shown.cpu), L, y, 34, CYAN, true, 0.05);
    text("%", L + 4 + text(fmt("%.0f", shown.cpu), L, y, 34, CYAN, true), y + 22, 12, CYAN, true);
    text("LOAD " + fmt("%.2f", shown.load[0]) + " " + fmt("%.2f", shown.load[1]) + " " + fmt("%.2f", shown.load[2]), L, y + 52, 7,
         DIM);
    text(fmt("%.0f", double(shown.procs)) + " PROCS", L, y + 66, 7, DIM);
    grid(GX, y + 2, GW, 76, CYAN);
    series(cpu_h, 0, 100, GX, y + 2, GW, 76, CYAN);
    y += 90;
    core_bars(L, y, R - L, 30);
    y += 56;

    // ---- memory ----
    y = section(y, "02", "MEMORY", PURPLE, fmt("%.1f", shown.ram_total) + " GiB");
    text(fmt("%.0f", shown.ram), L, y, 30, PURPLE, true, 0.05);
    text("%", L + 4 + text(fmt("%.0f", shown.ram), L, y, 30, PURPLE, true), y + 18, 11, PURPLE, true);
    text("RAM " + fmt("%.1f", shown.ram_used) + " / " + fmt("%.1f GiB", shown.ram_total), L, y + 44, 7, DIM);
    grid(GX, y + 2, GW, 56, PURPLE);
    series(ram_h, 0, 100, GX, y + 2, GW, 56, PURPLE);
    y += 68;
    text("RAM", L, y - 2, 7, DIM, true);
    hbar(L + 40, y, R - L - 40, 7, shown.ram, PURPLE);
    y += 14;
    text("SWP", L, y - 2, 7, DIM, true);
    hbar(L + 40, y, R - L - 40, 7, shown.swap, BLUE);
    text(fmt("%.1f", shown.swap_used) + " / " + fmt("%.1f GiB", shown.swap_total), R, y + 10, 7, DIM, false, 0, true);
    y += 36;

    // ---- thermal ----
    Color tc = shown.temp >= HOT ? ORANGE : YELLOW;
    std::string state = shown.temp >= CRITICAL ? "CRITICAL" : shown.temp >= HOT ? "HOT" : "NOMINAL";
    y = section(y, "03", "THERMAL", tc, state);
    text(fmt("%.0f", shown.temp), L, y, 30, tc, true, 0.05);
    text("°C", L + 4 + text(fmt("%.0f", shown.temp), L, y, 30, tc, true), y + 18, 11, tc, true);
    text("CPU PACKAGE", L, y + 44, 7, DIM);
    grid(GX, y + 2, GW, 56, tc);
    // warning line at HOT
    double hy = y + 2 + 56 * (1 - (HOT - 30) / 70);
    rect(GX, hy, GW, 1, ORANGE, 0.35);
    series(temp_h, 30, 100, GX, y + 2, GW, 56, tc);
    y += 76;

    // ---- network ----
    y = section(y, "04", "NETWORK", GREEN, shown.iface.empty() ? "OFFLINE" : shown.iface);
    text("↓", L, y, 12, GREEN, true);
    text(rate(shown.rx), L + 18, y + 1, 12, GREEN, true, 0.04);
    text("↑", L, y + 24, 12, BLUE, true);
    text(rate(shown.tx), L + 18, y + 25, 12, BLUE, true, 0.04);
    text("PEAK " + rate(peak), L, y + 48, 7, DIM);
    grid(GX, y + 2, GW, 56, GREEN);
    series(rx_h, 0, peak, GX, y + 2, GW, 56, GREEN);
    series(tx_h, 0, peak, GX, y + 2, GW, 56, BLUE, false);
    y += 76;

    // ---- storage / power, side by side ----
    double mid = (L + R) / 2;
    y = section(y, "05", "STORAGE / POWER", YELLOW);
    text(std::string("DISK ") + DISK, L, y, 7, DIM, true);
    text(fmt("%.0f%%", shown.disk), mid - 14, y - 2, 9, YELLOW, true, 0, true);
    hbar(L, y + 14, mid - L - 14, 8, shown.disk, YELLOW);
    text(fmt("%.0f", shown.disk_used) + " / " + fmt("%.0f GiB", shown.disk_total), L, y + 28, 7, DIM);

    double px = mid + 14;
    if (std::isnan(shown.battery)) {
        text("POWER", px, y, 7, DIM, true);
        text("AC", R, y - 2, 9, GREEN, true, 0, true);
    } else {
        bool charging = shown.battery_status == "Charging" || shown.battery_status == "Full";
        Color bc = charging ? GREEN : shown.battery <= 15 ? ORANGE : shown.battery <= 30 ? YELLOW : GREEN;
        std::string status = shown.battery_status;
        std::transform(status.begin(), status.end(), status.begin(), ::toupper);
        text("BATTERY  " + status, px, y, 7, DIM, true);
        text(fmt("%.0f%%", shown.battery), R, y - 2, 9, bc, true, 0, true);
        hbar(px, y + 14, R - px, 8, shown.battery, bc);
        if (!std::isnan(shown.watts) && shown.watts > 0.05)
            text(fmt("%.1f W", shown.watts), px, y + 28, 7, DIM);
    }
    y += 50;
    footer(y);
}

// a segmented arc gauge, 270° and open at the bottom, `percent` of it lit; with `scale`, tick marks
// outside, a marker riding the value and a thin inner ring
inline void Stats::gauge(double cx, double cy, double r, double thick, double percent, Color c, int segments,
                         bool scale) {
    const double start = 0.75 * M_PI, sweep = 1.5 * M_PI; // from bottom-left, clockwise
    double frac = std::isnan(percent) ? 0 : std::clamp(percent / 100, 0.0, 1.0);
    double seg = sweep / segments, gap = std::min(seg * 0.3, 0.035);
    int lit = int(std::round(frac * segments));
    cr->set_line_cap(Cairo::LINE_CAP_BUTT);
    bool fixed = gauge_pass != 2, moving = gauge_pass != 1;

    if (moving && scale && frac > 0) { // glow under the lit part (not on the small ones: too faint to see)
        set(c, 0.12);
        cr->set_line_width(thick + 8);
        cr->arc(cx, cy, r, start, start + sweep * frac);
        cr->stroke();
    }
    cr->set_line_width(thick);
    for (int pass = 0; pass < 3; pass++) { // the unlit track, lit, then the leading segment brightest
        if (pass == 0 ? !fixed : !moving)
            continue;
        for (int i = 0; i < segments; i++) {
            // the cached track has every segment; lit ones are drawn over it
            int kind = pass == 0 && gauge_pass == 1 ? 0 : i >= lit ? 0 : i == lit - 1 ? 2 : 1;
            if (kind != pass)
                continue;
            cr->arc(cx, cy, r, start + i * seg + gap / 2, start + (i + 1) * seg - gap / 2);
            cr->begin_new_sub_path();
        }
        set(pass == 0 ? DIM : c, pass == 0 ? 0.14 : pass == 1 ? 0.8 : 1);
        cr->stroke();
    }
    if (!scale)
        return;

    double outer = r + thick / 2 + 4, inner = r - thick / 2 - 7, a = start + sweep * frac;
    if (fixed) {
    for (int i = 0; i <= 20; i++) {
        double a = start + sweep * i / 20, len = i % 5 ? 3 : 7;
        cr->move_to(cx + outer * std::cos(a), cy + outer * std::sin(a));
        cr->line_to(cx + (outer + len) * std::cos(a), cy + (outer + len) * std::sin(a));
    }
    set(c, 0.45);
    cr->set_line_width(1.2);
    cr->stroke();
    set(c, 0.18);
    cr->set_line_width(1);
    cr->arc(cx, cy, inner - 4, start, start + sweep);
    cr->stroke();
    }
    if (!moving)
        return;
    // marker: a small triangle pointing at the lit edge
    cr->move_to(cx + inner * std::cos(a), cy + inner * std::sin(a));
    cr->line_to(cx + (inner - 8) * std::cos(a - 0.07), cy + (inner - 8) * std::sin(a - 0.07));
    cr->line_to(cx + (inner - 8) * std::cos(a + 0.07), cy + (inner - 8) * std::sin(a + 0.07));
    cr->close_path();
    set(c);
    cr->fill();
}

inline void Stats::draw_gauges() {
    const double L = 26, R = W - 26;
    double y = 86;

    // ---- three big gauges ----
    y = section(y, "01", "CORE SYSTEMS", CYAN, fmt("%.2f GHz", shown.ghz));
    Color tc = shown.temp >= HOT ? ORANGE : YELLOW;
    std::string state = shown.temp >= CRITICAL ? "CRITICAL" : shown.temp >= HOT ? "HOT" : "NOMINAL";
    struct Big {
        const char *label;
        double percent;
        std::string number, unit, sub;
        Color c;
    } bigs[] = {
        {"CPU", shown.cpu, fmt("%.0f", shown.cpu), "%",
         "LOAD " + fmt("%.2f", shown.load[0]) + " · " + fmt("%.0f", double(shown.procs)) + " PROCS", CYAN},
        {"MEMORY", shown.ram, fmt("%.0f", shown.ram), "%", fmt("%.1f", shown.ram_used) + " / " + fmt("%.1f GiB", shown.ram_total),
         PURPLE},
        {"THERMAL", std::isnan(shown.temp) ? NAN : (shown.temp - 30) / 70 * 100, fmt("%.0f", shown.temp), "°C", state, tc},
    };
    const double big_r = 78, cy = y + 104;
    for (int i = 0; i < 3; i++) {
        const Big &b = bigs[i];
        double cx = L + (R - L) * (i + 0.5) / 3;
        gauge(cx, cy, big_r, 11, b.percent, b.c, 40, true);
        int w = text(b.number, cx - 6, cy - 30, 26, b.c, true, 0.05, CENTER);
        text(b.unit, cx - 6 + w / 2.0 + 3, cy - 14, 10, b.c, true);
        text(b.label, cx, cy + 14, 8, TEXT, true, 0, CENTER);
        text(b.sub, cx, cy + big_r + 6, 7, DIM, false, 0, CENTER);
    }
    if (!std::isnan(shown.swap_total) && shown.swap_total > 0)
        text("SWAP " + fmt("%.1f", shown.swap_used) + " / " + fmt("%.1f GiB", shown.swap_total), L + (R - L) / 2,
             cy + big_r + 20, 7, DIM, false, 0, CENTER);
    y = cy + big_r + 42;

    // ---- a small gauge per thread ----
    y = section(y, "02", "THREADS", CYAN, fmt("%.0f", double(shown.cores.size())) + " LOGICAL");
    const int per_row = 8;
    const double small_r = 22, col = (R - L) / per_row, row_h = 66;
    for (size_t i = 0; i < shown.cores.size(); i++) {
        double cx = L + col * (i % per_row + 0.5), ccy = y + 28 + row_h * (i / per_row);
        double u = std::isnan(shown.cores[i]) ? 0 : shown.cores[i];
        gauge(cx, ccy, small_r, 5, u, heat(u), 14, false);
        text(fmt("%.0f", u), cx, ccy - 7, 8, heat(u), true, 0, CENTER);
        char label[24];
        std::snprintf(label, sizeof label, "C%02zu", i);
        text(label, cx, ccy + 14, 6, DIM, false, 0, CENTER);
    }
    size_t rows = (shown.cores.size() + per_row - 1) / per_row;
    y += 28 + row_h * rows - 14;

    // ---- network, disk, power ----
    y = section(y, "03", "LINK / STORAGE / POWER", GREEN, shown.iface.empty() ? "OFFLINE" : shown.iface);
    bool has_battery = !std::isnan(shown.battery);
    bool charging = shown.battery_status == "Charging" || shown.battery_status == "Full";
    Color bc = !has_battery || charging ? GREEN : shown.battery <= 15 ? ORANGE : shown.battery <= 30 ? YELLOW : GREEN;
    std::string bat_status = has_battery ? shown.battery_status : "AC";
    std::transform(bat_status.begin(), bat_status.end(), bat_status.begin(), ::toupper);
    struct Small {
        const char *label;
        double percent;
        std::string value, sub;
        Color c;
    } smalls[] = {
        {"↓ DOWN", std::isnan(shown.rx) ? NAN : shown.rx / peak * 100, rate(shown.rx), "PEAK " + rate(peak), GREEN},
        {"↑ UP", std::isnan(shown.tx) ? NAN : shown.tx / peak * 100, rate(shown.tx), "", BLUE},
        {"DISK /", shown.disk, fmt("%.0f%%", shown.disk), fmt("%.0f", shown.disk_used) + " / " + fmt("%.0f GiB", shown.disk_total),
         YELLOW},
        {"BATTERY", has_battery ? shown.battery : 100, has_battery ? fmt("%.0f%%", shown.battery) : "AC",
         bat_status + (!std::isnan(shown.watts) && shown.watts > 0.05 ? " · " + fmt("%.1f W", shown.watts) : ""), bc},
    };
    const double mid_r = 44, mcy = y + 54;
    for (int i = 0; i < 4; i++) {
        const Small &m = smalls[i];
        double cx = L + (R - L) * (i + 0.5) / 4;
        gauge(cx, mcy, mid_r, 8, m.percent, m.c, 24, true);
        text(m.value, cx, mcy - 9, 9, m.c, true, 0.04, CENTER);
        text(m.label, cx, mcy + 10, 7, TEXT, true, 0, CENTER);
        if (!m.sub.empty())
            text(m.sub, cx, mcy + mid_r + 8, 6, DIM, false, 0, CENTER);
    }
    y = mcy + mid_r + 30;

    footer(y);
}

// the assistant's line, above the stats: name, state (a pulsing dot while it works), the hotkey, and
// the start of its last answer
inline void Stats::draw_assistant(const Cairo::RefPtr<Cairo::Context> &context) {
    if (assistant_hidden)
        return;
    cr = context;
    draw_count++;
    cr->push_group();
    assistant();
    cr->pop_group_to_source();
    cr->paint_with_alpha(OPACITY);
    prune_text_cache();
    cr.clear();
}

inline void Stats::assistant() {
    const double L = 8, R = ASSIST_W - 8;
    const std::string &st = assistant_state;
    bool waiting = st == "waiting", message = st == "message", busy = assistant_busy();
    Color c = waiting ? YELLOW : message ? CYAN : busy ? PURPLE : st == "error" ? ORANGE : st == "offline" ? DIM : GREEN;
    int tw = glitch_text("CAPRI", L, 14, 13);
    double pulse = busy ? 0.35 + 0.65 * (0.5 + 0.5 * std::sin(g_get_monotonic_time() / 1e6 * 5)) : 1;
    double dx = L + tw + 16;
    set(c, 0.25 * pulse);
    cr->arc(dx, 25, 7, 0, 2 * M_PI);
    cr->fill();
    set(c, pulse);
    cr->arc(dx, 25, 3.5, 0, 2 * M_PI);
    cr->fill();
    std::string upper = waiting ? "NEEDS YOU" : message ? "NEW MESSAGE" : st;
    std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
    text(upper, dx + 14, 19, 8, c, true);
    text("MOD+A", R, 19, 8, DIM, true, 0, RIGHT);

    // up to two lines of its last words, wrapped by character count (the font is monospace)
    std::string body = assistant_text.empty() ? (st == "offline" ? "not running" : "ask me anything · mod+a")
                                              : assistant_text;
    const long per_line = 78;
    std::vector<std::string> lines;
    const char *p = body.c_str();
    while (*p && lines.size() < 2) {
        long n = g_utf8_strlen(p, -1);
        if (n <= per_line) {
            lines.emplace_back(p);
            break;
        }
        const char *end = g_utf8_offset_to_pointer(p, per_line);
        const char *cut = end;
        for (const char *q = end; q > p; q = g_utf8_prev_char(q))
            if (*q == ' ') {
                cut = q;
                break;
            }
        if (cut == p)
            cut = end;
        lines.emplace_back(p, cut);
        p = *cut == ' ' ? cut + 1 : cut;
        if (lines.size() == 2 && *p)
            lines.back() += "…";
    }
    for (size_t i = 0; i < lines.size(); i++)
        text((i == 0 ? "» " : "  ") + lines[i], L, 40 + i * 14, 8, waiting ? YELLOW : message ? CYAN : busy ? PURPLE : TEXT, false);
    rect(L, ASSIST_H - 6, R - L, 1, PURPLE, 0.3);
}
