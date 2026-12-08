// Show blueman-applet's tray menu (its tray icon is disabled) as a fuzzel list and run the pick.
// Items with a submenu, like "Reconnect to…", open a second list.

#include "fuzzel.hpp"

#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

// Exit would stop the applet (and pairing prompts with it)
static const std::set<std::string> SKIP = {"Exit", "Help"};

static GDBusProxy *applet;

// strip pango markup and mnemonic underscores: "<b>Turn Bluetooth _On</b>" -> "Turn Bluetooth On"
static std::string label(GVariant *item) {
    std::string text = dict_string(item, "text"), out;
    bool in_tag = false;
    for (char c : text) {
        if (c == '<')
            in_tag = true;
        else if (c == '>')
            in_tag = false;
        else if (!in_tag && c != '_')
            out += c;
    }
    return out;
}

// items: aa{sv}. Returns the chosen item (a reference into items) or nullptr.
static GVariant *pick(GVariant *items, const std::string &prompt) {
    std::vector<GVariant *> shown;
    std::vector<std::string> lines;
    GVariantIter iter;
    g_variant_iter_init(&iter, items);
    while (GVariant *item = g_variant_iter_next_value(&iter)) {
        gboolean sensitive = FALSE;
        g_variant_lookup(item, "sensitive", "b", &sensitive);
        std::string l = label(item);
        if (sensitive && !l.empty() && !SKIP.count(l)) {
            shown.push_back(item);
            lines.push_back(l);
        } else {
            g_variant_unref(item);
        }
    }
    std::string choice = fuzzel({"--index", "--prompt", prompt}, lines);
    char *end = nullptr;
    long i = std::strtol(choice.c_str(), &end, 10);
    GVariant *picked = nullptr;
    if (!choice.empty() && *end == '\0' && i >= 0 && size_t(i) < shown.size())
        picked = g_variant_ref(shown[i]);
    for (GVariant *v : shown)
        g_variant_unref(v);
    return picked;
}

static GVariant *call(const char *method, GVariant *args) {
    GError *err = nullptr;
    GVariant *r = g_dbus_proxy_call_sync(applet, method, args, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
    if (!r) {
        std::fprintf(stderr, "bluetooth-menu: %s: %s\n", method, err->message);
        g_error_free(err);
    }
    return r;
}

int main() {
    GError *err = nullptr;
    applet = g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_NONE, nullptr, "org.blueman.Applet",
                                           "/org/blueman/Applet", "org.blueman.Applet", nullptr, &err);
    if (!applet) {
        std::fprintf(stderr, "bluetooth-menu: %s\n", err->message);
        return 1;
    }
    GVariant *reply = call("GetMenu", nullptr);
    if (!reply)
        return 1;
    GVariant *menu = g_variant_get_child_value(reply, 0);

    GVariant *item = pick(menu, "Bluetooth: ");
    if (!item)
        return 0;
    gint32 id = 0;
    g_variant_lookup(item, "id", "i", &id);

    GVariantBuilder path;
    g_variant_builder_init(&path, G_VARIANT_TYPE("ai"));
    g_variant_builder_add(&path, "i", id);
    if (GVariant *submenu = g_variant_lookup_value(item, "submenu", G_VARIANT_TYPE("aa{sv}"))) {
        GVariant *sub = pick(submenu, label(item) + " ");
        if (!sub) {
            g_variant_builder_clear(&path);
            return 0;
        }
        gint32 sub_id = 0;
        g_variant_lookup(sub, "id", "i", &sub_id);
        g_variant_builder_add(&path, "i", sub_id);
    }
    if (GVariant *r = call("ActivateMenuItem", g_variant_new("(ai)", &path)))
        g_variant_unref(r);
    return 0;
}
