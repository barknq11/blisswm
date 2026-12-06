#!/bin/sh
# Build and install blisswm and its suite on Debian/Ubuntu, Arch or Fedora.
#
#   ./install.sh               everything, asking before each sudo step
#   ./install.sh --yes         don't ask
#   ./install.sh --no-fonts    skip the two fonts the suite draws with
#   ./install.sh --prefix DIR  install under DIR (default /usr/local)
#
# blisswm needs wlroots 0.20 and SceneFX 0.5. Where the distro packages
# those exact versions they're used; otherwise they're built from their
# release tags and installed under the same prefix.

set -eu

PREFIX=/usr/local
YES=0
FONTS=1
WLROOTS_TAG=0.20.2
SCENEFX_TAGS="0.5.0 0.5"
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR=${XDG_CACHE_HOME:-$HOME/.cache}/blisswm-build

while [ $# -gt 0 ]; do
	case "$1" in
	--yes|-y) YES=1 ;;
	--no-fonts) FONTS=0 ;;
	--prefix) PREFIX=$2; shift ;;
	-h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) echo "unknown option: $1" >&2; exit 1 ;;
	esac
	shift
done

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[33m!! %s\033[0m\n' "$*" >&2; }
die() { printf '\033[31m!! %s\033[0m\n' "$*" >&2; exit 1; }

ask() {
	[ "$YES" = 1 ] && return 0
	printf '%s [Y/n] ' "$1"
	read -r answer </dev/tty || return 1
	case "$answer" in [nN]*) return 1 ;; esac
}

if [ "$(id -u)" = 0 ]; then
	SUDO=""
else
	command -v sudo >/dev/null || die "this needs sudo (or run it as root)"
	SUDO=sudo
fi

# ---- which distro ----

[ -r /etc/os-release ] || die "can't tell which distro this is (/etc/os-release is missing)"
. /etc/os-release
FAMILY=""
for id in ${ID:-} ${ID_LIKE:-}; do
	case "$id" in
	debian|ubuntu) FAMILY=debian ;;
	arch|archlinux) FAMILY=arch ;;
	fedora|rhel|centos) FAMILY=fedora ;;
	esac
	[ -n "$FAMILY" ] && break
done
[ -n "$FAMILY" ] || die "${PRETTY_NAME:-this distro} isn't one I know; see the README for the dependencies"
say "${PRETTY_NAME:-$ID}: using the $FAMILY recipe"

# Packages that exist in this distro's repositories, of those given
available() {
	for p in "$@"; do
		case "$FAMILY" in
		debian) apt-cache show "$p" >/dev/null 2>&1 && echo "$p" ;;
		arch) pacman -Si "$p" >/dev/null 2>&1 && echo "$p" ;;
		fedora) dnf -q info "$p" >/dev/null 2>&1 && echo "$p" ;;
		esac
	done
	return 0
}

install_pkgs() {
	[ $# -gt 0 ] || return 0
	case "$FAMILY" in
	debian) $SUDO apt-get install -y --no-install-recommends "$@" ;;
	# A full upgrade along with it: Arch doesn't do partial upgrades
	arch) $SUDO pacman -Syu --needed --noconfirm "$@" ;;
	fedora) $SUDO dnf install -y "$@" ;;
	esac
}

# ---- packages ----

case "$FAMILY" in
debian)
	BUILD="build-essential git pkgconf meson ninja-build cmake
		libwayland-dev wayland-protocols libxkbcommon-dev libinput-dev libpixman-1-dev
		libdrm-dev libgbm-dev libegl-dev libgles-dev libseat-dev hwdata libdisplay-info-dev
		liblcms2-dev libxcb1-dev libxcb-icccm4-dev libxcb-composite0-dev libxcb-res0-dev
		libxcb-xfixes0-dev libxcb-render0-dev libxcb-ewmh-dev libxcb-xinput-dev libxcb-dri3-dev
		libxcb-present-dev libxcb-shm0-dev libxcb-errors-dev libxcb-render-util0-dev
		libcairo2-dev libpango1.0-dev librsvg2-dev libgdk-pixbuf-2.0-dev libsystemd-dev
		libpam0g-dev libicu-dev"
	WLROOTS_PKGS="libwlroots-0.20-dev"
	SCENEFX_PKGS="libscenefx-dev libscenefx-0.5"
	RUNTIME="xwayland seatd wl-clipboard libnotify-bin pulseaudio-utils ddcutil network-manager
		xdg-desktop-portal-wlr xdg-desktop-portal-gtk rofi alacritty"
	FONT_PKGS="fonts-noto-core"
	;;
