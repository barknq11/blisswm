#define _POSIX_C_SOURCE 200809L
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"

/* Media controls: whatever is playing over MPRIS (Spotify, a browser video,
 * mpv...) as a note icon and its title in the bar, only while it plays, and
 * for a while after it's paused so you can carry on.
 *
 * In the bar: click opens the player panel, middle click plays or pauses,
 * right click skips to the next track.
 * The cover shows small in the bar and big in the panel (fetched once when
 * the player gives a web address, as Spotify does).
 * The panel: cover, title, artist and album; a progress bar (click to jump
 * there, scroll to move 5 seconds); shuffle, previous, play/pause, next and
 * loop (off, the playlist, this track). */

#define PREFIX "org.mpris.MediaPlayer2."
#define OBJ "/org/mpris/MediaPlayer2"
#define PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define MAX_PLAYERS 8
#define PAUSED_SHOWN_S (10 * 60) /* a paused player stays this long */

enum loop { LOOP_NONE, LOOP_PLAYLIST, LOOP_TRACK };

struct player {
	char *name, *owner; /* well-known and unique bus names */
	char identity[64];  /* "Spotify" */
	bool playing, paused;
	char title[256], artist[128], album[128], track[256], art[1024];
	int64_t length;     /* µs, 0 if unknown */
	int64_t position;   /* µs, as of position_at */
	uint64_t position_at; /* ms, monotonic */
	bool has_loop, has_shuffle, can_seek;
	enum loop loop;
	bool shuffle;
	time_t since; /* when it started playing, or paused */
};

static struct player players[MAX_PLAYERS];
static int nplayers;
static int tick_fd = -1; /* while the panel is open: the time moves on */

static void rearm(void);

/* Only the media panel cares what players do */
static void redraw_panel(void) {
	if (panel_open_id() == PANEL_MEDIA)
		panel_redraw();
}

static uint64_t mono_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct player *by_owner(const char *owner) {
	for (int i = 0; i < nplayers; i++)
		if (players[i].owner && !strcmp(players[i].owner, owner))
			return &players[i];
	return NULL;
}

/* Where it is now: the last position heard, moved on while playing */
static int64_t position_now(const struct player *p) {
	int64_t pos = p->position;
	if (p->playing)
		pos += (int64_t)(mono_ms() - p->position_at) * 1000;
	if (p->length > 0 && pos > p->length)
		pos = p->length;
	return pos < 0 ? 0 : pos;
}

static void set_position(struct player *p, int64_t us) {
	p->position = us;
	p->position_at = mono_ms();
}

/* ---- reading what the player says ---- */

static bool read_string_variant(sd_bus_message *m, char *out, size_t len) {
	const char *s;
	if (sd_bus_message_read(m, "v", "s", &s) < 0)
		return false;
	snprintf(out, len, "%s", s);
	return true;
}

/* An integer that some players send as x, others as t, u or i */
static bool read_int_variant(sd_bus_message *m, int64_t *out) {
	char type;
	const char *contents;
	if (sd_bus_message_peek_type(m, &type, &contents) < 0 || !contents)
		return false;
	bool ok = false;
	if (!strcmp(contents, "x")) {
		int64_t v;
		ok = sd_bus_message_read(m, "v", "x", &v) >= 0;
		*out = v;
	} else if (!strcmp(contents, "t")) {
		uint64_t v;
		ok = sd_bus_message_read(m, "v", "t", &v) >= 0;
		*out = (int64_t)v;
	} else if (!strcmp(contents, "i")) {
		int32_t v;
		ok = sd_bus_message_read(m, "v", "i", &v) >= 0;
		*out = v;
	} else if (!strcmp(contents, "u")) {
		uint32_t v;
		ok = sd_bus_message_read(m, "v", "u", &v) >= 0;
		*out = v;
	} else {
		sd_bus_message_skip(m, "v");
	}
	return ok;
}

