// Shared helpers for the fuzzel menus (bluetooth-menu, notifications).
#pragma once

#include <gio/gio.h>

#include <string>
#include <vector>

// Runs `fuzzel --dmenu <args>` with one line per item; returns what it printed, without the newline.
inline std::string fuzzel(const std::vector<std::string> &args, const std::vector<std::string> &lines) {
    std::vector<const char *> argv = {"fuzzel", "--dmenu"};
    for (auto &a : args)
        argv.push_back(a.c_str());
    argv.push_back(nullptr);

    std::string input;
    for (auto &l : lines)
        input += l + "\n";

    GError *err = nullptr;
    GSubprocess *proc = g_subprocess_newv(argv.data(),
                                          GSubprocessFlags(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                           G_SUBPROCESS_FLAGS_STDERR_SILENCE),
                                          &err);
    if (!proc) {
        g_clear_error(&err);
        return {};
    }
    char *out = nullptr;
    g_subprocess_communicate_utf8(proc, input.c_str(), nullptr, &out, nullptr, &err);
    g_clear_error(&err);
    g_object_unref(proc);

    std::string s = out ? out : "";
    g_free(out);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

// Looks up a string in an a{sv} dictionary; empty if missing or not a string.
inline std::string dict_string(GVariant *dict, const char *key) {
    const char *s = nullptr;
    return g_variant_lookup(dict, key, "&s", &s) && s ? s : "";
}
