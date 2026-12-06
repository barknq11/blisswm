VERSION    = 0.1.0
PREFIX    ?= /usr/local
BINDIR    ?= $(PREFIX)/bin
# SDDM and GDM only look here, whatever the prefix
WAYLAND_SESSIONS_DIR ?= /usr/share/wayland-sessions
PKG_CONFIG ?= pkg-config

# scenefx first: its wlr_scene_* must win over the ones in wlroots
PKGS = scenefx-0.5 wlroots-0.20 wayland-server xkbcommon libinput xcb xcb-icccm

CFLAGS ?= -O2 -g
# Yours (or the distro's packaging flags), for every program
USER_CFLAGS := $(CFLAGS)
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          -DWLR_USE_UNSTABLE -D_POSIX_C_SOURCE=200809L -DBLISSWM_VERSION=\"$(VERSION)\" -DBLISSWM_DATADIR=\"$(PREFIX)/share/blisswm\" -Ibuild -Isrc \
          $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS  += $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm

WAYLAND_PROTOCOLS = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WAYLAND_SCANNER   = $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)

# Generated server headers for protocols wlroots doesn't ship enum headers for
PROTO_HEADERS = build/wlr-layer-shell-unstable-v1-protocol.h \
                build/wlr-output-power-management-unstable-v1-protocol.h