static void read_metadata(sd_bus_message *m, struct player *p) {
	p->title[0] = p->artist[0] = p->album[0] = p->track[0] = p->art[0] = '\0';
	p->length = 0;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key;
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		const char *type = NULL;
		sd_bus_message_peek_type(m, NULL, &type);
		if (!strcmp(key, "xesam:title") && type && !strcmp(type, "s")) {
			read_string_variant(m, p->title, sizeof(p->title));
		} else if (!strcmp(key, "xesam:album") && type && !strcmp(type, "s")) {
			read_string_variant(m, p->album, sizeof(p->album));
		} else if (!strcmp(key, "mpris:artUrl") && type && !strcmp(type, "s")) {
			read_string_variant(m, p->art, sizeof(p->art));
		} else if (!strcmp(key, "mpris:trackid") && type && (!strcmp(type, "o") || !strcmp(type, "s"))) {
			const char *s;
			if (sd_bus_message_read(m, "v", type, &s) >= 0)
				snprintf(p->track, sizeof(p->track), "%s", s);
		} else if (!strcmp(key, "mpris:length")) {
			read_int_variant(m, &p->length);
		} else if (!strcmp(key, "xesam:artist") && type && !strcmp(type, "as")) {
			if (sd_bus_message_enter_container(m, 'v', "as") >= 0) {
				const char *s;
				if (sd_bus_message_enter_container(m, 'a', "s") >= 0) {
					if (sd_bus_message_read(m, "s", &s) > 0)
						snprintf(p->artist, sizeof(p->artist), "%s", s);
					while (sd_bus_message_skip(m, "s") > 0)
						;
					sd_bus_message_exit_container(m);
				}
				sd_bus_message_exit_container(m);
			}
		} else {
			sd_bus_message_skip(m, "v");
		}
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
}

/* An a{sv} of the Player interface: GetAll's reply, or PropertiesChanged */
static void read_props(sd_bus_message *m, struct player *p) {
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key;
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		if (!strcmp(key, "PlaybackStatus")) {
			char s[32];
			if (read_string_variant(m, s, sizeof(s))) {
				bool playing = !strcmp(s, "Playing"), paused = !strcmp(s, "Paused");
				if (playing != p->playing || paused != p->paused) {
					p->since = time(NULL);
					set_position(p, position_now(p)); /* the clock stops or starts here */
				}
				p->playing = playing;
				p->paused = paused;
			}
		} else if (!strcmp(key, "Metadata")) {
			if (sd_bus_message_enter_container(m, 'v', "a{sv}") >= 0) {
				char old[256];
				snprintf(old, sizeof(old), "%s", p->track);
				read_metadata(m, p);
				sd_bus_message_exit_container(m);
				if (strcmp(old, p->track))
					set_position(p, 0); /* a new track starts at the start */
			}
		} else if (!strcmp(key, "Position")) {
			int64_t v;
			if (read_int_variant(m, &v))
				set_position(p, v);
		} else if (!strcmp(key, "LoopStatus")) {
			char s[32];
			if (read_string_variant(m, s, sizeof(s))) {
				p->has_loop = true;
				p->loop = !strcmp(s, "Track") ? LOOP_TRACK :
					!strcmp(s, "Playlist") ? LOOP_PLAYLIST : LOOP_NONE;
			}
		} else if (!strcmp(key, "Shuffle")) {
			int b;
			if (sd_bus_message_read(m, "v", "b", &b) >= 0) {
				p->has_shuffle = true;
				p->shuffle = b;
			}
		} else if (!strcmp(key, "CanSeek")) {
			int b;
			if (sd_bus_message_read(m, "v", "b", &b) >= 0)
				p->can_seek = b;
		} else {
			sd_bus_message_skip(m, "v");
		}
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
}

static int getall_reply(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *owner = sd_bus_message_get_sender(m);
	struct player *p = owner ? by_owner(owner) : NULL;
	if (p && !sd_bus_message_is_method_error(m, NULL)) {
		read_props(m, p);
		rearm();
		bar_redraw();
		redraw_panel();
	}
	return 0;
}

