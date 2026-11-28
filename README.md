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

## Run

From a TTY: `./blisswm`

Nested inside another Wayland or X11 session (for development): `./blisswm -s foot`.
When nested, the modifier is **Alt** instead of Super so the host session keeps its shortcuts.

Options: `-s <cmd>` startup command, `-d` debug logging, `-v` version.

## Keybinds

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
| Mod+Shift+e | Quit |
| Ctrl+Alt+F1..F12 | Switch VT |
