// Volume dropdown for waybar. Run once at startup; `volume-popup toggle` opens/closes it.
// Volume changes show it briefly as an OSD. Talks to PipeWire through its PulseAudio API
// (pipewire-pulse), following the default sink like wpctl's @DEFAULT_AUDIO_SINK@.

#include "popup.hpp"

#include <pulse/glib-mainloop.h>
#include <pulse/pulseaudio.h>

#include <algorithm>
#include <cmath>

static constexpr const char *SINK = "@DEFAULT_SINK@";
static constexpr int MARGIN_RIGHT = 120; // distance from the right screen edge, roughly under the bar icon

static const char *volume_icon(int vol, bool muted) {
    // same icons as waybar's pulseaudio module
    if (muted || vol == 0) return "volume_off";
    if (vol < 34) return "volume_mute";
    if (vol < 67) return "volume_down";
    return "volume_up";
}

static void unref(pa_operation *op) {
    if (op)
        pa_operation_unref(op);
}

class VolumePopup : public Popup {
public:
    VolumePopup()
        : Popup(MARGIN_RIGHT), scale(Gtk::Adjustment::create(0, 0, 100, 1, 10), Gtk::ORIENTATION_HORIZONTAL) {
        mute.add(icon_label);
        mute.signal_clicked().connect([this] {
            if (ready() && muted >= 0)
                unref(pa_context_set_sink_mute_by_name(ctx, SINK, !muted, nullptr, nullptr));
        });
        scale.set_draw_value(false);
        scale.set_size_request(180, -1);
        scale_conn = scale.signal_value_changed().connect([this] { on_scale(); });
        label.set_width_chars(4);
        label.set_xalign(1);
        card.pack_start(mute, false, false);
        card.pack_start(scale, false, false);
        card.pack_start(label, false, false);

        loop = pa_glib_mainloop_new(nullptr);
        connect();
    }

private:
    Gtk::Label icon_label, label;
    Gtk::Button mute;
    Gtk::Scale scale;
    sigc::connection scale_conn;

    pa_glib_mainloop *loop;
    pa_context *ctx = nullptr;
    pa_cvolume sink_volume{}; // last known, for its channel count
    bool have_sink = false;
    int vol = -1, muted = -1;

    bool ready() const { return ctx && pa_context_get_state(ctx) == PA_CONTEXT_READY; }

    // returns whether anything changed
    bool update(int v, bool m) {
        if (v == vol && int(m) == muted)
            return false;
        vol = v;
        muted = m;
        icon_label.set_markup(icon(volume_icon(v, m)));
        label.set_text(std::to_string(v) + "%");
        scale_conn.block();
        scale.set_value(std::min(v, 100));
        scale_conn.unblock();
        return true;
    }

    void on_scale() {
        if (!ready() || !have_sink)
            return;
        // like wpctl set-volume: every channel to the same level
        pa_cvolume cv;
        pa_cvolume_set(&cv, sink_volume.channels, pa_volume_t(std::lround(scale.get_value() * PA_VOLUME_NORM / 100.0)));
        unref(pa_context_set_sink_volume_by_name(ctx, SINK, &cv, nullptr, nullptr));
    }

    void refresh(bool announce) {
        auto cb = announce ? &VolumePopup::on_sink_announce : &VolumePopup::on_sink_quiet;
        unref(pa_context_get_sink_info_by_name(ctx, SINK, cb, this));
    }

    void on_sink(const pa_sink_info *info, int eol, bool announce) {
        if (eol || !info)
            return;
        sink_volume = info->volume;
        have_sink = true;
        int v = int(std::lround(pa_cvolume_avg(&info->volume) * 100.0 / PA_VOLUME_NORM));
        if (update(v, info->mute) && announce)
            show(1500);
    }
    static void on_sink_announce(pa_context *, const pa_sink_info *i, int eol, void *self) {
        static_cast<VolumePopup *>(self)->on_sink(i, eol, true);
    }
    static void on_sink_quiet(pa_context *, const pa_sink_info *i, int eol, void *self) {
        static_cast<VolumePopup *>(self)->on_sink(i, eol, false);
    }

    static void on_event(pa_context *, pa_subscription_event_type_t type, uint32_t, void *self) {
        // any sink change (volume, mute) or server change (default sink switched)
        auto facility = type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
        if (facility == PA_SUBSCRIPTION_EVENT_SINK || facility == PA_SUBSCRIPTION_EVENT_SERVER)
            static_cast<VolumePopup *>(self)->refresh(true);
    }

    static void on_state(pa_context *c, void *p) {
        auto *self = static_cast<VolumePopup *>(p);
        switch (pa_context_get_state(c)) {
        case PA_CONTEXT_READY:
            pa_context_set_subscribe_callback(c, on_event, self);
            unref(pa_context_subscribe(c, pa_subscription_mask_t(PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SERVER),
                                       nullptr, nullptr));
            self->refresh(false);
            break;
        case PA_CONTEXT_FAILED:
        case PA_CONTEXT_TERMINATED: // pipewire restarted (or isn't up yet); try again
            self->have_sink = false;
            Glib::signal_timeout().connect_once([self] { self->connect(); }, 1000);
            break;
        default:
            break;
        }
    }

    void connect() {
        if (ctx) {
            pa_context_set_state_callback(ctx, nullptr, nullptr);
            pa_context_disconnect(ctx);
            pa_context_unref(ctx);
        }
        ctx = pa_context_new(pa_glib_mainloop_get_api(loop), "volume-popup");
        pa_context_set_state_callback(ctx, on_state, this);
        if (pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0)
            Glib::signal_timeout().connect_once([this] { connect(); }, 1000);
    }
};

int main(int argc, char **argv) {
    return run_popup(argc, argv, "volume-popup", [] { return std::make_unique<VolumePopup>(); });
}