static void refresh(struct player *p) {
	sd_bus_call_method_async(tray_bus(), NULL, p->name, OBJ, "org.freedesktop.DBus.Properties",
		"GetAll", getall_reply, NULL, "s", PLAYER_IFACE);
}

static void add_player(const char *name) {
	if (nplayers == MAX_PLAYERS)
		return;
	for (int i = 0; i < nplayers; i++)
		if (!strcmp(players[i].name, name))
			return;
	sd_bus *bus = tray_bus();
	const char *owner = NULL;
	sd_bus_message *reply = NULL;
	if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "GetNameOwner", NULL, &reply, "s", name) < 0)
		return;
	if (sd_bus_message_read(reply, "s", &owner) < 0) {
		sd_bus_message_unref(reply);
		return;
	}
	struct player *p = &players[nplayers++];
	*p = (struct player){.name = strdup(name), .owner = strdup(owner), .position_at = mono_ms()};
	sd_bus_message_unref(reply);
	/* Its name for the panel's header */
	char *identity = NULL;
	if (sd_bus_get_property_string(bus, name, OBJ, "org.mpris.MediaPlayer2", "Identity",
			NULL, &identity) >= 0 && identity) {
		snprintf(p->identity, sizeof(p->identity), "%s", identity);
		free(identity);
	} else {
		snprintf(p->identity, sizeof(p->identity), "%s", name + strlen(PREFIX));
	}
	refresh(p);
}

static void remove_player(const char *name) {
	for (int i = 0; i < nplayers; i++) {
		if (strcmp(players[i].name, name))
			continue;
		free(players[i].name);
		free(players[i].owner);
		players[i] = players[--nplayers];
		bar_redraw();
		redraw_panel();
		return;
	}
}

static int owner_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *name, *old, *new;
	if (sd_bus_message_read(m, "sss", &name, &old, &new) < 0 ||
			strncmp(name, PREFIX, strlen(PREFIX)))
		return 0;
	remove_player(name);
	if (*new)
		add_player(name);
	return 0;
}

static int properties_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *iface, *sender = sd_bus_message_get_sender(m);
	struct player *p = sender ? by_owner(sender) : NULL;
	if (!p || sd_bus_message_read(m, "s", &iface) < 0 || strcmp(iface, PLAYER_IFACE))
		return 0;
	read_props(m, p);
	rearm();
	bar_redraw();
	redraw_panel();
	return 0;
}

/* Jumped: the player says where to */
static int seeked(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *sender = sd_bus_message_get_sender(m);
	struct player *p = sender ? by_owner(sender) : NULL;
	int64_t pos;
	if (p && sd_bus_message_read(m, "x", &pos) >= 0) {
		set_position(p, pos);
		redraw_panel();
	}
	return 0;
}

void media_init(void) {
	tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	sd_bus *bus = tray_bus();
	if (!bus)
		return;
	sd_bus_add_match(bus, NULL,
		"type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',"
		"arg0namespace='org.mpris.MediaPlayer2'", owner_changed, NULL);
	sd_bus_add_match(bus, NULL,
		"type='signal',interface='org.freedesktop.DBus.Properties',"
		"member='PropertiesChanged',path='" OBJ "'", properties_changed, NULL);
	sd_bus_add_match(bus, NULL,
		"type='signal',interface='" PLAYER_IFACE "',member='Seeked',path='" OBJ "'",
		seeked, NULL);
	sd_bus_message *reply = NULL;
	if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "ListNames", NULL, &reply, "") < 0)
		return;
	char **names = NULL;
	if (sd_bus_message_read_strv(reply, &names) >= 0 && names) {
		for (char **n = names; *n; n++) {
			if (!strncmp(*n, PREFIX, strlen(PREFIX)))
				add_player(*n);
			free(*n);
		}
		free(names);
	}
	sd_bus_message_unref(reply);
}