arch)
	BUILD="base-devel git pkgconf meson ninja cmake wayland wayland-protocols libxkbcommon
		libinput pixman libdrm mesa seatd hwdata libdisplay-info lcms2 libxcb xcb-util-wm
		xcb-util-errors xcb-util-renderutil cairo pango librsvg gdk-pixbuf2 systemd-libs pam icu"
	WLROOTS_PKGS="wlroots0.20"
	SCENEFX_PKGS="scenefx0.5 scenefx"
	RUNTIME="xorg-xwayland wl-clipboard libnotify libpulse ddcutil networkmanager
		xdg-desktop-portal-wlr xdg-desktop-portal-gtk rofi alacritty"
	FONT_PKGS="ttf-jetbrains-mono-nerd noto-fonts"
	;;
fedora)
	BUILD="gcc make git pkgconf-pkg-config meson ninja-build cmake wayland-devel
		wayland-protocols-devel libxkbcommon-devel libinput-devel pixman-devel libdrm-devel
		mesa-libgbm-devel mesa-libEGL-devel mesa-libGLES-devel libseat-devel hwdata
		libdisplay-info-devel lcms2-devel libxcb-devel xcb-util-wm-devel xcb-util-errors-devel
		xcb-util-renderutil-devel xorg-x11-server-Xwayland-devel hwdata-devel
		cairo-devel pango-devel librsvg2-devel gdk-pixbuf2-devel systemd-devel pam-devel libicu-devel"
	WLROOTS_PKGS="wlroots0.20-devel wlroots-devel"
	SCENEFX_PKGS="scenefx0.5-devel scenefx-devel"
	RUNTIME="xorg-x11-server-Xwayland wl-clipboard libnotify pulseaudio-utils ddcutil
		NetworkManager xdg-desktop-portal-wlr xdg-desktop-portal-gtk rofi alacritty"
	FONT_PKGS="google-noto-kufi-arabic-fonts"
	;;
esac

if ask "Install the build dependencies with $FAMILY's package manager?"; then
	say "build dependencies"
	[ "$FAMILY" = debian ] && $SUDO apt-get update -q
	[ "$FAMILY" = arch ] && $SUDO pacman -Sy --noconfirm >/dev/null
	# Some names don't exist on every release; install the ones that do
	# shellcheck disable=SC2046
	install_pkgs $(available $BUILD)
	# shellcheck disable=SC2046
	install_pkgs $(available $WLROOTS_PKGS $SCENEFX_PKGS) || true
fi

# ---- wlroots 0.20 and SceneFX 0.5, from source if the distro lacks them ----

# Where meson puts libraries under the prefix differs per distro
for d in "$PREFIX/lib/x86_64-linux-gnu" "$PREFIX/lib64" "$PREFIX/lib"; do
	PKG_CONFIG_PATH="$d/pkgconfig:${PKG_CONFIG_PATH:-}"
done
PKG_CONFIG_PATH="$PREFIX/share/pkgconfig:$PKG_CONFIG_PATH"
export PKG_CONFIG_PATH

build_meson() {
	name=$1 url=$2 tags=$3
	shift 3
	mkdir -p "$BUILD_DIR"
	src="$BUILD_DIR/$name"
	rm -rf "$src"
	for tag in $tags; do
		if git clone -q --depth 1 --branch "$tag" "$url" "$src" 2>/dev/null; then
			say "$name $tag from $url"
			meson setup "$src/build" "$src" --prefix "$PREFIX" --buildtype release "$@"
			ninja -C "$src/build"
			$SUDO ninja -C "$src/build" install
			return 0
		fi
	done
	die "couldn't fetch $name ($tags) from $url"
}

