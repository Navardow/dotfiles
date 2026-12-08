# cyberpunk theme

One palette for the whole desktop. Colors live in `palette.sh`; `apply` renders the templates
and writes each app's theme file.

```sh
~/.dotfiles/config/theme/apply
```

Change a color: edit `palette.sh`, run `apply`. Waybar reloads itself. New terminals and fuzzel
pick it up the next time they open.

Theme a new app:
1. Add `templates/<app>.<ext>`, using `@name@` for colors (`@cyan@`, `@bg@`).
   Put alpha right after the token, like `@bg@e6`.
2. Add a line to `targets`: `<template>  <output path under ~/.dotfiles/config>`.
3. Run `apply`. It refuses to write a template that uses a color the palette doesn't have.

Currently themed: Alacritty (and the sysmon windows through it), fuzzel, waybar (`styles/palette.css`),
neovim (`nvim/colors/cyberpunk.lua`).
Not wired in yet (colors hard-coded, keep them in sync by hand): niri's shader cyan, the assistant
panel CSS, mako, the waybar popups (`scripts/popup.cpp`, `notifications.cpp`) and the wallpaper's
desktop stats.