/* The one to show: the latest to start playing; else the latest paused,
 * for a while */
static struct player *shown(void) {
	struct player *best = NULL;
	for (int i = 0; i < nplayers; i++)
		if (players[i].playing && (!best || players[i].since > best->since))
			best = &players[i];
	if (best)
		return best;
	time_t now = time(NULL);
	for (int i = 0; i < nplayers; i++)
		if (players[i].paused && now - players[i].since < PAUSED_SHOWN_S &&
				(!best || players[i].since > best->since))
			best = &players[i];
	return best;
}

bool media_visible(bool *playing, char *label, size_t len) {
	struct player *p = shown();
	if (!p || (!p->title[0] && !p->artist[0]))
		return false;
	*playing = p->playing;
	char full[400];
	if (p->title[0] && p->artist[0])
		snprintf(full, sizeof(full), "%s · %s", p->title, p->artist);
	else
		snprintf(full, sizeof(full), "%s", p->title[0] ? p->title : p->artist);
	/* At most 32 characters, whole UTF-8 ones, with an ellipsis */
	size_t i = 0, chars = 0;
	while (full[i] && chars < 32) {
		i++;
		while ((full[i] & 0xc0) == 0x80)
			i++;
		chars++;
	}
	if (full[i])
		snprintf(label, len, "%.*s…", (int)i, full);
	else
		snprintf(label, len, "%s", full);
	return true;
}

static void call(struct player *p, const char *method) {
	if (p)
		sd_bus_call_method_async(tray_bus(), NULL, p->name, OBJ, PLAYER_IFACE, method,
			NULL, NULL, "");
}

/* Jump to `us` into the track */
static void seek_to(struct player *p, int64_t us) {
	if (!p || !p->can_seek)
		return;
	if (us < 0)
		us = 0;
	if (p->length > 0 && us > p->length - 1000000)
		us = p->length - 1000000;
	if (p->track[0])
		sd_bus_call_method_async(tray_bus(), NULL, p->name, OBJ, PLAYER_IFACE, "SetPosition",
			NULL, NULL, "ox", p->track, us);
	else
		sd_bus_call_method_async(tray_bus(), NULL, p->name, OBJ, PLAYER_IFACE, "Seek",
			NULL, NULL, "x", us - position_now(p));
	set_position(p, us); /* show it at once; Seeked will confirm */
}

static void set_loop(struct player *p, enum loop l) {
	static const char *const names[] = {"None", "Playlist", "Track"};
	sd_bus_call_method_async(tray_bus(), NULL, p->name, OBJ, "org.freedesktop.DBus.Properties",
		"Set", NULL, NULL, "ssv", PLAYER_IFACE, "LoopStatus", "s", names[l]);
	p->loop = l;
}

static void set_shuffle(struct player *p, bool on) {
	sd_bus_call_method_async(tray_bus(), NULL, p->name, OBJ, "org.freedesktop.DBus.Properties",
		"Set", NULL, NULL, "ssv", PLAYER_IFACE, "Shuffle", "b", (int)on);
	p->shuffle = on;
}

/* ---- the panel ---- */

#define WIDTH 340
#define PAD 14
#define ART 72
#define BAR_Y (PAD + ART + 14)
#define BAR_H 4
#define TIMES_Y (BAR_Y + 10)
#define BUTTONS_Y (TIMES_Y + 24)
#define BUTTON 40
#define HEIGHT (BUTTONS_Y + BUTTON + PAD)
#define NBUTTONS 5

#define ICON_SHUFFLE "\xee\x81\x83"
#define ICON_PREV "\xee\x81\x85"
#define ICON_PLAY "\xee\x80\xb7"
#define ICON_PAUSE "\xee\x80\xb4"
#define ICON_NEXT "\xee\x81\x84"
#define ICON_REPEAT "\xee\x81\x80"
#define ICON_REPEAT_ONE "\xee\x81\x81"
#define ICON_MUSIC "\xee\x90\x85"

