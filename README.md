# blisswm

A minimal, fast, dynamic tiling Wayland compositor built on wlroots 0.20.
Square corners, quiet colours, nothing in the way.

## Build

Dependencies (PikaOS / Debian names):

```
libwlroots-0.20-dev libscenefx-dev libwayland-dev wayland-protocols libxkbcommon-dev libinput-dev pkgconf
```

```
make
```

This builds `blisswm` and `blissctl`.

## Run

From a TTY: `./blisswm`

Nested inside another Wayland or X11 session (for development): `./blisswm -s foot`.
When nested, the modifier is **Alt** instead of Super so the host session keeps its shortcuts.

Options: `-c <file>` config file, `-s <cmd>` startup command, `-d` debug logging, `-v` version.

X11 apps (Steam, most games, older tools) run through Xwayland, which starts
the first time an X11 app connects. They tile, float and go fullscreen like
any other window; their menus and tooltips appear where X11 places them.
In `get windows`, X11 windows have `"xwayland": true` and their WM_CLASS as
`app_id`, which is also what rules match.

Also supported: pointer locking and raw mouse motion for games, idle
inhibit (videos keep the screen awake) and idle notify (swayidle), window
activation (a link click raises the browser), foreign-toplevel (taskbars,
`rofi -show window`), session lock (swaylock), and tearing for fullscreen
games when `allow_tearing on` is set in `general`. Tearing applies to games
that ask for it, or to any window a rule marks with `tearing on`.

Screen sharing and screenshots go through xdg-desktop-portal-wlr. `make install`
puts `blisswm-portals.conf` where xdg-desktop-portal finds it; when blisswm is
your session (not nested) it exports its environment to D-Bus at startup.

Layer-shell clients work: bars (waybar), launchers (rofi, fuzzel), wallpapers
(swaybg) and notification daemons (mako). Bars reserve their space, fullscreen
windows cover them, and launchers keep the keyboard until they close.

## Configuration

blisswm reads `~/.config/blisswm/blisswm.conf`. Without one it uses the built-in
defaults, which are exactly [config/blisswm.conf](config/blisswm.conf); copy that
file to start your own:

```
mkdir -p ~/.config/blisswm && cp config/blisswm.conf ~/.config/blisswm/
```

Changes apply as soon as you save. A config with a mistake is rejected as a
whole: blisswm keeps running with the previous one and reports the error, with
its line number, as a notification and in the log.

The syntax is statements of words, ended by a newline or `;`, with `{ }` blocks
and `#` comments:

```
theme everforest

general { gaps_inner 8; gaps_outer 12; border 2 }

bind Mod+Return      spawn foot
bind Mod+1..9        workspace $n
rule app_id "mpv"    { float on }
rule title "Steam*"  { workspace 5 }
```

| Section | Settings |
|---|---|
| `theme NAME` | gruvbox, everforest, catppuccin, or your own |
| `general { }` | `border`, `gaps_inner`, `gaps_outer`, `master_ratio`, `master_count`, `focus_follows_mouse`, `allow_tearing` |
| `colors { }` | `background`, `border_active`, `border_inactive` (override the theme) |
| `input { keyboard { } }` | `layout`, `variant`, `options`, `model`, `repeat_rate`, `repeat_delay` |
| `input { pointer { } }` | `accel_profile` (flat, adaptive, default), `speed`, `natural_scroll`, `tap` |
| `bind KEYS COMMAND` | Modifiers: `Mod`, `Super`, `Alt`, `Ctrl`, `Shift`. `1..9` makes a range, `$n` is the key |
| `rule app_id\|title PATTERN { }` | `float`, `fullscreen`, `workspace`, `tearing`. Patterns are shell globs |
| `exec COMMAND` | Run once at startup |

### Themes

A theme is a file of colour roles, shared by blisswm and the blisswm suite:

```
bg       #282828
surface  #32302f
border   #3c3836
accent   #d79921
text     #ebdbb2
muted    #928374
urgent   #cc241d
```

Themes are looked up in `~/.config/blisswm/themes/NAME.theme`, then the
`themes/` folder next to the binary, then `/usr/local/share/blisswm/themes/`.
Inactive borders use `border`, the focused border uses `accent`.

`blissctl theme NAME` switches live. It lasts until you change the `theme` line
in the config or restart.

## Commands and blissctl

Binds and `blissctl` use the same commands, so anything you can bind you can script:

| Command | |
|---|---|
| `spawn CMD` | Run a shell command |
| `close` | Close the focused window |
| `focus next\|prev`, `swap next\|prev`, `zoom` | Move focus, swap windows, swap with master |
| `master_ratio +0.05\|-0.05\|0.6` | Adjust or set the master area |
| `master_count +1\|-1\|2` | Adjust or set how many windows share the master area |
| `float on\|off\|toggle`, `fullscreen on\|off\|toggle` | |
| `workspace N\|next\|prev`, `move_to_workspace N` | |
| `theme NAME`, `reload`, `quit` | |
| `get windows\|focused\|workspaces\|outputs\|theme\|version` | Query state as JSON |

```
blissctl workspace 3
blissctl get windows
blissctl subscribe workspace focus
```

`subscribe [workspace window focus reload]` keeps the connection open and
prints one JSON event per line, for bars and scripts.

The socket is `$XDG_RUNTIME_DIR/blisswm-$WAYLAND_DISPLAY.sock`, also exported to
everything blisswm starts as `$BLISSWM_SOCKET`. The protocol is plain text: send
a command line, read one JSON line back (`{"ok":true,"result":...}` or
`{"ok":false,"error":"..."}`).

## Default keybinds

`Mod` is Super (Alt when nested).

| Keys | Action |
|---|---|
| Mod+Return | Terminal (foot) |
| Mod+d | Launcher (rofi) |
| Mod+q | Close window |
| Mod+j / Mod+k | Focus next / previous |
| Mod+Shift+j / Mod+Shift+k | Swap with next / previous |
| Mod+Shift+Return | Swap with master |
| Mod+h / Mod+l | Shrink / grow master area |
| Mod+i / Mod+o | More / fewer master windows |
| Mod+Shift+space | Toggle floating |
| Mod+f | Toggle fullscreen |
| Mod+1..9 | Switch workspace |
| Mod+Shift+1..9 | Move window to workspace |
| Mod+drag left / right | Move / resize (makes the window float) |
| Mod+Shift+r | Reload config |
| Mod+Shift+e | Quit |
| Ctrl+Alt+F1..F12 | Switch VT |
