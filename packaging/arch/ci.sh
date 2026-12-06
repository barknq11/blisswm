#!/bin/sh
# Build blisswm-VERSION-1-x86_64.pkg.tar.zst into dist/, in an archlinux
# container as root: makepkg runs as a separate user, from a tarball of
# this checkout in place of the release download
set -eu
HERE=$(cd "$(dirname "$0")/../.." && pwd)
cd "$HERE"
VERSION=${VERSION:-$(sed -n 's/^VERSION *?*= *//p' Makefile)}

pacman -Syu --noconfirm --needed base-devel git curl meson ninja wayland-protocols hwdata pkgconf \
	wayland libxkbcommon libinput pixman libdrm mesa libglvnd seatd libdisplay-info lcms2 libxcb \
	xcb-util-wm xcb-util-errors xcb-util-renderutil cairo pango librsvg gdk-pixbuf2 glib2 systemd-libs pam icu \
	xorg-xwayland fontconfig

WORK=$(mktemp -d)
cp packaging/arch/PKGBUILD packaging/arch/blisswm.install "$WORK/"
sed -i "s/^pkgver=.*/pkgver=$VERSION/" "$WORK/PKGBUILD"
tar --exclude=./build --exclude=./dist --exclude=./pkgwork --exclude=./.git --transform "s|^\.|blisswm-$VERSION|" \
	-czf "$WORK/blisswm-$VERSION.tar.gz" .
id builder >/dev/null 2>&1 || useradd -m builder
chown -R builder "$WORK"
su builder -c "cd '$WORK' && makepkg --noconfirm --nodeps -f"
mkdir -p dist
cp "$WORK"/blisswm-*.pkg.tar.zst dist/
ls dist/*.pkg.tar.zst