static struct {
	int hover; /* button, or -1; NBUTTONS for the progress bar */
	bool open;
	bool dragging; /* the knob held down: it follows, the seek waits */
	double drag_frac;
} mp = {.hover = -1};

/* ---- covers: a file the player names, or a web address (Spotify) fetched
 * once into ~/.cache/blisswm/covers; square, at the panel's size and the
 * bar's ---- */

#define BAR_ART 18
#define FETCH_GIVE_UP_S 30

static struct {
	char url[1024], path[1200];
	cairo_surface_t *big, *small;
	bool fetching;
	time_t fetch_started; /* given up on after FETCH_GIVE_UP_S */
} cov;

/* The tick runs while the panel is open, a cover is on its way, or a song
 * plays (the bar's progress line moves) */
static void rearm(void) {
	struct itimerspec spec = {0};
	struct player *p = shown();
	if (mp.open || cov.fetching || (p && p->playing))
		spec.it_value.tv_sec = spec.it_interval.tv_sec = 1;
	timerfd_settime(tick_fd, 0, &spec, NULL);
}

static void cache_path(const char *url, char *out, size_t len) {
	uint64_t h = 1469598103934665603ULL;
	for (const char *c = url; *c; c++)
		h = (h ^ (unsigned char)*c) * 1099511628211ULL;
	const char *cache = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	if (cache && *cache)
		snprintf(out, len, "%s/blisswm/covers/%016llx", cache, (unsigned long long)h);
	else
		snprintf(out, len, "%s/.cache/blisswm/covers/%016llx", home ? home : "/tmp",
			(unsigned long long)h);
}

/* file:///a%20b.jpg -> /a b.jpg */
static void file_path(const char *url, char *out, size_t len) {
	const char *s = url + 7;
	size_t n = 0;
	while (*s && n + 1 < len) {
		unsigned int c;
		if (s[0] == '%' && s[1] && s[2] && sscanf(s + 1, "%2x", &c) == 1) {
			out[n++] = (char)c;
			s += 3;
		} else {
			out[n++] = *s++;
		}
	}
	out[n] = '\0';
}

/* Cropped to a square from the middle, then scaled to `size` */
static cairo_surface_t *load_square(GdkPixbuf *pb, int size) {
	int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
	int side = w < h ? w : h;
	GdkPixbuf *sq = gdk_pixbuf_new_subpixbuf(pb, (w - side) / 2, (h - side) / 2, side, side);
	GdkPixbuf *sc = gdk_pixbuf_scale_simple(sq, size, size, GDK_INTERP_HYPER);
	g_object_unref(sq);
	if (!sc)
		return NULL;
	int n = gdk_pixbuf_get_n_channels(sc), stride = gdk_pixbuf_get_rowstride(sc);
	bool alpha = gdk_pixbuf_get_has_alpha(sc);
	const guchar *src = gdk_pixbuf_read_pixels(sc);
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	unsigned char *dst = cairo_image_surface_get_data(out);
	int ds = cairo_image_surface_get_stride(out);
	for (int y = 0; y < size; y++)
		for (int x = 0; x < size; x++) {
			const guchar *q = src + (size_t)y * stride + x * n;
			uint32_t a = alpha ? q[3] : 255;
			((uint32_t *)(dst + y * ds))[x] = a << 24 | (q[0] * a / 255) << 16 |
				(q[1] * a / 255) << 8 | (q[2] * a / 255);
		}
	cairo_surface_mark_dirty(out);
	g_object_unref(sc);
	return out;
}

static void load_cover(void) {
	GdkPixbuf *pb = gdk_pixbuf_new_from_file(cov.path, NULL);
	if (!pb)
		return;
	cov.big = load_square(pb, ART);
	cov.small = load_square(pb, BAR_ART);
	g_object_unref(pb);
}