needs_ldconfig=0
if ! pkg-config --exists 'wlroots-0.20'; then
	say "wlroots 0.20 isn't packaged here: building it"
	build_meson wlroots https://gitlab.freedesktop.org/wlroots/wlroots.git "$WLROOTS_TAG" \
		-Dexamples=false -Dbackends=drm,libinput,x11 -Drenderers=gles2 -Dallocators=gbm \
		-Dxwayland=enabled -Dsession=enabled
	needs_ldconfig=1
fi
if ! pkg-config --exists 'scenefx-0.5'; then
	say "SceneFX 0.5 isn't packaged here: building it"
	build_meson scenefx https://github.com/wlrfx/scenefx.git "$SCENEFX_TAGS" -Dexamples=false
	needs_ldconfig=1
fi
if [ "$needs_ldconfig" = 1 ]; then
	# Make sure the new libraries are found at run time
	for d in "$PREFIX/lib/x86_64-linux-gnu" "$PREFIX/lib64" "$PREFIX/lib"; do
		[ -d "$d" ] && echo "$d"
	done | $SUDO tee /etc/ld.so.conf.d/blisswm.conf >/dev/null
	$SUDO ldconfig
fi
pkg-config --exists 'wlroots-0.20 scenefx-0.5' || die "wlroots 0.20 or SceneFX 0.5 still missing"

# ---- blisswm ----

say "building blisswm"
make -C "$HERE" -j"$(nproc)" PREFIX="$PREFIX"
say "installing blisswm to $PREFIX"
$SUDO make -C "$HERE" install PREFIX="$PREFIX"

# ---- what the suite calls at run time ----

if ask "Install the tools the suite uses (Xwayland, clipboard, notifications, sound, brightness, network, portals, rofi, alacritty)?"; then
	# shellcheck disable=SC2046
	install_pkgs $(available $RUNTIME)
fi

# ---- fonts ----

# A .woff/.woff2 copy doesn't count: Pango (1.58+) won't draw with wrapped
# fonts, so the bar would show the wrong icons
have_font() { fc-list ":family=$1" file 2>/dev/null | grep -qv '\.woff2\?: *$'; }

if [ "$FONTS" = 1 ] && { ! have_font "JetBrainsMono Nerd Font" || ! have_font "Material Symbols Outlined"; }; then
	if ask "Install the fonts the suite draws with (JetBrainsMono Nerd Font, Material Symbols Outlined) for your user?"; then
		fonts="${XDG_DATA_HOME:-$HOME/.local/share}/fonts/blisswm"
		mkdir -p "$fonts"
		if ! have_font "JetBrainsMono Nerd Font"; then
			if [ -n "$FONT_PKGS" ]; then
				# shellcheck disable=SC2086
				install_pkgs $(available $FONT_PKGS) || true
			fi
			if ! have_font "JetBrainsMono Nerd Font"; then
				say "JetBrainsMono Nerd Font from the Nerd Fonts releases"
				curl -fsSL https://github.com/ryanoasis/nerd-fonts/releases/latest/download/JetBrainsMono.tar.xz |
					tar -xJ -C "$fonts" --wildcards '*.ttf'
			fi
		fi
		if ! have_font "Material Symbols Outlined"; then
			say "Material Symbols Outlined from Google's material-design-icons"
			curl -fsSL -o "$fonts/MaterialSymbolsOutlined.ttf" \
				'https://github.com/google/material-design-icons/raw/master/variablefont/MaterialSymbolsOutlined%5BFILL,GRAD,opsz,wght%5D.ttf'
		fi
		fc-cache -f "$fonts" >/dev/null
	fi
fi

# ---- done ----

say "done"
cat <<EOF

blisswm is installed under $PREFIX and on your login screen as "blisswm".

  - Copy the default config to start your own:
      mkdir -p ~/.config/blisswm && cp $HERE/config/blisswm.conf ~/.config/blisswm/
  - In it, Mod is Super: Mod+Return terminal, Mod+d launcher, Mod+Shift+e quits.
  - Brightness through DDC/CI needs access to /dev/i2c-*: add yourself to the
    i2c group (sudo usermod -aG i2c \$USER) if your distro has one.

EOF
