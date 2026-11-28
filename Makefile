VERSION    = 0.1.0-dev
PREFIX    ?= /usr/local
PKG_CONFIG ?= pkg-config

PKGS = wlroots-0.20 wayland-server xkbcommon libinput xcb xcb-icccm

CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          -DWLR_USE_UNSTABLE -D_POSIX_C_SOURCE=200809L -DBLISSWM_VERSION=\"$(VERSION)\" -DBLISSWM_DATADIR=\"$(PREFIX)/share/blisswm\" -Ibuild -Isrc \
          $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS  += $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm

WAYLAND_PROTOCOLS = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WAYLAND_SCANNER   = $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)

# Generated server headers for protocols wlroots doesn't ship enum headers for
PROTO_HEADERS = build/wlr-layer-shell-unstable-v1-protocol.h
GEN_HEADERS = build/default_config.h
SRCS = $(wildcard src/*.c)
OBJS = $(SRCS:src/%.c=build/%.o)

all: blisswm blissctl

blisswm: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

build/%.o: src/%.c src/blisswm.h $(PROTO_HEADERS) $(GEN_HEADERS) | build
	$(CC) $(CFLAGS) -c -o $@ $<

blissctl: tools/blissctl.c
	$(CC) -std=c11 -Wall -Wextra -O2 -g $(LDFLAGS) -o $@ $<

# The shipped config doubles as the built-in defaults
build/default_config.h: config/blisswm.conf | build
	{ printf 'static const char default_config[] =\n'; \
	  sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
	  printf ';\n'; } > $@

build/%-protocol.h: protocols/%.xml | build
	$(WAYLAND_SCANNER) server-header $< $@

build:
	mkdir -p build

clean:
	rm -rf build blisswm blissctl

install: blisswm blissctl
	install -Dm755 blisswm $(DESTDIR)$(PREFIX)/bin/blisswm
	install -Dm755 blissctl $(DESTDIR)$(PREFIX)/bin/blissctl
	install -Dm644 config/blisswm.conf $(DESTDIR)$(PREFIX)/share/blisswm/blisswm.conf
	install -Dm644 config/blisswm-portals.conf \
		$(DESTDIR)$(PREFIX)/share/xdg-desktop-portal/blisswm-portals.conf
	for t in themes/*.theme; do \
		install -Dm644 $$t $(DESTDIR)$(PREFIX)/share/blisswm/$$t; \
	done

.PHONY: all clean install