/* The player's cover now: loaded, or on its way */
static void cover_update(struct player *p) {
	const char *url = p ? p->art : "";
	if (!strcmp(cov.url, url))
		return;
	snprintf(cov.url, sizeof(cov.url), "%s", url);
	if (cov.big)
		cairo_surface_destroy(cov.big);
	if (cov.small)
		cairo_surface_destroy(cov.small);
	cov.big = cov.small = NULL;
	cov.fetching = false;
	cov.path[0] = '\0';
	if (!strncmp(url, "file://", 7)) {
		file_path(url, cov.path, sizeof(cov.path));
		load_cover();
	} else if (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7)) {
		cache_path(url, cov.path, sizeof(cov.path));
		if (access(cov.path, R_OK) == 0) {
			load_cover();
		} else {
			/* curl in the background, into place only when whole. If the
			 * network's DNS sends it to a server that doesn't answer (it
			 * happens with CDNs), ask Cloudflare's DNS-over-HTTPS instead. */
			spawn((const char *const[]){"sh", "-c",
				"mkdir -p \"${2%/*}\" && "
				"{ curl -sfL --max-time 6 -o \"$2.part\" \"$1\" || "
				"curl -sfL --max-time 12 --doh-url https://1.1.1.1/dns-query "
				"-o \"$2.part\" \"$1\"; } && mv \"$2.part\" \"$2\"",
				"sh", url, cov.path, NULL});
			cov.fetching = true;
			cov.fetch_started = time(NULL);
		}
	}
	rearm();
}

/* For the bar: the small cover, if there is one */
cairo_surface_t *media_cover_small(void) {
	cover_update(shown());
	return cov.small;
}

