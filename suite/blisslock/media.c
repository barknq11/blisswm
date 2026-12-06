#define _GNU_SOURCE
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#include "lock.h"

/* What's playing, on the lock screen: the song over MPRIS (the same one the
 * bar shows), its cover, and previous / play-pause / next. Clicks and the
 * media keys work while locked; nothing else of the session does.
 *
 * Covers come from the bar's cache (~/.cache/blisswm/covers), or a file the
 * player names; one not cached yet is fetched the way the bar does it. */

#define PREFIX "org.mpris.MediaPlayer2."
#define OBJ "/org/mpris/MediaPlayer2"
#define PLAYER_IFACE "org.mpris.MediaPlayer2.Player"
#define MAX_PLAYERS 8
#define PAUSED_SHOWN_S (10 * 60)
#define FETCH_GIVE_UP_S 30

struct player {
	char *name, *owner;
	bool playing, paused;
	char title[256], artist[128], art[1024], track[256];
	int64_t length, position; /* µs */
	uint64_t position_at;     /* ms */
	time_t since;
};

static sd_bus *bus;
static struct player players[MAX_PLAYERS];
static int nplayers;
static int tick_fd = -1;

static struct {
	char url[1024], path[1200];
	cairo_surface_t *surface;
	bool fetching;
	time_t fetch_started;
} cov;

static struct player *by_owner(const char *owner) {
	for (int i = 0; i < nplayers; i++)
		if (players[i].owner && !strcmp(players[i].owner, owner))
			return &players[i];
	return NULL;
}

static int64_t position_now(const struct player *p) {
	int64_t pos = p->position;
	if (p->playing)
		pos += (int64_t)(now_ms() - p->position_at) * 1000;
	if (p->length > 0 && pos > p->length)
		pos = p->length;
	return pos < 0 ? 0 : pos;
}

static void set_position(struct player *p, int64_t us) {
	p->position = us;
	p->position_at = now_ms();
}

/* The latest to start playing; else the latest paused, for a while */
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
	return best && (best->title[0] || best->artist[0]) ? best : NULL;
}

/* ---- the tick: the progress line moves, a cover arrives ---- */

static void rearm(void) {
	struct itimerspec spec = {0};
	struct player *p = shown();
	if (cov.fetching || (p && p->playing))
		spec.it_value.tv_sec = spec.it_interval.tv_sec = 1;
	timerfd_settime(tick_fd, 0, &spec, NULL);
}

static void changed(void) {
	rearm();
	lock_redraw();
}

/* ---- reading the player ---- */

static bool read_string_variant(sd_bus_message *m, char *out, size_t len) {
	const char *s;
	if (sd_bus_message_read(m, "v", "s", &s) < 0)
		return false;
	snprintf(out, len, "%s", s);
	return true;
}

static bool read_int_variant(sd_bus_message *m, int64_t *out) {
	const char *contents;
	if (sd_bus_message_peek_type(m, NULL, &contents) < 0 || !contents)
		return false;
	if (!strcmp(contents, "x")) {
		int64_t v;
		if (sd_bus_message_read(m, "v", "x", &v) < 0)
			return false;
		*out = v;
	} else if (!strcmp(contents, "t")) {
		uint64_t v;
		if (sd_bus_message_read(m, "v", "t", &v) < 0)
			return false;
		*out = (int64_t)v;
	} else if (!strcmp(contents, "i")) {
		int32_t v;
		if (sd_bus_message_read(m, "v", "i", &v) < 0)
			return false;
		*out = v;
	} else if (!strcmp(contents, "u")) {
		uint32_t v;
		if (sd_bus_message_read(m, "v", "u", &v) < 0)
			return false;
		*out = v;
	} else {
		sd_bus_message_skip(m, "v");
		return false;
	}
	return true;
}

static void read_metadata(sd_bus_message *m, struct player *p) {
	p->title[0] = p->artist[0] = p->art[0] = p->track[0] = '\0';
	p->length = 0;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key, *type = NULL;
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		sd_bus_message_peek_type(m, NULL, &type);
		bool str = type && !strcmp(type, "s");
		if (!strcmp(key, "xesam:title") && str) {
			read_string_variant(m, p->title, sizeof(p->title));
		} else if (!strcmp(key, "mpris:artUrl") && str) {
			read_string_variant(m, p->art, sizeof(p->art));
		} else if (!strcmp(key, "mpris:trackid") && type &&
				(!strcmp(type, "o") || !strcmp(type, "s"))) {
			const char *s;
			if (sd_bus_message_read(m, "v", type, &s) >= 0)
				snprintf(p->track, sizeof(p->track), "%s", s);
		} else if (!strcmp(key, "mpris:length")) {
			read_int_variant(m, &p->length);
		} else if (!strcmp(key, "xesam:artist") && type && !strcmp(type, "as")) {
			if (sd_bus_message_enter_container(m, 'v', "as") >= 0) {
				if (sd_bus_message_enter_container(m, 'a', "s") >= 0) {
					const char *s;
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
					set_position(p, position_now(p));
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
					set_position(p, 0);
			}
		} else if (!strcmp(key, "Position")) {
			int64_t v;
			if (read_int_variant(m, &v))
				set_position(p, v);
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
		changed();
	}
	return 0;
}

static void add_player(const char *name) {
	if (nplayers == MAX_PLAYERS)
		return;
	for (int i = 0; i < nplayers; i++)
		if (!strcmp(players[i].name, name))
			return;
	sd_bus_message *reply = NULL;
	const char *owner;
	if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "GetNameOwner", NULL, &reply, "s", name) < 0)
		return;
	if (sd_bus_message_read(reply, "s", &owner) >= 0) {
		struct player *p = &players[nplayers++];
		*p = (struct player){.name = strdup(name), .owner = strdup(owner),
			.position_at = now_ms()};
		sd_bus_call_method_async(bus, NULL, name, OBJ, "org.freedesktop.DBus.Properties",
			"GetAll", getall_reply, NULL, "s", PLAYER_IFACE);
	}
	sd_bus_message_unref(reply);
}