GEN_HEADERS = build/default_config.h
SRCS = $(wildcard src/*.c)
OBJS = $(SRCS:src/%.c=build/%.o)

all: blisswm blissctl blissbar blissnotify blisslaunch blisswall blissshot blisslock blisstheme \
     blisssettings

# ---- the suite ----

SUITE_PKGS = wayland-client cairo pangocairo libsystemd librsvg-2.0 xkbcommon gdk-pixbuf-2.0
SUITE_CFLAGS = -std=c11 -Wall -Wextra -Wno-unused-parameter $(USER_CFLAGS) -Ibuild/suite \
               $(shell $(PKG_CONFIG) --cflags $(SUITE_PKGS))
SUITE_LIBS = $(shell $(PKG_CONFIG) --libs $(SUITE_PKGS)) -lm
SUITE_COMMON = $(wildcard suite/common/*.c)
SUITE_COMMON_H = $(wildcard suite/common/*.h)

# Client side of the protocols the bar speaks; cursor-shape pulls in the
# tablet interfaces, and layer-shell the xdg ones
SUITE_PROTOCOLS = wlr-layer-shell-unstable-v1 xdg-shell cursor-shape-v1 tablet-v2 xdg-activation-v1 \
                  wlr-screencopy-unstable-v1 ext-session-lock-v1
SUITE_PROTO_H = $(SUITE_PROTOCOLS:%=build/suite/%-client-protocol.h)
SUITE_PROTO_C = $(SUITE_PROTOCOLS:%=build/suite/%-protocol.c)

BLISSBAR_SRCS = $(wildcard suite/blissbar/*.c)

blissbar: $(BLISSBAR_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
          suite/blissbar/bar.h $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) $(shell $(PKG_CONFIG) --cflags icu-i18n) $(LDFLAGS) -o $@ \
		$(BLISSBAR_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_C) $(SUITE_LIBS) \
		$(shell $(PKG_CONFIG) --libs icu-i18n)

BLISSNOTIFY_SRCS = $(wildcard suite/blissnotify/*.c)

blissnotify: $(BLISSNOTIFY_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
             suite/blissnotify/notify.h $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) $(LDFLAGS) -o $@ $(BLISSNOTIFY_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS)

BLISSLAUNCH_SRCS = $(wildcard suite/blisslaunch/*.c)

blisslaunch: $(BLISSLAUNCH_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
             suite/blisslaunch/launch.h $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) $(LDFLAGS) -o $@ $(BLISSLAUNCH_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS)

BLISSWALL_SRCS = $(wildcard suite/blisswall/*.c)

blisswall: $(BLISSWALL_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
           $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) -pthread $(LDFLAGS) -o $@ $(BLISSWALL_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS)

BLISSSHOT_SRCS = $(wildcard suite/blissshot/*.c)

blissshot: $(BLISSSHOT_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
           $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) $(LDFLAGS) -o $@ $(BLISSSHOT_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS)

BLISSTHEME_SRCS = $(wildcard suite/blisstheme/*.c)

blisstheme: $(BLISSTHEME_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
            $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) $(LDFLAGS) -o $@ $(BLISSTHEME_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS)

BLISSSETTINGS_SRCS = $(wildcard suite/blisssettings/*.c) suite/blisstheme/cursors.c

blisssettings: $(BLISSSETTINGS_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
               suite/blisssettings/settings.h $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) $(LDFLAGS) -o $@ $(BLISSSETTINGS_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS)

BLISSLOCK_SRCS = $(wildcard suite/blisslock/*.c)

blisslock: $(BLISSLOCK_SRCS) $(SUITE_COMMON) $(SUITE_PROTO_H) $(SUITE_PROTO_C) \
           suite/blisslock/lock.h $(SUITE_COMMON_H) Makefile
	$(CC) $(SUITE_CFLAGS) -pthread $(LDFLAGS) -o $@ $(BLISSLOCK_SRCS) $(SUITE_COMMON) \
		$(SUITE_PROTO_C) $(SUITE_LIBS) -lpam

build/suite/wlr-layer-shell-unstable-v1.xml: protocols/wlr-layer-shell-unstable-v1.xml | build/suite
	cp $< $@
build/suite/wlr-screencopy-unstable-v1.xml: protocols/wlr-screencopy-unstable-v1.xml | build/suite
	cp $< $@
build/suite/ext-session-lock-v1.xml: | build/suite
	cp $(WAYLAND_PROTOCOLS)/staging/ext-session-lock/ext-session-lock-v1.xml $@
build/suite/xdg-shell.xml: | build/suite
	cp $(WAYLAND_PROTOCOLS)/stable/xdg-shell/xdg-shell.xml $@
build/suite/cursor-shape-v1.xml: | build/suite
	cp $(WAYLAND_PROTOCOLS)/staging/cursor-shape/cursor-shape-v1.xml $@
build/suite/xdg-activation-v1.xml: | build/suite
	cp $(WAYLAND_PROTOCOLS)/staging/xdg-activation/xdg-activation-v1.xml $@
build/suite/tablet-v2.xml: | build/suite
	cp $(WAYLAND_PROTOCOLS)/stable/tablet/tablet-v2.xml $@
build/suite/%-client-protocol.h: build/suite/%.xml
	$(WAYLAND_SCANNER) client-header $< $@
build/suite/%-protocol.c: build/suite/%.xml
	$(WAYLAND_SCANNER) private-code $< $@
build/suite:
	mkdir -p build/suite

# ---- the compositor ----

blisswm: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

build/%.o: src/%.c src/blisswm.h $(PROTO_HEADERS) $(GEN_HEADERS) | build
	$(CC) $(CFLAGS) -c -o $@ $<

blissctl: tools/blissctl.c
	$(CC) -std=c11 -Wall -Wextra $(USER_CFLAGS) $(LDFLAGS) -o $@ $<

# The shipped config doubles as the built-in defaults
build/default_config.h: config/blisswm.conf | build
	{ printf 'static const char default_config[] =\n'; \
	  sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
	  printf ';\n'; } > $@

build/%-protocol.h: protocols/%.xml | build
	$(WAYLAND_SCANNER) server-header $< $@

build:
	mkdir -p build

# Try this build in a window inside your session: Alt is the modifier there,
# and the suite programs come from this tree. Close the window to quit.
try: all
	env -u BLISSWM_SOCKET PATH="$(CURDIR):$$PATH" ./blisswm

clean:
	rm -rf build blisswm blissctl blissbar blissnotify blisslaunch blisswall blissshot blisslock blisstheme \
		blisssettings

install: blisswm blissctl blissbar blissnotify blisslaunch blisswall blissshot blisslock blisstheme \
         blisssettings
	install -Dm755 blisswm $(DESTDIR)$(BINDIR)/blisswm
	install -Dm755 blissctl $(DESTDIR)$(BINDIR)/blissctl
	install -Dm755 blissbar $(DESTDIR)$(BINDIR)/blissbar
	install -Dm755 blissnotify $(DESTDIR)$(BINDIR)/blissnotify
	install -Dm755 blisslaunch $(DESTDIR)$(BINDIR)/blisslaunch
	install -Dm755 blisswall $(DESTDIR)$(BINDIR)/blisswall
	install -Dm755 blissshot $(DESTDIR)$(BINDIR)/blissshot
	install -Dm755 blisslock $(DESTDIR)$(BINDIR)/blisslock
	install -Dm755 blisstheme $(DESTDIR)$(BINDIR)/blisstheme
	install -Dm755 blisssettings $(DESTDIR)$(BINDIR)/blisssettings
	install -Dm644 config/blisssettings.desktop \
		$(DESTDIR)$(PREFIX)/share/applications/blisssettings.desktop
	# PAM looks in /etc/pam.d whatever the prefix
	install -Dm644 config/blisslock.pam $(DESTDIR)/etc/pam.d/blisslock
	# Written straight to the destination, so `sudo make install` leaves
	# nothing root-owned in build/
	install -d $(DESTDIR)$(WAYLAND_SESSIONS_DIR)
	sed 's|@BINDIR@|$(BINDIR)|g' tools/blisswm-session > $(DESTDIR)$(BINDIR)/blisswm-session
	chmod 755 $(DESTDIR)$(BINDIR)/blisswm-session
	sed 's|@BINDIR@|$(BINDIR)|g' config/blisswm.desktop > $(DESTDIR)$(WAYLAND_SESSIONS_DIR)/blisswm.desktop
	chmod 644 $(DESTDIR)$(WAYLAND_SESSIONS_DIR)/blisswm.desktop
	install -Dm644 config/blisswm.conf $(DESTDIR)$(PREFIX)/share/blisswm/blisswm.conf
	install -Dm644 config/blisswm-portals.conf \
		$(DESTDIR)$(PREFIX)/share/xdg-desktop-portal/blisswm-portals.conf
	# Themes dropped from the repo don't linger from an older install
	rm -rf $(DESTDIR)$(PREFIX)/share/blisswm/themes
	for t in themes/*.theme; do \
		install -Dm644 $$t $(DESTDIR)$(PREFIX)/share/blisswm/$$t; \
	done

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/blisswm $(DESTDIR)$(BINDIR)/blissctl \
		$(DESTDIR)$(BINDIR)/blissbar $(DESTDIR)$(BINDIR)/blissnotify \
		$(DESTDIR)$(BINDIR)/blisslaunch $(DESTDIR)$(BINDIR)/blisswall $(DESTDIR)$(BINDIR)/blissshot \
		$(DESTDIR)$(BINDIR)/blisslock $(DESTDIR)$(BINDIR)/blisstheme $(DESTDIR)/etc/pam.d/blisslock \
		$(DESTDIR)$(BINDIR)/blisssettings $(DESTDIR)$(PREFIX)/share/applications/blisssettings.desktop \
		$(DESTDIR)$(BINDIR)/blisswm-session \
		$(DESTDIR)$(WAYLAND_SESSIONS_DIR)/blisswm.desktop \
		$(DESTDIR)$(PREFIX)/share/xdg-desktop-portal/blisswm-portals.conf
	rm -rf $(DESTDIR)$(PREFIX)/share/blisswm

.PHONY: all clean install uninstall try