static void format_time(int64_t us, char *out, size_t len) {
	long s = (long)(us / 1000000);
	if (s >= 3600)
		snprintf(out, len, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
	else
		snprintf(out, len, "%ld:%02ld", s / 60, s % 60);
}

static double button_x(int i) {
	return (WIDTH - NBUTTONS * BUTTON) / 2.0 + i * BUTTON;
}

static void media_open(void) {
	mp.hover = -1;
	mp.open = true;
	rearm();
	struct player *p = shown();
	if (p)
		refresh(p); /* the position now, and loop and shuffle */
}

static void media_close(void) {
	mp.open = false;
	rearm();
}

static void media_size(int *width, int *height) {
	*width = WIDTH;
	*height = HEIGHT;
}

static void media_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	struct player *p = shown();
	if (!p) {
		panel_text_centred(cr, PF_TEXT, "Nothing playing", 0, 0, width, height, th->muted);
		return;
	}
	/* The cover, or a note on the surface colour */
	cover_update(p);
	cairo_surface_t *art = cov.big;
	if (art) {
		cairo_save(cr);
		cairo_translate(cr, PAD, PAD);
		cairo_set_source_surface(cr, art, 0, 0);
		cairo_paint(cr);
		cairo_restore(cr);
	} else {
		panel_fill(cr, PAD, PAD, ART, ART, th->surface);
		panel_text_centred(cr, PF_ICON_BIG, ICON_MUSIC, PAD, PAD, ART, ART, th->muted);
	}
	/* Who's playing, what, by whom, from what */
	int tx = PAD + ART + 12, room = width - tx - PAD;
	int y = PAD;
	y += panel_text(cr, PF_SMALL, p->identity, tx, y, th->muted, room, 1, false) + 2;
	y += panel_text(cr, PF_BOLD, p->title[0] ? p->title : "Unknown", tx, y, th->text, room, 2,
		false) + 2;
	if (p->artist[0])
		y += panel_text(cr, PF_TEXT, p->artist, tx, y, th->text, room, 1, false) + 1;
	if (p->album[0])
		panel_text(cr, PF_SMALL, p->album, tx, y, th->muted, room, 1, false);

	/* The progress bar: the played part in the accent, a square knob */
	int64_t pos = position_now(p);
	double frac = p->length > 0 ? (double)pos / p->length : 0;
	if (mp.dragging && p->length > 0) {
		frac = mp.drag_frac;
		pos = (int64_t)(frac * p->length);
	}
	int bw = width - 2 * PAD;
	panel_fill(cr, PAD, BAR_Y, bw, BAR_H, th->surface);
	panel_fill(cr, PAD, BAR_Y, bw * frac, BAR_H, p->can_seek ? th->accent : th->muted);
	if (p->length > 0 && p->can_seek) {
		int knob = mp.hover == NBUTTONS ? 12 : 10;
		panel_fill(cr, PAD + bw * frac - knob / 2.0, BAR_Y + BAR_H / 2.0 - knob / 2.0, knob, knob,
			th->accent);
	}
	char a[32], b[32];
	format_time(pos, a, sizeof(a));
	panel_text(cr, PF_SMALL, a, PAD, TIMES_Y, th->muted, 0, 0, false);
	if (p->length > 0) {
		format_time(p->length, b, sizeof(b));
		int w, h;
		panel_text_size(cr, PF_SMALL, b, 0, 0, false, &w, &h);
		panel_text(cr, PF_SMALL, b, width - PAD - w, TIMES_Y, th->muted, 0, 0, false);
	}

	/* Shuffle, previous, play/pause, next, loop */
	const char *icons[NBUTTONS] = {ICON_SHUFFLE, ICON_PREV, p->playing ? ICON_PAUSE : ICON_PLAY,
		ICON_NEXT, p->loop == LOOP_TRACK ? ICON_REPEAT_ONE : ICON_REPEAT};
	bool active[NBUTTONS] = {p->shuffle, true, true, true, p->loop != LOOP_NONE};
	bool present[NBUTTONS] = {p->has_shuffle, true, true, true, p->has_loop};
	for (int i = 0; i < NBUTTONS; i++) {
		if (!present[i])
			continue;
		double x = button_x(i);
		bool lit = mp.hover == i;
		if (i == 2) /* play/pause stands out */
			panel_fill(cr, x + 2, BUTTONS_Y, BUTTON - 4, BUTTON, lit ? th->text : th->accent);
		else if (lit)
			panel_fill(cr, x + 2, BUTTONS_Y, BUTTON - 4, BUTTON, th->surface);
		struct color c = i == 2 ? th->bg : active[i] ? th->accent : th->muted;
		if (i == 1 || i == 3)
			c = th->text;
		panel_text_centred(cr, PF_ICON, icons[i], x, BUTTONS_Y, BUTTON, BUTTON, c);
	}
}

static int target(double x, double y) {
	if (y >= BAR_Y - 8 && y < BAR_Y + BAR_H + 8 && x >= PAD - 4 && x < WIDTH - PAD + 4)
		return NBUTTONS;
	if (y < BUTTONS_Y || y >= BUTTONS_Y + BUTTON)
		return -1;
	for (int i = 0; i < NBUTTONS; i++)
		if (x >= button_x(i) && x < button_x(i) + BUTTON)
			return i;
	return -1;
}

static bool media_motion(double x, double y) {
	int t = x < 0 ? -1 : target(x, y);
	if (t == mp.hover)
		return false;
	mp.hover = t;
	return true;
}

static double frac_at(double x) {
	double frac = (x - PAD) / (WIDTH - 2 * PAD);
	return frac < 0 ? 0 : frac > 1 ? 1 : frac;
}

/* Held down on the progress bar: the knob follows; the seek happens once,
 * on letting go, so the player isn't asked to jump on every pixel */
static void media_down(double x, double y, uint32_t button) {
	struct player *p = shown();
	if (!p || !p->can_seek || p->length <= 0 || target(x, y) != NBUTTONS || button != 0x110)
		return;
	mp.dragging = true;
	mp.drag_frac = frac_at(x);
}

