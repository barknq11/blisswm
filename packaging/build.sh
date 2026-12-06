#!/bin/sh
# Build blisswm for a package: everything installed under DESTDIR with the
# prefix /usr, ready for makepkg, rpmbuild or dpkg-deb to wrap.
#
#   packaging/build.sh DESTDIR
#
# Distros don't ship wlroots 0.20 and SceneFX 0.5 (not those exact versions,
# not all of them), so they're built here and bundled privately in
# /usr/lib/blisswm, which only blisswm's programs look in (their rpath). The
# same goes for libwayland, libdrm, xkbcommon and pixman, each only when the
# distro's is older than wlroots needs (Debian 13).
# Nothing else on the system sees them, so they can't clash with anything.
#
# The two fonts the suite draws with (JetBrainsMono Nerd Font and Material
# Symbols Outlined) go in /usr/share/fonts/blisswm with their licenses.
#
# Needs network access (git, curl) unless SOURCES points at a directory that
# already has wlroots/, scenefx/, wayland/ checkouts and fonts/.

set -eu

DESTDIR=$(realpath -m "${1:?usage: packaging/build.sh DESTDIR}")
HERE=$(cd "$(dirname "$0")/.." && pwd)
WORK=${WORK:-$HERE/pkgwork}
SOURCES=${SOURCES:-$WORK/src}
JOBS=${JOBS:-$(nproc)}

WLROOTS_TAG=0.20.2
SCENEFX_TAG=0.5
WAYLAND_TAG=1.24.0
WAYLAND_PROTOCOLS_TAG=1.47
LIBDRM_TAG=libdrm-2.4.131
XKBCOMMON_TAG=xkbcommon-1.8.1
PIXMAN_TAG=pixman-0.46.4
NERD_FONTS_TAG=v3.4.0
MATERIAL_URL='https://github.com/google/material-design-icons/raw/master/variablefont/MaterialSymbolsOutlined%5BFILL,GRAD,opsz,wght%5D.ttf'

LIBDIR=/usr/lib/blisswm
say() { printf '\033[1m==> %s\033[0m\n' "$*"; }

mkdir -p "$WORK" "$SOURCES" "$DESTDIR"

fetch() { # name url tag
	[ -d "$SOURCES/$1" ] && return 0
	say "fetching $1 $3"
	git clone -q --depth 1 --branch "$3" "$2" "$SOURCES/$1"
}

# The bundled libraries, compiled against what's in DESTDIR so far: their
# .pc files say prefix=/usr, so a copy pointing into DESTDIR is what the
# next one builds with
PC="$WORK/pkgconfig"
mkdir -p "$PC"
export PKG_CONFIG_PATH="$PC${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

