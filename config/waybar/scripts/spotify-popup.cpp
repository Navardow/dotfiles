// Spotify dropdown for waybar: album art, title/artist, seek bar and prev / play-pause / next.
// Run once at startup; `spotify-popup toggle` opens/closes it (waybar mpris on-click).

#include "popup.hpp"

#include <curl/curl.h>
#include <playerctl/playerctl.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

static constexpr const char *PLAYER = "spotify";
static constexpr int ART_SIZE = 64;

static std::string fmt_time(gint64 us) {
    long s = long(us / 1000000);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%ld:%02ld", s / 60, s % 60);
    return buf;
}

// takes ownership of a g_malloc'd string
static std::string take(gchar *s) {
    std::string out = s ? s : "";
    g_free(s);
    return out;
}

static std::string metadata(PlayerctlPlayer *p, const char *key) {
    if (!p)
        return {};
    GError *err = nullptr;
    std::string value = take(playerctl_player_print_metadata_prop(p, key, &err));
    g_clear_error(&err);
    return value;
}

static size_t append(char *data, size_t size, size_t n, void *out) {
    static_cast<std::string *>(out)->append(data, size * n);
    return size * n;
}

class SpotifyPopup : public Popup {
public:
    SpotifyPopup() : Popup(std::nullopt, Gtk::ORIENTATION_VERTICAL) { // centered under the bar
        card.set_size_request(320, -1);

        for (auto *l : {&title, &artist}) {
            l->set_xalign(0);
            l->set_max_width_chars(26);
            l->set_ellipsize(Pango::ELLIPSIZE_END);
        }
        artist.get_style_context()->add_class("dim");
        text.set_valign(Gtk::ALIGN_CENTER);
        text.pack_start(title, false, false);
        text.pack_start(artist, false, false);
        top.pack_start(art, false, false);
        top.pack_start(text, true, true);

        position.set_width_chars(5);
        position.set_xalign(0);
        length.set_width_chars(5);
        length.set_xalign(1);
        position.get_style_context()->add_class("dim");
        length.get_style_context()->add_class("dim");
        seek.set_draw_value(false);
        // change-value only fires for user drags/clicks, not for tick()'s set_value
        seek.signal_change_value().connect([this](Gtk::ScrollType, double value) {
            if (player)
                call(playerctl_player_set_position, gint64(value * 1000000));
            return false;
        });
        seek_row.pack_start(position, false, false);
        seek_row.pack_start(seek, true, true);
        seek_row.pack_start(length, false, false);

        prev_label.set_markup(icon("skip_previous", 16));
        next_label.set_markup(icon("skip_next", 16));
        prev.add(prev_label);
        play.add(play_label);
        next.add(next_label);
        prev.signal_clicked().connect([this] { call(playerctl_player_previous); });
        play.signal_clicked().connect([this] { call(playerctl_player_play_pause); });
        next.signal_clicked().connect([this] { call(playerctl_player_next); });
        controls.set_halign(Gtk::ALIGN_CENTER);
        for (auto *b : {&prev, &play, &next})
            controls.pack_start(*b, false, false);

        card.pack_start(top, false, false);
        card.pack_start(seek_row, false, false);
        card.pack_start(controls, false, false);

        GError *err = nullptr;
        manager = playerctl_player_manager_new(&err);
        g_clear_error(&err);
        if (manager) {
            auto reattach = +[](PlayerctlPlayerManager *, PlayerctlPlayerName *, gpointer self) {
                static_cast<SpotifyPopup *>(self)->attach();
            };
            g_signal_connect(manager, "name-appeared", G_CALLBACK(reattach), this);
            g_signal_connect(manager, "name-vanished", G_CALLBACK(reattach), this);
        }
        attach();
        Glib::signal_timeout().connect([this] { tick(); return true; }, 1000);
    }