static void media_drag(double x, double y) {
	if (mp.dragging)
		mp.drag_frac = frac_at(x);
}

static void media_press(double x, double y, uint32_t button) {
	struct player *p = shown();
	if (mp.dragging) {
		mp.dragging = false;
		if (p && p->length > 0)
			seek_to(p, (int64_t)(frac_at(x) * p->length));
		return;
	}
	if (!p)
		return;
	switch (target(x, y)) {
	case 0:
		if (p->has_shuffle)
			set_shuffle(p, !p->shuffle);
		break;
	case 1:
		call(p, "Previous");
		break;
	case 2:
		call(p, "PlayPause");
		break;
	case 3:
		call(p, "Next");
		break;
	case 4:
		if (p->has_loop)
			set_loop(p, p->loop == LOOP_NONE ? LOOP_PLAYLIST :
				p->loop == LOOP_PLAYLIST ? LOOP_TRACK : LOOP_NONE);
		break;
	case NBUTTONS: {
		double frac = (x - PAD) / (WIDTH - 2 * PAD);
		frac = frac < 0 ? 0 : frac > 1 ? 1 : frac;
		if (p->length > 0)
			seek_to(p, (int64_t)(frac * p->length));
		break;
	}
	default:
		break;
	}
}

/* The wheel over the panel: 5 seconds a notch, down goes forward */
static void media_scroll(int steps) {
	struct player *p = shown();
	if (p)
		seek_to(p, position_now(p) + (int64_t)steps * 5000000);
}

const struct panel_kind media_panel = {
	.open = media_open,
	.close = media_close,
	.size = media_size,
	.draw = media_draw,
	.motion = media_motion,
	.press = media_press,
	.scroll = media_scroll,
	.down = media_down,
	.drag = media_drag,
};

int media_tick_fd(void) {
	return tick_fd;
}

void media_tick(void) {
	uint64_t n;
	if (read(tick_fd, &n, sizeof(n)) <= 0)
		return;
	/* A cover arrived, or it isn't coming */
	if (cov.fetching && access(cov.path, R_OK) == 0) {
		cov.fetching = false;
		load_cover();
		rearm();
		bar_redraw();
	} else if (cov.fetching && time(NULL) - cov.fetch_started > FETCH_GIVE_UP_S) {
		cov.fetching = false;
		rearm();
	}
	/* The progress line under the song in the bar */
	struct player *p = shown();
	if (p && p->playing)
		bar_redraw();
	redraw_panel();
}

/* In the bar: middle plays or pauses, right skips; the click itself opens
 * the panel (draw.c) */
void media_click(uint32_t button) {
	enum { RIGHT = 0x111, MIDDLE = 0x112 };
	call(shown(), button == RIGHT ? "Next" : "PlayPause");
	(void)MIDDLE;
}

/* ---- for the bar: the song in the middle ---- */

/* How far into the track, 0 to 1; -1 if the player doesn't say */
double media_progress(void) {
	struct player *p = shown();
	if (!p || p->length <= 0)
		return -1;
	return (double)position_now(p) / p->length;
}

/* The bar's hover buttons: 0 previous, 1 play/pause, 2 next */
void media_control(int which) {
	call(shown(), which == 0 ? "Previous" : which == 2 ? "Next" : "PlayPause");
}

/* The wheel over the song: just that app's volume, 5% a notch (its stream
 * found by the player's name, as Spotify calls both "Spotify") */
void media_scroll_volume(int steps) {
	struct player *p = shown();
	if (!p || !p->identity[0])
		return;
	int index = sound_stream_of(p->identity);
	if (index < 0)
		return;
	char idx[16], delta[16];
	snprintf(idx, sizeof(idx), "%d", index);
	snprintf(delta, sizeof(delta), "%c%d%%", steps > 0 ? '-' : '+', 5 * (steps > 0 ? steps : -steps));
	spawn((const char *const[]){"pactl", "set-sink-input-volume", idx, delta, NULL});
}
