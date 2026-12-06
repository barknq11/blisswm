#!/bin/sh
# Build blisswm_VERSION_amd64.deb into dist/, on Debian 13 (trixie) or newer,
# or Ubuntu 25.10 or newer, as root (a CI container)
set -eu
HERE=$(cd "$(dirname "$0")/../.." && pwd)
cd "$HERE"
VERSION=${VERSION:-$(sed -n 's/^VERSION *?*= *//p' Makefile)}

export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q --no-install-recommends \
	build-essential git curl bison ca-certificates xz-utils pkgconf meson ninja-build cmake dpkg-dev \
	libwayland-dev wayland-protocols libexpat1-dev libffi-dev libxml2-dev \
	libxkbcommon-dev libinput-dev libpixman-1-dev libdrm-dev libgbm-dev libegl-dev libgles-dev \
	libseat-dev hwdata libdisplay-info-dev liblcms2-dev libxcb1-dev libxcb-icccm4-dev \
	libxcb-composite0-dev libxcb-res0-dev libxcb-xfixes0-dev libxcb-render0-dev libxcb-ewmh-dev \
	libxcb-xinput-dev libxcb-dri3-dev libxcb-present-dev libxcb-shm0-dev libxcb-errors-dev \
	libxcb-render-util0-dev \
	libcairo2-dev libpango1.0-dev librsvg2-dev libgdk-pixbuf-2.0-dev libsystemd-dev \
	libpam0g-dev libicu-dev xwayland

WORK=${WORK:-$HERE/pkgwork}
STAGE="$WORK/deb"
rm -rf "$STAGE"
WORK="$WORK" packaging/build.sh "$STAGE"

# What the programs link against, as package names; the bundled libraries
# are ours, so they're left out
mkdir -p "$WORK/shlibs/debian"
printf 'Source: blisswm\n\nPackage: blisswm\nArchitecture: any\n' > "$WORK/shlibs/debian/control"
bins=$(find "$STAGE/usr/bin" "$STAGE/usr/lib/blisswm" -type f -perm -u+x -exec sh -c \
	'head -c4 "$1" | grep -q ELF && echo "$1"' _ {} \;)
depends=$(cd "$WORK/shlibs" && dpkg-shlibdeps -O --ignore-missing-info \
	-l"$STAGE/usr/lib/blisswm" $bins 2>/dev/null | sed -n 's/^shlibs:Depends=//p')

mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: blisswm
Version: $VERSION
Architecture: amd64
Maintainer: barknq11 <138164480+barknq11@users.noreply.github.com>
Installed-Size: $(du -sk --exclude=DEBIAN "$STAGE" | cut -f1)
Depends: ${depends}, xwayland
Recommends: alacritty, wl-clipboard, libnotify-bin, pulseaudio-utils, network-manager, xdg-desktop-portal-wlr, xdg-desktop-portal-gtk, ddcutil, seatd
Section: x11
Priority: optional
Homepage: https://github.com/barknq11/blisswm
Description: dynamic tiling Wayland compositor, with its own bar and tools
 blisswm is a minimal, fast, dynamic tiling Wayland compositor built on
 wlroots, with square corners and quiet colours. It comes with its suite:
 a bar, notifications, a launcher, wallpapers, screenshots and recording,
 a lock screen, a theme picker and a settings app.
CONTROL
echo /etc/pam.d/blisslock > "$STAGE/DEBIAN/conffiles"
cat > "$STAGE/DEBIAN/postinst" <<'POST'
#!/bin/sh
set -e
command -v fc-cache >/dev/null && fc-cache -f /usr/share/fonts/blisswm || true
POST
chmod 755 "$STAGE/DEBIAN/postinst"

mkdir -p dist
dpkg-deb --root-owner-group -Zxz --build "$STAGE" "dist/blisswm_${VERSION}_amd64.deb"
echo "dist/blisswm_${VERSION}_amd64.deb"