    void show(unsigned hide_after_ms) override {
        attach(); // also updates the position, so nothing stale flashes up
        Popup::show(hide_after_ms);
    }

private:
    Gtk::Image art;
    Gtk::Label title, artist, position, length, prev_label, play_label, next_label;
    Gtk::Box text{Gtk::ORIENTATION_VERTICAL, 2}, top{Gtk::ORIENTATION_HORIZONTAL, 12},
        seek_row{Gtk::ORIENTATION_HORIZONTAL, 8}, controls{Gtk::ORIENTATION_HORIZONTAL, 28};
    Gtk::Scale seek{Gtk::Adjustment::create(0, 0, 1, 1, 10), Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Button prev, play, next;

    PlayerctlPlayerManager *manager = nullptr;
    PlayerctlPlayer *player = nullptr;
    std::vector<gulong> handlers;
    std::string art_url;

    template <typename F, typename... A> void call(F f, A... args) {
        if (!player)
            return;
        GError *err = nullptr;
        f(player, args..., &err);
        g_clear_error(&err);
    }

    // (Re)connect to Spotify's current player. Spotify's player object can go stale (it then
    // reports no title, e.g. after toggling "show video"), so this also runs on every open.
    void attach() {
        if (player) {
            for (gulong h : handlers)
                g_signal_handler_disconnect(player, h);
            g_object_unref(player);
            player = nullptr;
        }
        handlers.clear();

        if (manager) {
            GList *names = nullptr;
            g_object_get(manager, "player-names", &names, nullptr);
            for (GList *l = names; l; l = l->next) {
                auto *name = static_cast<PlayerctlPlayerName *>(l->data);
                if (g_strcmp0(name->name, PLAYER) == 0) {
                    GError *err = nullptr;
                    player = playerctl_player_new_from_name(name, &err);
                    g_clear_error(&err);
                    break;
                }
            }
        }
        if (player) {
            auto changed = +[](PlayerctlPlayer *, gpointer, gpointer self) { static_cast<SpotifyPopup *>(self)->refresh(); };
            handlers.push_back(g_signal_connect(player, "metadata", G_CALLBACK(changed), this));
            handlers.push_back(g_signal_connect(player, "playback-status", G_CALLBACK(changed), this));
        }
        refresh();
    }

    void refresh() {
        if (player) {
            GError *err = nullptr;
            std::string t = take(playerctl_player_get_title(player, &err));
            g_clear_error(&err);
            std::string a = take(playerctl_player_get_artist(player, &err));
            g_clear_error(&err);
            title.set_text(t.empty() ? "Nothing playing" : t);
            artist.set_text(a);
        } else {
            title.set_text("Spotify isn't running");
            artist.set_text("");
        }
        gint64 len = std::atoll(metadata(player, "mpris:length").c_str());
        seek.set_range(0, std::max(double(len) / 1000000, 1.0));
        length.set_text(fmt_time(len));

        PlayerctlPlaybackStatus status = PLAYERCTL_PLAYBACK_STATUS_STOPPED;
        if (player)
            g_object_get(player, "playback-status", &status, nullptr);
        play_label.set_markup(icon(status == PLAYERCTL_PLAYBACK_STATUS_PLAYING ? "pause" : "play_arrow", 18));
        load_art(metadata(player, "mpris:artUrl"));
        tick();
    }

    void tick() {
        gint64 pos = 0;
        if (player) {
            GError *err = nullptr;
            pos = playerctl_player_get_position(player, &err);
            if (err)
                pos = 0;
            g_clear_error(&err);
        }
        seek.set_value(double(pos) / 1000000);
        position.set_text(fmt_time(pos));
    }

    struct Download {
        SpotifyPopup *self;
        std::string url, data;
        bool ok;
    };

    void load_art(const std::string &url) {
        if (url == art_url)
            return;
        art_url = url;
        art.clear(); // don't keep the previous track's art if this one fails to load
        if (url.empty())
            return;

        std::thread([d = new Download{this, url, {}, false}] {
            if (CURL *curl = curl_easy_init()) {
                curl_easy_setopt(curl, CURLOPT_URL, d->url.c_str());
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &d->data);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
                d->ok = curl_easy_perform(curl) == CURLE_OK;
                curl_easy_cleanup(curl);
            }
            // back on the main thread (g_idle_add is safe to call from any thread)
            g_idle_add([](gpointer p) -> gboolean {
                auto *d = static_cast<Download *>(p);
                d->self->set_art(*d);
                delete d;
                return G_SOURCE_REMOVE;
            }, d);
        }).detach();
    }

    void set_art(const Download &d) {
        if (d.url != art_url || !d.ok) // the track changed while downloading, or it failed
            return;
        try {
            auto loader = Gdk::PixbufLoader::create();
            loader->write(reinterpret_cast<const guint8 *>(d.data.data()), d.data.size());
            loader->close();
            art.set(loader->get_pixbuf()->scale_simple(ART_SIZE, ART_SIZE, Gdk::INTERP_BILINEAR));
        } catch (const Glib::Error &) {
            art.clear();
        }
    }
};

int main(int argc, char **argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    return run_popup(argc, argv, "spotify-popup", [] { return std::make_unique<SpotifyPopup>(); });
}