static void remove_player(const char *name) {
	for (int i = 0; i < nplayers; i++) {
		if (strcmp(players[i].name, name))
			continue;
		free(players[i].name);
		free(players[i].owner);
		players[i] = players[--nplayers];
		changed();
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
	changed();
	return 0;
}

static int seeked(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *sender = sd_bus_message_get_sender(m);
	struct player *p = sender ? by_owner(sender) : NULL;
	int64_t pos;
	if (p && sd_bus_message_read(m, "x", &pos) >= 0) {
		set_position(p, pos);
		lock_redraw();
	}
	return 0;
}

int media_init(void) {
	tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	if (sd_bus_open_user(&bus) < 0) {
		bus = NULL;
		return -1;
	}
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
			"org.freedesktop.DBus", "ListNames", NULL, &reply, "") >= 0) {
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
	return sd_bus_get_fd(bus);
}

short media_events(void) {
	int e = bus ? sd_bus_get_events(bus) : 0;
	return e > 0 ? (short)e : POLLIN;
}

void media_dispatch(void) {
	if (!bus)
		return;
	while (sd_bus_process(bus, NULL) > 0)
		;
	sd_bus_flush(bus);
}

int media_tick_fd(void) {
	return tick_fd;
}

/* ---- covers ---- */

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

static void load_cover(void) {
	GdkPixbuf *pb = gdk_pixbuf_new_from_file(cov.path, NULL);
	if (!pb)
		return;
	int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
	int side = w < h ? w : h;
	GdkPixbuf *sq = gdk_pixbuf_new_subpixbuf(pb, (w - side) / 2, (h - side) / 2, side, side);
	/* Twice the size drawn, so it stays sharp on a scaled output */
	GdkPixbuf *sc = gdk_pixbuf_scale_simple(sq, MEDIA_ART * 2, MEDIA_ART * 2, GDK_INTERP_HYPER);
	g_object_unref(sq);
	g_object_unref(pb);
	if (!sc)
		return;
	int size = MEDIA_ART * 2, n = gdk_pixbuf_get_n_channels(sc);
	int stride = gdk_pixbuf_get_rowstride(sc);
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
	cov.surface = out;
}

/* Run without waiting; the double fork leaves no zombie behind */
static void run(const char *const argv[]) {
	pid_t pid = fork();
	if (pid == 0) {
		if (fork() == 0) {
			setsid();
			int null = open("/dev/null", O_RDWR);
			if (null >= 0) {
				dup2(null, STDIN_FILENO);
				dup2(null, STDOUT_FILENO);
				dup2(null, STDERR_FILENO);
			}
			execvp(argv[0], (char *const *)argv);
		}
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

static void cover_update(struct player *p) {
	const char *url = p ? p->art : "";
	if (!strcmp(cov.url, url))
		return;
	snprintf(cov.url, sizeof(cov.url), "%s", url);
	if (cov.surface)
		cairo_surface_destroy(cov.surface);
	cov.surface = NULL;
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
			run((const char *const[]){"sh", "-c",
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

void media_tick(void) {
	uint64_t n;
	if (read(tick_fd, &n, sizeof(n)) <= 0)
		return;
	if (cov.fetching && access(cov.path, R_OK) == 0) {
		cov.fetching = false;
		load_cover();
		rearm();
	} else if (cov.fetching && time(NULL) - cov.fetch_started > FETCH_GIVE_UP_S) {
		cov.fetching = false;
		rearm();
	}
	lock_redraw();
}

/* ---- for drawing and input ---- */

bool media_now(struct media_info *out) {
	struct player *p = shown();
	cover_update(p);
	if (!p)
		return false;
	out->title = p->title[0] ? p->title : p->artist;
	out->artist = p->title[0] ? p->artist : "";
	out->playing = p->playing;
	out->progress = p->length > 0 ? (double)position_now(p) / p->length : -1;
	out->cover = cov.surface;
	return true;
}

void media_action(enum media_button b) {
	struct player *p = shown();
	if (!p) {
		/* Nothing shown, but a play key should still wake a paused one */
		if (b != MEDIA_PLAY || !nplayers)
			return;
		p = &players[0];
	}
	static const char *const methods[] = {
		[MEDIA_PREV] = "Previous", [MEDIA_PLAY] = "PlayPause", [MEDIA_NEXT] = "Next",
	};
	sd_bus_call_method_async(bus, NULL, p->name, OBJ, PLAYER_IFACE, methods[b], NULL, NULL, "");
	sd_bus_flush(bus);
}

/* Volume keys too: the compositor's binds sleep while locked */
void media_volume(int dir) {
	run((const char *const[]){"pactl",
		dir ? "set-sink-volume" : "set-sink-mute", "@DEFAULT_SINK@",
		dir > 0 ? "+5%" : dir < 0 ? "-5%" : "toggle", NULL});
}
