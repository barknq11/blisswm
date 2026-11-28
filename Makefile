VERSION    = 0.1.0-dev
PREFIX    ?= /usr/local
PKG_CONFIG ?= pkg-config

PKGS = wlroots-0.20 wayland-server xkbcommon libinput

CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          -DWLR_USE_UNSTABLE -D_POSIX_C_SOURCE=200809L -DBLISSWM_VERSION=\"$(VERSION)\" -Ibuild -Isrc \
          $(shell $(PKG_CONFIG) --cflags $(PKGS))
LDLIBS  += $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm

WAYLAND_PROTOCOLS = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WAYLAND_SCANNER   = $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)

# Generated server headers for protocols wlroots doesn't ship enum headers for
PROTO_HEADERS =
SRCS = $(wildcard src/*.c)
OBJS = $(SRCS:src/%.c=build/%.o)

all: blisswm

blisswm: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

build/%.o: src/%.c src/blisswm.h $(PROTO_HEADERS) | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/%-protocol.h: protocols/%.xml | build
	$(WAYLAND_SCANNER) server-header $< $@

build:
	mkdir -p build

clean:
	rm -rf build blisswm

install: blisswm
	install -Dm755 blisswm $(DESTDIR)$(PREFIX)/bin/blisswm

.PHONY: all clean install
