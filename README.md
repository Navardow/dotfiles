# dotfiles

## Overview

_Dotfiles for my computers (pc and laptop, or any other computers I may acquire in the future)._
_Configuration subjected to frequent updates and changes, Documentation may not accurately reflect configuration files._

checkout: https://www.vardowill.com/projects/dotfiles

Arch Linux + [niri](https://github.com/YaLTeR/niri) (scrolling Wayland compositor), with a cyberpunk bar:
neon cyan/purple/blue/yellow/green (orange for alerts) in JetBrains Mono, the bar and the desktop stats
drawn translucent so they look baked into the wallpaper, and [Material Symbols Rounded](https://fonts.google.com/icons) for every bar icon.
The palette lives in `config/theme/palette.sh`; `config/theme/apply` renders it into the bar, terminal,
launcher and neovim themes (see [`config/theme/README.md`](config/theme/README.md)).

## Install

```sh
git clone --recurse-submodules git@github.com:NavardoW/dotfiles.git ~/.dotfiles
~/.dotfiles/setup.sh
```

Run `setup.sh` as your normal user (it uses sudo where needed), then reboot. It:

- installs every package the configs use (official repos, then AUR packages through `yay`, installing
  `yay` first if needed); already-installed packages are skipped, so it's safe to re-run
- fetches the `config/nvim` submodule
- links `config/` into `~/.config` and `home/` into `~` with [GNU stow](https://www.gnu.org/software/stow/)
- enables NetworkManager and bluetooth, hides blueman's tray icon (bluetooth is a waybar module)
- sets up ly as the login manager and caps lock → escape (`system/etc/`)
- prints the few tools that aren't packaged anywhere (basedpyright, kotlin-lsp) to install by hand

The clone must live at `~/.dotfiles`; a few configs reference that path.

## Layout

| Path | What |
| --- | --- |
| `config/` | stowed into `~/.config` |
| `home/` | stowed into `~` (`.bashrc`, `.gitconfig`, `.tmux.conf`, `.clang-format`, `.claude/`) |
| `system/etc/` | copied into `/etc` by `setup.sh` (ly, caps2esc) |
| `setup.sh` | package list and system setup; kept in sync with the configs |

## What's in it

| | |
| --- | --- |
| **niri** | animations off (windows and workspaces switch instantly; the glitch-in/dissolve shaders and springs are still in the config behind the global `off`); named workspaces per monitor; Firefox, Discord (fullscreen), Spotify and terminals open on their own workspace; floating wallpaper picker and monitor windows |
| **waybar** | one translucent strip: workspaces · clock (calendar on hover) + Spotify · tray (app icons, notifications, bluetooth, wifi, volume) · battery; cpu/memory/temperature are on the desktop widget |
| **popups** | volume slider and Spotify player (album art, seek bar, controls) dropping down from the bar; C++, built by `make -C config/waybar/scripts` |
| **desktop stats** | drawn into the wallpaper, bottom-left: CPU (per thread), memory + swap, temperature, network, disk and battery, animated; two layouts, radial gauges or history graphs (`wallpaper style gauges\|graphs`) |
| **notifications** | mako, with a notification center in the bar (unread notifications scroll past next to the bell, history list, do-not-disturb) |
| **theme** | one cyberpunk palette (`config/theme/palette.sh`) and templates for alacritty, fuzzel, waybar (`styles/palette.css`) and neovim (`colors/cyberpunk.lua`); edit the palette, run `config/theme/apply`. The terminal gets a quieter variant (`term_bg`, `term_text`) |
| **launchers / menus** | fuzzel (neon theme) for apps, wifi (networkmanager-dmenu), bluetooth and the notification list |
| **lock screen** | hyprlock over the current wallpaper; the password box only appears while typing (swaylock as a fallback) |
| **assistant** | Capri (personality in `config/assistant/persona.md`), Claude Code as an always-on desktop agent: a drop-down panel (Mod+A, top right) on a real, persistent Claude Code session with your login, settings, skills, plugins, MCP connectors, subagents and web tools, working in `~/Assistant` with your home folder in reach. Permissions like the terminal: auto mode decides, and anything else shows a card (Y allow / A always / N deny) that pops the panel up; its questions come with buttons. Shows each tool call, remembers you across chats (Ctrl+M), restores past chats, and `assistant ask TEXT` sends it a message from scripts or keybinds. It starts conversations too: check-ins at 8/12/16/20 and on login (it speaks up only when something matters; `assistant checkin` for one now), and follow-ups it schedules in `~/Assistant/followups.txt`, with a notification and NEW MESSAGE on the wallpaper. Its status is drawn into the wallpaper (`config/assistant/assistant.cpp`) |
| **wallpaper** | our own (`config/wallpaper`, C++): the daemon draws it on every monitor and the stats into it; `wallpaper pick` (Mod+P) is the picker for `~/Pictures/wallpapers`, `wallpaper set FILE` / `get` for scripts; the choice lives in `~/.local/state/wallpaper` |
| **terminal** | alacritty (cyberpunk theme, see-through with blur, JetBrains Mono, steady cyan block cursor); neovim (submodule, via bob) on the matching `cyberpunk` colorscheme |
| **tmux sessions** | `ts` (`home/.local/bin/ts`): `ts NAME [DIR]` makes or jumps to a session, `ts -o` opens it in a new window, `ts` lists them. It also drives coding agents in sessions: `ts agent NAME DIR` starts Claude Code, then `send`, `wait`, `read`, `state` (working / approval / idle / exited), `approve`, `keys`, `stop`. `ts -h` for all |
| **other** | tmux, mako, GTK settings (Adwaita, Papirus-Dark icons) |
| **claude code** | global rules (`CLAUDE.md`) and `settings.json`. Git is open (stage, commit, push), with one hard rule: no AI attribution anywhere (no co-author trailers, "Generated with" lines or session links; the `attribution` settings are blank too). Auto mode is the default. Read-only commands (`ls`, `cat`, `grep`, `git status`/`diff`/`log`, ...) are allowlisted; in manual mode a hook (`hooks/block-shell-writes.sh`) asks before commands that write files or hide other commands (`>`, `sed -i`, `tee`, `$(...)`, ...); auto mode skips the hook |

### Bar clicks

| Module | Left | Right | Middle / scroll |
| --- | --- | --- | --- |
| clock | toggle date | month/year calendar | reset / page calendar |
| spotify | player popup | next track | play-pause / change track |
| notifications | history list | do not disturb | clear |
| bluetooth | device manager | blueman menu | |
| wifi | wifi picker | up/down speed | |
| volume | volume popup | pavucontrol | mute / volume |
| battery | time remaining | | |

### Keys

| Key | Action |
| --- | --- |
| `Mod+T` | terminal (alacritty) |
| `Mod+D` | app launcher (fuzzel) |
| `Mod+P` | wallpaper picker (hjkl / arrows, Enter sets) |
| `Mod+A` | Capri, the assistant panel (Esc hides, Ctrl+N new chat, Ctrl+M memory, Ctrl+C stop); pressed while it's still starting at login, it opens as soon as it's ready |
| `Super+Alt+L` | lock screen |

## Per-machine notes

- Spotify is launched with `--disable-gpu-compositing` (`config/spotify-launcher.conf`). Workaround for
  blank window on Wayland + NVIDIA; may not be needed on other setups.
- The desktop stats widget reads the AMD `k10temp` temperature sensor and falls back to Intel `coretemp`
  (first path that exists wins; `TEMP_PATHS` in `config/wallpaper/stats.hpp`).
- Only `settings.json`, `CLAUDE.md` and the hook are linked into `~/.claude`; the rest of it (sessions,
  credentials) stays out of the repo, which is why `setup.sh` creates `~/.claude/hooks` before stowing.
  Claude Code can replace `~/.claude/settings.json` with a real file when it saves settings (e.g. `/config`);
  if `ls -l ~/.claude/settings.json` no longer points into `~/.dotfiles`, move it back over
  `home/.claude/settings.json` and re-run `stow -R home -d ~/.dotfiles -t ~`.
- The Claude Code hook needs `jq` (installed by `setup.sh`). Without it the hook can't read the command
  and lets everything through silently, so in manual mode shell writes (`>`, `sed -i`, `tee`, ...) stop
  asking; the allowlist and auto mode in `settings.json` still apply.
- If a safe, read-only command keeps prompting in Claude Code, add it to `permissions.allow` in
  `home/.claude/settings.json`. Leave out commands that can write or run other commands (`find`, `sed`,
  `awk`, `sort`, `env`, `xargs`); those should keep asking.
- After pulling on another machine, re-run `setup.sh`. It's safe to re-run and picks up new packages, new
  config folders (stow) and the settings above.
