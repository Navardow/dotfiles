// Shared base for the waybar dropdowns (volume-popup, spotify-popup): a card under the bar
// that fades in/out, stays open while hovered, and is toggled with `<program> toggle` (SIGUSR1).
#pragma once

#include <gtkmm.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>

// Material Symbols Rounded ligature, same style as the bar icons
std::string icon(const std::string &name, double size = 13.5);

class Popup {
public:
    // margin_right: distance from the right screen edge; nullopt centers the card under the bar
    explicit Popup(std::optional<int> margin_right, Gtk::Orientation orientation = Gtk::ORIENTATION_HORIZONTAL);
    virtual ~Popup() = default;

    virtual void show(unsigned hide_after_ms);
    void hide();
    void toggle();

protected:
    Gtk::Window win;
    Gtk::Box card;

private:
    bool visible() const;
    void set_hover(bool hovered);
    void schedule_hide(unsigned ms); // 0 cancels

    bool hovered_ = false;
    sigc::connection hide_timer_;
};

// Entry point: `<name> toggle` signals the running daemon; no arguments starts it (once).
int run_popup(int argc, char **argv, const char *name, const std::function<std::unique_ptr<Popup>()> &make);