refresh_pc() {
	for f in "$DESTDIR$LIBDIR"/pkgconfig/*.pc "$DESTDIR"/usr/share/pkgconfig/wayland-*.pc; do
		[ -e "$f" ] || continue
		sed "s|^prefix=/usr|prefix=$DESTDIR/usr|" "$f" > "$PC/$(basename "$f")"
	done
}

build_meson() { # name, meson options...
	name=$1
	shift
	say "building $name"
	rm -rf "$WORK/$name-build"
	# Data-only projects (wayland-protocols) have no C to link
	link=""
	[ "$name" = wayland-protocols ] ||
		link="-Dc_link_args=-Wl,-rpath,$LIBDIR -Wl,-rpath-link,$DESTDIR$LIBDIR -L$DESTDIR$LIBDIR"
	meson setup "$WORK/$name-build" "$SOURCES/$name" --prefix /usr --libdir lib/blisswm \
		--includedir include/blisswm --buildtype release --wrap-mode nodownload \
		${link:+"$link"} "$@"
	ninja -C "$WORK/$name-build" -j "$JOBS"
	DESTDIR="$DESTDIR" ninja -C "$WORK/$name-build" install
	refresh_pc
}

# ---- what wlroots 0.20 needs newer than some distros have ----

# needs PC-NAME MIN-VERSION: is it missing or older?
needs() {
	! pkg-config --atleast-version="$2" "$1"
}

if needs wayland-server 1.24; then
	fetch wayland https://gitlab.freedesktop.org/wayland/wayland.git "$WAYLAND_TAG"
	build_meson wayland -Ddocumentation=false -Dtests=false -Ddtd_validation=false
fi
if needs wayland-protocols 1.47; then
	fetch wayland-protocols https://gitlab.freedesktop.org/wayland/wayland-protocols.git \
		"$WAYLAND_PROTOCOLS_TAG"
	build_meson wayland-protocols -Dtests=false
fi
if needs libdrm 2.4.129; then
	fetch libdrm https://gitlab.freedesktop.org/mesa/drm.git "$LIBDRM_TAG"
	# Just the core library: the GPU drivers' own ones stay the system's
	build_meson libdrm -Dtests=false -Dman-pages=disabled -Dvalgrind=disabled \
		-Dcairo-tests=disabled -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled \
		-Dnouveau=disabled -Dvmwgfx=disabled -Domap=disabled -Dexynos=disabled \
		-Dfreedreno=disabled -Dtegra=disabled -Dvc4=disabled -Detnaviv=disabled
fi
if needs xkbcommon 1.8.0; then
	fetch libxkbcommon https://github.com/xkbcommon/libxkbcommon.git "$XKBCOMMON_TAG"
	build_meson libxkbcommon -Denable-docs=false -Denable-tools=false -Denable-x11=false \
		-Denable-wayland=false -Denable-bash-completion=false \
		-Dxkb-config-root=/usr/share/X11/xkb -Dx-locale-root=/usr/share/X11/locale
fi
if needs pixman-1 0.46.0; then
	fetch pixman https://gitlab.freedesktop.org/pixman/pixman.git "$PIXMAN_TAG"
	build_meson pixman -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled
fi

# ---- wlroots and SceneFX ----

fetch wlroots https://gitlab.freedesktop.org/wlroots/wlroots.git "$WLROOTS_TAG"
build_meson wlroots -Dexamples=false -Dbackends=drm,libinput,x11 -Drenderers=gles2 \
	-Dallocators=gbm -Dxwayland=enabled -Dsession=enabled
fetch scenefx https://github.com/wlrfx/scenefx.git "$SCENEFX_TAG"
build_meson scenefx -Dexamples=false

# ---- blisswm ----

say "building blisswm"
# Never binaries left from a build without the rpath
make -C "$HERE" clean
RPATH="-Wl,-rpath,$LIBDIR -Wl,-rpath-link,$DESTDIR$LIBDIR -L$DESTDIR$LIBDIR"
make -C "$HERE" -j "$JOBS" PREFIX=/usr LDFLAGS="${LDFLAGS:-} $RPATH"
make -C "$HERE" install PREFIX=/usr DESTDIR="$DESTDIR"

# ---- fonts ----

mkdir -p "$SOURCES/fonts"
if [ ! -f "$SOURCES/fonts/JetBrainsMonoNerdFont-Regular.ttf" ]; then
	say "fetching JetBrainsMono Nerd Font $NERD_FONTS_TAG"
	curl -fsSL "https://github.com/ryanoasis/nerd-fonts/releases/download/$NERD_FONTS_TAG/JetBrainsMono.tar.xz" |
		tar -xJ -C "$SOURCES/fonts" --wildcards 'JetBrainsMonoNerdFont-Regular.ttf' \
			'JetBrainsMonoNerdFont-Bold.ttf' 'OFL.txt' '*LICENSE*' 2>/dev/null || true
	[ -f "$SOURCES/fonts/JetBrainsMonoNerdFont-Regular.ttf" ] ||
		{ echo "couldn't get JetBrainsMono Nerd Font" >&2; exit 1; }
fi
if [ ! -f "$SOURCES/fonts/MaterialSymbolsOutlined.ttf" ]; then
	say "fetching Material Symbols Outlined"
	curl -fsSL -o "$SOURCES/fonts/MaterialSymbolsOutlined.ttf" "$MATERIAL_URL"
fi
FONTS="$DESTDIR/usr/share/fonts/blisswm"
install -Dm644 "$SOURCES/fonts/JetBrainsMonoNerdFont-Regular.ttf" "$FONTS/JetBrainsMonoNerdFont-Regular.ttf"
install -Dm644 "$SOURCES/fonts/JetBrainsMonoNerdFont-Bold.ttf" "$FONTS/JetBrainsMonoNerdFont-Bold.ttf"
install -Dm644 "$SOURCES/fonts/MaterialSymbolsOutlined.ttf" "$FONTS/MaterialSymbolsOutlined.ttf"

# ---- what the package carries besides ----

DOC="$DESTDIR/usr/share/licenses/blisswm"
install -Dm644 "$HERE/LICENSE" "$DOC/LICENSE"
install -Dm644 "$SOURCES/wlroots/LICENSE" "$DOC/wlroots.LICENSE"
install -Dm644 "$SOURCES/scenefx/LICENSE" "$DOC/scenefx.LICENSE"
for lib in wayland libdrm libxkbcommon pixman; do
	[ -d "$WORK/$lib-build" ] || continue
	for f in COPYING LICENSE; do
		if [ -f "$SOURCES/$lib/$f" ]; then
			install -Dm644 "$SOURCES/$lib/$f" "$DOC/$lib.$f"
		fi
	done
done
if [ -f "$SOURCES/fonts/OFL.txt" ]; then
	install -Dm644 "$SOURCES/fonts/OFL.txt" "$DOC/JetBrainsMonoNerdFont.OFL"
else
	printf 'JetBrains Mono (and its Nerd Font build) is under the SIL Open Font License 1.1:\n%s\n' \
		'https://openfontlicense.org' > "$DOC/JetBrainsMonoNerdFont.OFL"
fi
printf 'Material Symbols are by Google, under the Apache License 2.0:\n%s\n' \
	'https://www.apache.org/licenses/LICENSE-2.0' > "$DOC/MaterialSymbols.LICENSE"
install -Dm644 "$HERE/README.md" "$DESTDIR/usr/share/doc/blisswm/README.md"

# Headers, .pc files and the scanner were only for building
rm -rf "$DESTDIR/usr/include" "$DESTDIR$LIBDIR/pkgconfig" "$DESTDIR/usr/share/pkgconfig" \
	"$DESTDIR/usr/share/aclocal" "$DESTDIR/usr/share/wayland" "$DESTDIR/usr/bin/wayland-scanner" \
	"$DESTDIR/usr/share/wayland-protocols" "$DESTDIR/usr/share/libdrm"
find "$DESTDIR$LIBDIR" -name '*.a' -delete

say "built into $DESTDIR"
