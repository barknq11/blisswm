Name:           blisswm
Version:        0.1.0
Release:        1%{?dist}
Summary:        Dynamic tiling Wayland compositor, with its own bar, launcher, lock screen and settings
License:        MIT
URL:            https://github.com/barknq11/blisswm
Source0:        %{url}/archive/v%{version}/%{name}-%{version}.tar.gz

# wlroots 0.20 and SceneFX 0.5 are built along and bundled in /usr/lib/blisswm,
# where only blisswm's programs look (their rpath)
%global debug_package %{nil}
%global __brp_check_rpaths %{nil}
%global __requires_exclude ^lib(wlroots-0\.20|scenefx-0\.5)\.so.*$
%global __provides_exclude_from ^/usr/lib/blisswm/.*$

BuildRequires:  gcc make git curl xz pkgconf-pkg-config meson ninja-build cmake hwdata hwdata-devel
BuildRequires:  wayland-devel wayland-protocols-devel libxkbcommon-devel libinput-devel
BuildRequires:  pixman-devel libdrm-devel mesa-libgbm-devel mesa-libEGL-devel mesa-libGLES-devel
BuildRequires:  libseat-devel libdisplay-info-devel lcms2-devel libxcb-devel xcb-util-wm-devel xcb-util-renderutil-devel
BuildRequires:  xcb-util-errors-devel cairo-devel pango-devel librsvg2-devel gdk-pixbuf2-devel
BuildRequires:  systemd-devel pam-devel libicu-devel expat-devel libffi-devel libxml2-devel
BuildRequires:  xorg-x11-server-Xwayland-devel
Requires:       xorg-x11-server-Xwayland fontconfig
Recommends:     alacritty wl-clipboard libnotify pulseaudio-utils NetworkManager
Recommends:     xdg-desktop-portal-wlr xdg-desktop-portal-gtk ddcutil

%description
blisswm is a minimal, fast, dynamic tiling Wayland compositor built on wlroots,
with square corners and quiet colours. It comes with its suite: a bar,
notifications, a launcher, wallpapers, screenshots and recording, a lock
screen, a theme picker and a settings app.

%prep
%autosetup -n %{name}-%{version}

%build
WORK=%{_builddir}/work packaging/build.sh %{_builddir}/stage

%install
cp -a %{_builddir}/stage/. %{buildroot}/

%post
fc-cache -f /usr/share/fonts/blisswm >/dev/null 2>&1 || :

%files
/usr/bin/*
/usr/lib/blisswm
%config(noreplace) /etc/pam.d/blisslock
/usr/share/blisswm
/usr/share/applications/blisssettings.desktop
/usr/share/wayland-sessions/blisswm.desktop
/usr/share/xdg-desktop-portal/blisswm-portals.conf
/usr/share/fonts/blisswm
/usr/share/licenses/blisswm
/usr/share/doc/blisswm

%changelog
* Mon Dec 07 2026 barknq11 <138164480+barknq11@users.noreply.github.com> - 0.1.0-1
- First release
