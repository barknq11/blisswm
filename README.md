# blisswm

A minimal, fast, dynamic tiling Wayland compositor built on wlroots 0.20.
Square corners, quiet colours, nothing in the way.

## Install

### Packages

Each [release](https://github.com/barknq11/blisswm/releases) has packages for
the three big families; download yours and install it:

| Distro | Command |
|---|---|
| Arch Linux (and Manjaro, EndeavourOS) | `sudo pacman -U ./blisswm-*-x86_64.pkg.tar.zst` |
| Debian 13 (trixie) | `sudo apt install ./blisswm_*_amd64.deb` |
| Fedora 44 or 45 | `sudo dnf install ./blisswm-*.fc44.x86_64.rpm` (or `fc45`) |

On Ubuntu, Debian testing or another distro, build from source (below): the
`.deb` is made for Debian 13's libraries.

They bundle wlroots 0.20 and SceneFX 0.5 (in `/usr/lib/blisswm`, seen only by
blisswm's programs) and the bar's two fonts, so nothing else has to be built.
Log out, pick **blisswm** on the login screen, and you're in. The first login
shows one note with the keys to start with (every shortcut, your apps,
Settings). Mod+Return opens Alacritty, or whichever terminal you have if it
isn't installed.

The recipes are in [packaging/](packaging): a `PKGBUILD`, an RPM spec and a
`.deb` script, all around `packaging/build.sh`. Each has a `ci.sh` that builds
its package in a container of that distro; the GitHub
Actions workflow in `.github/workflows/release.yml` does all of them on a `v*` tag and makes the release.

### From source

On Debian/Ubuntu, Arch or Fedora:

```
git clone https://github.com/barknq11/blisswm
cd blisswm
./install.sh
```

It installs the build dependencies with your package manager, builds wlroots
0.20 and SceneFX 0.5 from their release tags if your distro doesn't package
those exact versions, then builds and installs blisswm and the suite to
`/usr/local` and adds **blisswm** to your login screen. It asks before each
step that needs sudo (`--yes` skips the questions), and offers the tools the
suite calls at run time and its two fonts (`--no-fonts` skips them).

wlroots 0.20 needs Wayland 1.24 or newer, so on Debian that means testing or
unstable (or Ubuntu 25.10 and later); Debian 13 stable is too old.

`sudo make uninstall` removes blisswm again. A wlroots or SceneFX the installer
built stays in `/usr/local`, with `/etc/ld.so.conf.d/blisswm.conf` pointing the
system at it.

### By hand

Build dependencies: wlroots 0.20, SceneFX 0.5, wayland, wayland-protocols,
xkbcommon, libinput, xcb and xcb-icccm, cairo, pango, librsvg, gdk-pixbuf,
libsystemd (sd-bus), PAM, ICU (the bar's Hijri calendar), pkg-config and a C compiler. Then:

```
make
sudo make install
```

This builds `blisswm`, `blissctl` and the suite: `blissbar`, `blissnotify`,
`blisslaunch`, `blisswall`, `blissshot`, `blisslock`, `blisstheme` and
`blisssettings`.

At run time the suite uses Xwayland (for X11 apps), `wl-copy` (wl-clipboard),
`notify-send` (libnotify), `pactl` (PipeWire or PulseAudio), `nmcli`
(NetworkManager), `ddcutil` (monitor brightness), xdg-desktop-portal-wlr (screen
sharing) and the fonts JetBrainsMono Nerd Font and Material Symbols Outlined.

## Run

From a TTY: `./blisswm`

Nested inside another Wayland or X11 session (for development): `./blisswm -s foot`,
or `make try`, which builds and runs this tree's blisswm and suite in a window, so
a change can be tried without logging out. When nested, the modifier is **Alt**
instead of Super so the host session keeps its shortcuts, and of the `exec` lines
only `blissbar` and `blisswall` run: a second notification daemon, idle daemon or
polkit agent would clash with the real session's.

Options: `-c <file>` config file, `-s <cmd>` startup command, `-d` debug logging, `-v` version.

X11 apps (Steam, most games, older tools) run through Xwayland, which starts
the first time an X11 app connects. They tile, float and go fullscreen like
any other window; their menus and tooltips appear where X11 places them.
In `get windows`, X11 windows have `"xwayland": true` and their WM_CLASS as
`app_id`, which is also what rules match.

Also supported: pointer locking and raw mouse motion for games, idle
inhibit (videos keep the screen awake) and idle notify (swayidle, hypridle),
output power management (their `dpms off`, or `wlopm`), window
activation (a link click raises the browser), foreign-toplevel (taskbars,
`rofi -show window`), session lock (swaylock), and tearing for fullscreen
games (`allow_tearing on` in `general`, the default). A game follows its own
vsync setting: turn vsync off in the game and it tears for lower latency
(Xwayland passes that on), leave it on and it stays smooth. A rule can force
it with `tearing on`.

Fullscreen games also get [Feral GameMode](https://github.com/FeralInteractive/gamemode)
by themselves when `gamemoded` is installed: blisswm registers a fullscreen
X11 window (Proton and most native games) or a Steam game's window while it's
fullscreen, and lets go when it closes or leaves fullscreen, so no
`gamemoderun` in every launch option. A fullscreen browser video doesn't
count. `gamemode off` in `general` turns it off; only a real login does it.

Screen sharing and screenshots go through xdg-desktop-portal-wlr. `make install`
puts `blisswm-portals.conf` where xdg-desktop-portal finds it; when blisswm is
your session (not nested) it exports its environment to D-Bus at startup.

Layer-shell clients work: bars (waybar), launchers (rofi, fuzzel), wallpapers
(swaybg, or the suite's blisswall) and notification daemons (mako, or blissnotify). Bars reserve their space, fullscreen
windows cover them, and launchers keep the keyboard until they close.

## Layouts

`layout master` is dwm's: a master column and a stack beside it. `layout
dwindle` is Hyprland's default: every new window splits the focused one in
two, side by side if it's wider than tall, else top and bottom, and closing a
window gives its half back. `togglesplit` fixes a split the other way.
Mod+right-drag moves the nearest split each way; `resize` grows a window by
pixels, and Mod+h / Mod+l (`master_ratio`) grow or shrink the focused split.

A window alone on its workspace fills it, with no gaps and no border; they
come back with a second window, when there's something to separate.
Unfocused windows darken a little (`dim_inactive 0.08`, 0 turns it off),
and let a little of the blurred wallpaper through (`inactive_opacity 0.92`;
`opacity` is the focused window's, solid by default so text reads as usual),
except fullscreen ones and one playing a video or in a call. A fullscreen
window on screen also keeps idle tools (hypridle, swayidle) from dimming or
locking, whether or not the game asks.

Keyboard layouts: `layout us,ara` with `options grp:alt_shift_toggle` gives
two layouts switched with Alt+Shift (Alt+Shift+Tab then never arrives; ` steps
back in the switcher). Binds always match the first layout, so
they keep working whichever one is active.

## Overview

Mod+Tab (the `overview` command) shows every workspace with windows on it,
plus the one you're on and a free one, as a grid of pictures of their windows
over the wallpaper. The pictures refresh ten times a second, so videos keep
moving.

- Click a workspace to go there, or a window to go to it
- Drag a window onto another workspace to move it there (the free one too)
- Arrows and Enter pick a workspace, 1-9 and 0 jump straight to one
- Escape, Mod+Tab, right-click or a click outside the grid closes it

## Animations and shadows

Windows glide to where the layout puts them, grow and fade in when they open,
fade out when they close, and workspaces slide sideways. Only the drawing
moves: apps get their new size at once, and nothing is redrawn once
everything has arrived. Fullscreen windows and the window you're dragging
never animate. `animation_duration` is in milliseconds; `animations off`
makes everything instant.

`shadows` draws a soft shadow under each window, a little below it. It's
clipped to outside the window, so it costs nothing underneath; fullscreen
windows have none. `shadow_color` takes `#rrggbbaa`.

## Blur

Transparent windows and bars (kitty with `background_opacity`, rofi, waybar)
show a frosted blur of the wallpaper behind them, drawn with SceneFX. Only the
wallpaper and desktop layer are blurred, once, and cached, so it costs almost
nothing per frame; fullscreen windows skip it entirely. Turn it off with
`blur off` in `general`.

## The suite: blissbar

`blissbar` is the blisswm bar, kept quiet on purpose:

- **Left**: workspace cells 1 to 5 (empty ones dimmed); 6 to 10 appear only
  while they hold windows, light up, or you're on one.
- **Middle**: the date and clock (`Sun 2026/12/6   19:15`), centred. To their
  left, only while there is one: the song playing (its cover, title, and a
  thin line under it for how far in you are), and a recording in progress.
- **Right**: tray icons, the notification bell, Bluetooth (only while a
  device is connected), network, monitor brightness, volume and a power
  button, as icons; pointing at one shows its word or
  number (wired, 100%, 83%). There's no keyboard layout in the bar: switching
  layout shows its name for a moment instead.

It's in the colours of the current theme (switching theme recolours it at
once), reserves its own space at the top of every output, and the default
config starts it with `exec blissbar`.

The sound panel has your output (named by the port in use: Headphones,
Speakers...), your microphone, and every app playing sound right now, each
with a mute button and a slider: click or drag a slider to set it, scroll over a
row for 5% steps, middle-click a row to mute it. It follows changes made
anywhere else, and goes through `pactl`, so PipeWire and PulseAudio both work.

The network panel has three parts:
- **Wired**: each Ethernet port, with its address; click one that's
  disconnected to connect it.
- **Wi-Fi**: an on/off switch and the networks in range, the connected and
  saved ones first. Click to connect or disconnect; a new secured network
  asks for its password (a blisslaunch prompt). Right-click forgets a saved
  network.
- **Bluetooth**: on/off, a scan button, then your paired devices with their
  battery level, and nearby ones while scanning. Click connects or
  disconnects, or pairs a new device, then trusts and connects it.
  Right-click forgets a device.

Lists longer than the panel scroll with the wheel. Wi-Fi goes through
`nmcli` and Bluetooth through BlueZ, so you need NetworkManager and
bluetoothd running.

The player panel shows the cover (when the player gives a local file), title,
artist and album, and a progress bar: click or drag it to jump there, or scroll over
the panel to move 5 seconds at a time. Below it: shuffle, previous,
play/pause, next and loop (off, the playlist, this track), where the player
supports them.

Everything on it answers the pointer:

| | Click | Right-click | Wheel |
|---|---|---|---|
| Workspaces | go there | | next / previous |
| Brightness | read it again from the monitor | | ±5% |
| Volume | sound panel (middle: mute) | pavucontrol | ±5% |
| Network | network panel (middle: show IP) | nm-connection-editor | show IP |
| Bluetooth | network panel | | |
| The song (MPRIS: Spotify, browsers, mpv...) | player panel; pointing at it shows previous / play-pause / next buttons | next track (middle: play / pause) | that app's volume |
| Recording dot and time | stop and save | | |
| Recording mic | mute / unmute it in the recording | | |
| Bell | notification history | do-not-disturb | |
| Date and clock | calendar | | |
| Power | power menu | | |
| Tray icon | the app's action (usually show its window); its menu if that's all it has | the app's menu | passed to the app |

The calendar, the history and the power menu open as panels under their
module, square and in the theme; clicking elsewhere or the module again
closes them.

- Calendar: at the top, today in both calendars at a glance (2026/12/5 and
  its Hijri date); weeks from Saturday, Friday and Saturday as the weekend,
  today in the accent colour; the arrows or the wheel change the month,
  clicking the title or today's strip comes back to this month. The Hijri side is in Arabic: each day has its
  Hijri date underneath in Arabic digits (the Umm al-Qura calendar, through
  ICU; where the month starts on a local moon sighting it can differ by a
  day), and under the title are the Hijri months the month spans; hover a
  day for its full Hijri date. Islamic holidays are marked, and القادم counts
  down to the next ones: New Year, Ashura, Mawlid, Isra and Mi'raj,
  Mid-Sha'ban, Ramadan, Laylat al-Qadr, Eid al-Fitr, Arafah and Eid al-Adha,
  in days, then hours and minutes on the last day. In Ramadan the first line
  says which day it is and how many are left. Arabic is drawn in Noto Kufi
  Arabic.
- Notification history: what blissnotify closed, newest first. Click one to
  show it again (with its buttons), its cross or a right-click to forget it;
  the header turns do-not-disturb on and off and clears the list. The bell
  is crossed out in do-not-disturb
- Power: lock, suspend, log out, reboot, shut down; the last three want a
  second click

It redraws only when something changes: blisswm's IPC for workspaces,
`pactl subscribe` for volume (PulseAudio or PipeWire), netlink for the
network, and a timer on the minute for the clock.

When volume or brightness changes from somewhere other than the bar (media
keys, `wpctl`, pavucontrol, an app), an OSD at the bottom of the screen shows
the level for a moment and fades away; clicks go through it. Scrolling the
bar doesn't show it, since the bar already does.

Brightness is the monitor's own backlight over DDC/CI, through `ddcutil`
(you need access to `/dev/i2c-*`: the `i2c` group, or the uaccess rule
ddcutil ships). Each call takes a quarter second, so they run in the
background one at a time and the bar shows the new value at once. The
monitor's bus is found once and cached. For keys, `pkill -USR1 -x blissbar`
and `-USR2` step it up and down 10%.

The tray speaks StatusNotifierItem (Discord, Steam, Telegram, blueman, nm-applet
with `--indicator`...). blissbar runs the tray watcher itself when nothing else
does, so tray apps started after it show up; icons come from the app or from
your icon theme. Menus that apps describe over dbusmenu (Electron apps like
Discord, Steam, libappindicator and Qt apps) are drawn by blissbar in the theme:
square, with submenus opening on hover; clicking anywhere else closes them.

Building it needs `libcairo2-dev libpango1.0-dev librsvg2-dev libsystemd-dev libicu-dev`; icons use Material Symbols Outlined and text
JetBrainsMono Nerd Font.

## The suite: blissnotify

`blissnotify` shows notifications (the freedesktop spec, so every app's notifications arrive):
square popups at the top right below the bar, in the theme, with the app's
picture, its name, the summary and the body, and buttons for its actions.
They slide in from the edge and fade out; the default config starts it.

- Click a popup for its default action (Discord opens the chat), or a button
- Right-click dismisses it, middle-click dismisses them all
- They wait while the pointer is over them; critical ones wait for you
- While a fullscreen window has focus, only critical ones show; when you
  leave it, one popup says how many came meanwhile and from which apps, and
  clicking it brings them back

`blissnotify dnd [on|off|toggle]` (Mod+n) turns do-not-disturb on and off;
`blissnotify restore` (Mod+Shift+n) brings the last one back; `blissnotify
dismiss` clears the screen; `blissnotify clear` empties the history (the
bar's bell shows it). Clicking an action hands the app an activation
token, so it can bring its window forward.

## The suite: blisslaunch

`blisslaunch` is the launcher (Mod+d in the default config): a square box with
a search field over your apps, from every `.desktop` file (Flatpaks too). It
matches names, descriptions and keywords, letters in order count ("ffx" finds
Firefox), and the apps you launch most rise to the top.

- `> command` runs a shell command; `blisslaunch --run` opens with the `>`
- Arithmetic (`12*3+4`, `2^10`, `(1+2)/3`) shows the answer; Enter copies it
- Up/Down, Tab, Ctrl+n/p pick; Enter launches; Escape, or a click outside, closes
- Ctrl+Backspace or Ctrl+w deletes a word, Ctrl+u the whole query
- Running `blisslaunch` while it's open closes it, so one key toggles it
- `blisslaunch --power` (Mod+Escape) is the power menu: lock, suspend, log
  out, reboot, shut down, the last three asking for a second Enter
- `blisslaunch --clipboard` (Mod+v) is the clipboard history from
  [cliphist](https://github.com/sentriz/cliphist): Enter copies one back,
  Shift+Delete forgets it. It needs `wl-paste --watch cliphist store` running
- `blisslaunch --keys` (Mod+/) is a cheat sheet: every bind in your config as
  written, Mod shown as Super. Typing finds one by its keys or what it does;
  Enter runs it on the window you were in
- `blisslaunch --password PROMPT` asks for a secret, shown as squares, and
  prints it when you press Enter (exits 1 on Escape). The network panel uses
  it for Wi-Fi passwords

Launch counts are kept in `~/.local/state/blisswm/launch-history`.

## The suite: blisswall

`blisswall` draws the wallpaper on every output and remembers the last one
(`~/.local/state/blisswm/wallpaper`), so the config only needs `exec blisswall`.
A new wallpaper crossfades in.

```
blisswall set ~/Pictures/wallpapers/sea.jpg        # fill, the default
blisswall set ~/Pictures/square.png fit             # fit, center, stretch, tile
blisswall random                                    # from ~/Pictures/wallpapers
blisswall random ~/Pictures/other                   # or another folder
blisswall mode fit                                  # same picture, new layout
blisswall get
blisswall pick                                      # the picker (Mod+w)
```

`blisswall pick` is a small picker in the launcher's style: the wallpapers
folder as a grid of thumbnails, newest first. Arrows (or hjkl), Page Up/Down,
Home and End move; Enter or a click sets the wallpaper and the picker stays
open so you can try another; Escape, q or a click outside closes it. The
current wallpaper has a small mark. Thumbnails are made on four threads, the
visible ones first, and cached in `~/.cache/blisswm/wallthumbs`, so after the
first time it opens complete.

Pictures are read with gdk-pixbuf (JPEG, PNG, WebP, AVIF and HEIF with their
loaders) and decoded at no more than 4096 pixels a side, so huge upscales
don't eat memory. Fit and center fill the rest with the theme's background.

## The suite: blissshot

`blissshot` takes screenshots, saves them to `~/Pictures/Screenshots`, copies
them to the clipboard, and shows a notification with the picture (click it to
open, or "Show in folder").

- `blissshot` (Print): the screen freezes and dims; drag a box, or click a
  window to take just that one. Enter takes the whole screen, Escape or a
  right-click cancels. Because the frame is captured first, menus and tooltips
  stay as they were while you pick.
- `blissshot screen` (Shift+Print): the focused output
- `blissshot window` (Mod+Print): the focused window
- `blissshot record` (Mod+Alt+r): records the screen to
  `~/Videos/Recordings`, with what you hear and your microphone; the same
  keys stop it, and a notification opens the video. It uses
  [gpu-screen-recorder](https://git.dec05eba.com/gpu-screen-recorder/about/)
  (`sudo apt install gpu-screen-recorder`), which encodes on the GPU (NVENC,
  VA-API), so recording a game costs little. It captures through the
  screen-share portal and remembers the screen you picked, so it asks once.
  The bar shows a red dot with the time while it runs.
- `blissshot mic` (Mod+Alt+m): the microphone in the recording, on or off,
  even halfway through. The mic reaches the recording through a loopback of
  its own, so this never mutes your real mic (a call carries on). Between
  recordings it sets whether the next one starts with the mic; that's
  remembered.

It captures with wlr-screencopy itself (no grim or slurp), and needs `wl-copy`
for the clipboard and `notify-send` for the notification.

## The suite: blisslock

`blisslock` is the lock screen: your wallpaper blurred and darkened, a big clock
and the date, and a square password field that shows a square per character.
A wrong password shakes it and turns it the theme's urgent colour; caps lock
is pointed out. It uses ext-session-lock, so blisswm shows nothing else until
it unlocks, and stays locked if it crashes.

While something plays, a card under the field shows its cover, title and
artist, with previous, play/pause and next buttons you can click. The media
keys and the volume keys work too, though nothing else does while locked.

`blisslock -f` goes to the background once the screen is locked, for idle
daemons and before-sleep hooks (`swayidle ... before-sleep 'blisslock -f'`).

The password is checked with PAM on a thread of its own, in locked memory
wiped after each try. `make install` puts its PAM file in
`/etc/pam.d/blisslock` (the same as swaylock's: `@include common-auth`).

If it ever won't unlock: Ctrl+Alt+F3, log in, and run
`WAYLAND_DISPLAY=wayland-0 blisslock` (or swaylock); a new locker takes over
the lock, and you unlock that one.

## The suite: blisssettings

`blisssettings` (Mod+comma, or Settings at the top of the bar's power menu) is
the settings window. Every change applies at once and is written into your
`blisswm.conf` in place: the line is replaced, with its alignment and comment
kept, or added to its block. So the config file stays the one place your
settings live, and you can still edit it by hand. A change that would make the
config invalid isn't written; the window says why at the bottom.

- **Appearance**: every theme as a small desktop in its colours; the wallpaper
  (the picker, Random, and how it fits); the pointer theme and size (apps
  follow too); whether apps follow the theme.
- **Windows**: layout, master size and count, gaps, border, blur, shadows,
  animations, opacity and dimming, focus follows mouse, habits, session
  restore, GameMode and tearing.
- **Displays**: your monitors drawn as you arrange them. Drag one to move it
  (it snaps to the others' edges); for the chosen one, resolution and refresh
  rate, scale, rotation and adaptive sync. Apply writes `output` blocks, and
  unless you press Keep within 15 seconds it goes back by itself, so a mode
  your screen can't show undoes itself. Below: the monitor's brightness (over
  DDC/CI, with ddcutil), and night light with its warmth.
- **Sound**: which speakers or headphones and which microphone, with volume and
  mute, through `pactl`.
- **Default apps**: the terminal Mod+Return opens, and the browser, file
  manager, text editor, picture, video and music players, PDF viewer, archive
  manager and mail app (through `xdg-mime`). Each list has the installed apps
  that say they open that kind of file.
- **Keyboard & mouse**: your keyboard layouts (add from every layout xkb knows,
  remove with ×), the key that switches between them, key repeat, and the
  pointer's speed, acceleration, natural scrolling and tap to click.

`blisssettings displays` (or `appearance`, `windows`, `sound`, `apps`,
`input`, `about`) opens on that page.

## Logging in

```
make && sudo make install
```

This installs to `/usr/local` and adds **blisswm** to your login screen
(`/usr/share/wayland-sessions/blisswm.desktop`). The session runs
`blisswm-session`, which sets the Wayland and NVIDIA environment, sources
`~/.config/blisswm/env` if you have one, and logs to
`~/.local/state/blisswm/blisswm.log` (the previous run's is `blisswm.log.old`).
`sudo make uninstall` removes it all again.

In a real session `Mod` is **Super**. If something goes wrong:
**Super+Shift+e** quits back to the login screen, and **Ctrl+Alt+F3** gets
you a text console where `pkill blisswm` ends it.

A bare blisswm session has no bar, notification daemon or idle manager.
Start what you use with `exec` lines in the config, for example
`exec waybar`, `exec mako`, or
`exec swayidle -w timeout 600 'swaylock -f' before-sleep 'swaylock -f'`.
If one of them crashes, blisswm starts it again a second later, so a bar or
notification daemon that dies comes back on its own. A clean exit or a kill
(`pkill`) leaves it closed, and something that crashes three times in a row
within seconds of starting is given up on; the log
(`~/.local/state/blisswm/blisswm.log`) says which.

Chromium-based browsers choose their password store from the desktop name,
so under blisswm they won't find passwords saved in KWallet from Plasma.
Start them with `--password-store=kwallet6` to keep using them.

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
| `theme NAME` | everforest (the default) or any theme listed under Themes, or your own |
| `cursor NAME [SIZE]` | The pointer's theme and size (24 by default), for blisswm and the apps it starts; the picker's cursor page writes it. Without it, `XCURSOR_THEME` or the system default |
| `general { }` | `layout` (master or dwindle), `border`, `gaps_inner`, `gaps_outer`, `master_ratio`, `master_count`, `focus_follows_mouse`, `allow_tearing`, `blur`, `blur_radius`, `blur_passes`, `shadows`, `shadow_blur`, `shadow_color`, `animations`, `animation_duration`, `restore_session`, `learn_habits`, `gamemode`, `theme_apps`, `dim_inactive`, `opacity`, `inactive_opacity`, `nightlight_temperature` |
| `colors { }` | `background`, `border_active`, `border_inactive` (override the theme) |
| `input { keyboard { } }` | `layout`, `variant`, `options`, `model`, `repeat_rate`, `repeat_delay` |
| `input { pointer { } }` | `accel_profile` (flat, adaptive, default), `speed`, `natural_scroll`, `tap` |
| `bind KEYS COMMAND` | Modifiers: `Mod`, `Super`, `Alt`, `Ctrl`, `Shift`. `1..9` makes a range, `$n` is the key. The same keys bound twice: the later line wins (the log says so) |
| `rule app_id\|title PATTERN { }` | `float`, `fullscreen`, `workspace`, `tearing`. Patterns are shell globs |
| `output NAME { }` | `mode`, `position`, `scale`, `transform`, `adaptive_sync`. `*` is every output |
| `exec COMMAND` | Run once at startup, and again if it crashes |

### Sessions

Log out with windows open and they come back when you log in: each app is
started again and its windows return to their workspaces, floating where
you left them or fullscreen. Apps can't outlive the compositor, so it's
the app that restores its own content (a browser's tabs, a chat's
channel). The command comes from the app's `.desktop` file, or else from
the process that owned the window. Games, the suite, dialogs and anything an
`exec` line already starts are left out. It's saved a couple of seconds after
any window opens, closes or moves, and again when you log out, so even a
crash leaves the last state. What's saved is in
`~/.local/state/blisswm/session` until the next login reads it;
`restore_session off` in `general { }` turns it off. Only a real login
saves and restores: a nested or headless blisswm leaves it alone.

### Habits

blisswm notices where you keep each app and starts opening it there, so you
don't arrange the same windows every day. Each time a window closes (or is
still open when you log out), its app gets a sample: the workspace it ended
on, and whether it was floating or fullscreen. When the same outcome wins
three of the last five, that's a habit:

- **workspace**: learned when you moved the app there, not when it simply
  opened where you were
- **floating** and **fullscreen**: learned when you changed them from what the
  app does by itself (a floating window also comes back where you left it)

One notification says what was learned, with an **Undo** button. After that
the app opens that way. If it opens on another workspace, you go along when
you launched it yourself (a bind, the launcher or `blissctl spawn`, in the
last few seconds) or when it's fullscreen, like a game; otherwise you stay
where you are and that workspace's number lights up in the bar until you
visit it.

Rules always win: an app any `rule` matches is never learned. Apps that ever
had two windows open at once, dialogs, drop-downs and windows restored from
the last session are left alone too. It's all in
`~/.local/state/blisswm/habits`; `blissctl habits list` shows what's learned,
`blissctl habits forget APP` (or `all`) starts over, and `learn_habits off`
in `general { }` turns it off.

### Monitors

Each monitor comes up at its native resolution and the fastest refresh rate
it has there. An `output` block changes that; `blissctl get outputs` lists
the names and the modes each one has:

```
output DP-1 {
    mode          1920x1080@100   # or 2560x1440, preferred, highest
    position      0 0             # where it sits among the others
    scale         1               # 1.25, 1.5, 2 for small pixels
    transform     normal          # 90, 180, 270, flipped, flipped-90...
    adaptive_sync on              # FreeSync / G-Sync Compatible, for games
}
output * { scale 1 }              # every output; named blocks win
```

They apply when the monitor appears and again whenever you save. A mode the
monitor doesn't have is logged and skipped, adaptive sync is dropped if the
monitor refuses it, and if nothing works it falls back to the monitor's
preferred mode. Tools that speak wlr-output-management (`wlr-randr`,
`wdisplays`, `nwg-displays`) work too, for trying things out; put what you
like in the config to keep it. Turning a monitor off from them isn't
supported (`blissctl dpms off` blanks them instead).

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

Built in:

| Theme | Look |
|---|---|
| `everforest` | Soft green-grey, the default |
| `gruvbox` | Warm retro browns with a yellow accent |
| `catppuccin` | Catppuccin Mocha, lavender on dark blue |
| `catppuccin-macchiato` | Catppuccin Macchiato, a lighter blue-grey |
| `catppuccin-frappe` | Catppuccin Frappé, the lightest of the dark ones |
| `emerald` | Near-black with a green accent |
| `matt` | Warm charcoal with an orange accent |
| `violet` | Blue-black with a lavender accent |
| `ice` | Cold navy-black with a cyan accent |
| `ember` | Brown-black with a glowing orange accent |
| `mono` | Greys only, white accent |
| `oled` | True black, white accent |
| `miku` | Deep teal, teal accent, pink alerts |
| `nier` | Olive-grey and parchment, after NieR: Automata's menus |
| `light` | Warm off-white with a rust accent |

Themes are looked up in `~/.config/blisswm/themes/NAME.theme`, then the
`themes/` folder next to the binary, then `/usr/local/share/blisswm/themes/`.
Inactive borders use `border`, the focused border uses `accent`.

`blisstheme` (Mod+Shift+t) is the picker: every theme it can find, each tile
a small desktop drawn in that theme's colours, yours first. Arrows (or hjkl)
or the mouse choose; Enter or a click switches to it and writes it into the
config's `theme` line (comments and all, or a new line at the top), so it
stays. Everything recolours at once, the picker too, and it stays open so you
can try another; Escape, q or a click outside closes it. A theme's title is its
file's first comment line.

`blissctl theme save NAME` does the same from a script. `blissctl theme NAME`
switches live. It lasts until you change the `theme` line
in the config or restart.

### Cursors

Tab in the picker (or `blisstheme cursor`) turns to the cursor page: every
cursor theme installed (`~/.icons`, `~/.local/share/icons`,
`/usr/share/icons`), each tile showing its arrow, hand, text beam and busy
cursor. Enter or a click puts it on at once and writes `cursor NAME SIZE`
into the config; `-` and `+` change the size. The pointer changes straight
away, and so does every app that lets blisswm draw its cursor (most do now).
The picker also tells the rest: GTK through gsettings, KDE through
`kcminputrc`, and X11 apps through `~/.icons/default` (only when that isn't a
real theme of yours). Apps that draw their own cursor pick it up when they
next start.

`blissctl cursor save NAME [SIZE]` does the same for blisswm from a script;
`blissctl cursor NAME [SIZE]` switches until the config changes, and
`blissctl get cursor` says what's on.

### The theme in your apps

The theme reaches your apps too, not only the borders and the suite. At login
and whenever the theme changes, blisswm runs `blisstheme apply`, which writes
each app's colours to a file of its own and points the app's config at it
(once; an import of the Hyprland-era `tide` files is switched over instead):

| Apps | What it writes | Live? |
|---|---|---|
| GTK 3 and 4, libadwaita | `~/.config/gtk-{3,4}.0/bliss.css` (libadwaita's named colours), imported from `gtk.css`; dark or light from the theme's background, and `adw-gtk3`/`adw-gtk3-dark` if installed | yes |
| Qt and KDE (Dolphin, Kate, OBS, VLC, Telegram...) | a KDE colour scheme in `~/.local/share/color-schemes`, applied with `plasma-apply-colorscheme`. A custom KDE accent is dropped (the scheme carries the theme's), and KDE apps' own scheme choice (Dolphin's Settings, Window Color Scheme) is cleared so they follow it | yes, for KDE apps |
| Flatpak apps (Bazaar, Mission Center...) | allowed to read the GTK and KDE colours (`flatpak override --user`, once) | on restart |
| Alacritty | `~/.config/alacritty/bliss-colors.toml` | yes |
| kitty | `~/.config/kitty/bliss.conf` | yes |
| foot | `~/.config/foot/bliss-colors.ini` | new windows |
| rofi | `~/.config/rofi/bliss-colors.rasi` and `themes/bliss.rasi` | next time it opens |
| Luciole (Noctalia's file manager) | `~/.config/luciole/colors.toml`, its Material palette | yes |
| VS Code (and VSCodium) | `workbench.colorCustomizations` in `settings.json`, and syntax colours from a dark or light theme with the system (your own theme stays the dark one) | yes |

Terminals get 16 colours: a theme's `color0` to `color15` lines if it has
them (Everforest, Gruvbox and the Catppuccins do), otherwise a palette made
from its colours. Browsers follow the dark or light setting; Chromium-based
ones (Chromium, Helium, Brave) take the colours too with their theme set to
GTK (Settings, Appearance, Theme). The session
script sets `QT_QPA_PLATFORMTHEME=kde` when KDE's Qt platform theme is
installed (plasma-integration), so non-KDE Qt apps follow the scheme too.
`theme_apps off` in `general { }` leaves your apps alone; `blisstheme apply`
runs it by hand. Like session restore, only a real login does this.

## Commands and blissctl

Binds and `blissctl` use the same commands, so anything you can bind you can script:

| Command | |
|---|---|
| `spawn CMD` | Run a shell command. If its program isn't installed, a notification says so; a bare terminal name (`spawn alacritty`) opens `xdg-terminal-exec` or another installed terminal instead |
| `switcher next\|prev` | Alt+Tab: step through every window on every workspace, most recent first, while the modifier is held; letting go switches, going to the window's workspace if it's on another. A quick tap swaps to the previous window without drawing anything; held, a row of live pictures shows which one is picked. Escape cancels, arrows, Return, the mouse wheel and a click on a picture work too, and ` steps back (handy when Alt+Shift switches keyboard layouts, which keeps Alt+Shift+Tab from ever arriving) |
| `nightlight [on\|off\|toggle]` | Warm the screen to `nightlight_temperature` (4000K) through the monitor's gamma ramp; toggles with no argument. The bar shows a brief note, nothing stays on screen |
| `scratchpad NAME CMD` | Show or hide the drop-down NAME, starting CMD the first time. It slides down from the top onto the workspace you're on; you can move or resize it and it keeps that. The window is recognised by its process, or by an app_id equal to NAME |
| `close` | Close the focused window |
| `focus DIR`, `swap DIR`, `zoom` | Move focus, swap windows, swap with master. DIR is `next`, `prev` (tiling order) or `left`, `right`, `up`, `down` (on screen) |
| `master_ratio +0.05\|-0.05\|0.6` | Adjust or set the master area; in dwindle, +/- grows or shrinks the focused split sideways |
| `master_count +1\|-1\|2` | Adjust or set how many windows share the master area |
| `layout master\|dwindle\|toggle` | Switch layouts live |
| `togglesplit` | Dwindle: flip the focused window's split between side by side and stacked |
| `resize X Y` | Grow the focused window by X and Y pixels (negative shrinks) |
| `float on\|off\|toggle`, `fullscreen on\|off\|toggle` | |
| `center` | Centre a floating window |
| `kill` | End the focused window's process, for apps that ignore `close` |
| `workspace N\|next\|prev\|back`, `move_to_workspace N [follow]` | Ten workspaces. `back` returns to the previous one; `follow` goes along with the window |
| `overview` | Show or hide the overview |
| `dpms on\|off\|toggle` | Turn the monitors off or on (any key or mouse movement also wakes them) |
| `session save` | Write down the open windows now, as a logout does (see Sessions) |
| `theme NAME`, `theme save NAME` | Switch theme until the config changes; `save` also writes it into the config |
| `cursor NAME [SIZE]`, `cursor save NAME [SIZE]` | Switch the cursor theme the same way |
| `habits list`, `habits forget APP\|all` | What blisswm has learned about where apps go, and starting an app (or all) over |
| `config set BLOCK KEY VALUE [-- KEY VALUE]...`, `config unset BLOCK KEY` | Write settings into the config in place, then reload; what blisssettings uses. BLOCK is `general`, `input/keyboard`, `output:DP-1`, or `.` for the top level. Nothing is written unless the result loads |
| `reload`, `quit` | |
| `get windows\|focused\|workspaces\|outputs\|keyboard\|theme\|themes\|cursor\|binds\|config\|version` | Query state as JSON (`themes`: every theme the picker can show; `binds`: every bind line as written; `config`: the settings blisswm runs with) |

```
blissctl workspace 3
blissctl get windows
blissctl subscribe workspace focus
```

`subscribe [workspace window focus reload output keyboard nightlight]` keeps the connection open and
prints one JSON event per line, for bars and scripts.

The socket is `$XDG_RUNTIME_DIR/blisswm-$WAYLAND_DISPLAY.sock`, also exported to
everything blisswm starts as `$BLISSWM_SOCKET`. The protocol is plain text: send
a command line, read one JSON line back (`{"ok":true,"result":...}` or
`{"ok":false,"error":"..."}`).

## Default keybinds

`Mod` is Super (Alt when nested).

| Keys | Action |
|---|---|
| Mod+Return | Terminal (alacritty) |
| Mod+` | Drop-down terminal |
| Mod+F3 | Night light on/off |
| Mod+/ | Every keybind, searchable |
| Mod+comma | Settings |
| Mod+Alt+r / Mod+Alt+m | Start or stop recording the screen / mic in the recording on or off |
| Alt+Tab / Alt+Shift+Tab | Switch windows, across workspaces |
| Mod+d | Launcher |
| Mod+Escape | Power menu |
| Mod+v | Clipboard history |
| Mod+q | Close window |
| Mod+j / Mod+k | Focus next / previous |
| Mod+Shift+j / Mod+Shift+k | Swap with next / previous |
| Mod+Shift+Return | Swap with master |
| Mod+h / Mod+l | Shrink / grow master area (dwindle: the focused split) |
| Mod+i / Mod+o | More / fewer master windows |
| Mod+space | Toggle floating |
| Mod+f | Toggle fullscreen |
| Mod+1..9 | Switch workspace |
| Mod+wheel | Next / previous workspace |
| Mod+Shift+1..9 | Move window to workspace |
| Mod+drag left | Tiled: drag to another slot (windows trade places as you go). Floating: move |
| Mod+drag right | Tiled: drag the master/stack split. Floating: resize |
| Mod+Tab | Overview |
| Mod+n / Mod+Shift+n | Do not disturb / bring back the last notification |
| Mod+w / Mod+Shift+w | Wallpaper picker / random wallpaper |
| Mod+Shift+t | Theme picker |
| Print / Shift+Print / Mod+Print | Screenshot a region / the screen / the window |
| Mod+Shift+r | Reload config |
| Mod+Shift+e | Quit |
| Ctrl+Alt+F1..F12 | Switch VT |
