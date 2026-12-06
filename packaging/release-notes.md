The first release of blisswm: a minimal, fast, dynamic tiling Wayland
compositor with its own suite (bar, notifications, launcher, wallpapers,
screenshots and recording, lock screen, theme picker and settings).

## Install

Download the package for your distro below, then:

| Distro | Command |
|---|---|
| Arch Linux (and Manjaro, EndeavourOS) | `sudo pacman -U ./blisswm-*-x86_64.pkg.tar.zst` |
| Debian 13 (trixie) | `sudo apt install ./blisswm_*_amd64.deb` |
| Fedora 44 or 45 | `sudo dnf install ./blisswm-*.fc44.x86_64.rpm` (or `fc45`) |

On Ubuntu, Debian testing or another distro, build from source (below): the
`.deb` is made for Debian 13's libraries.

Then log out and pick **blisswm** on your login screen. Mod is Super:
Mod+Return opens a terminal, Mod+d the launcher, Mod+/ lists every keybind,
Mod+comma opens Settings, Mod+Shift+e quits.

wlroots 0.20 and SceneFX 0.5 come bundled (in `/usr/lib/blisswm`, used only
by blisswm), as do the two fonts the bar draws with, so nothing else needs
installing by hand. The package recommends a terminal (alacritty), clipboard,
notification, sound, network and screen-sharing tools; install those your
distro didn't pull in for the bar's panels to work.

`SHA256SUMS` lists each file's checksum.
