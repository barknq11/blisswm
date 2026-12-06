#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../common/shm.h"
#include "../common/theme.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

/* blisswall: the blisswm suite's wallpaper. A background layer on every
 * output; a new wallpaper crossfades in over the old one. It remembers the
 * last one in ~/.local/state/blisswm/wallpaper.
 *
 *   blisswall                     run it (the config starts it)
 *   blisswall set PATH [MODE]     fill (default), fit, center, stretch, tile
 *   blisswall random [DIR]        a different one from DIR
 *   blisswall mode MODE           keep the picture, change how it's laid out
 *   blisswall get                 what's showing
 *   blisswall pick                a small picker of the wallpapers folder
 */

#define FADE_MS 450
#define MAX_SIDE 4096 /* decode at most this large: some files are huge */
#define DEFAULT_DIR "Pictures/wallpapers"

enum mode { MODE_FILL, MODE_FIT, MODE_CENTER, MODE_STRETCH, MODE_TILE };
static const char *const mode_names[] = {"fill", "fit", "center", "stretch", "tile"};

struct wall_output {
	struct wl_list link;
	struct wl_output *wl_output;
	uint32_t global;
	int scale;
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	int width, height; /* logical */
	bool configured;
	struct buffer buffers[2];
	struct wl_callback *frame;
	/* The picture at this output's size, and the one fading out */
	cairo_surface_t *current, *previous;
	uint64_t fade_start;
};

static struct {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wl_list outputs;
	bool running;
	struct theme theme;
	char path[4096];
	enum mode mode;
	cairo_surface_t *image; /* decoded, until every output has its copy */
	int listen_fd;
} W;

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool parse_mode(const char *s, enum mode *out) {
	for (size_t i = 0; i < sizeof(mode_names) / sizeof(mode_names[0]); i++) {
		if (!strcmp(s, mode_names[i])) {
			*out = i;
			return true;
		}
	}
	return false;
}

/* ---- paths ---- */

/* One per Wayland display, so a nested blisswm gets its own wallpaper */
static void socket_path(char *out, size_t len) {
	const char *dir = getenv("XDG_RUNTIME_DIR"), *display = getenv("WAYLAND_DISPLAY");
	if (!display || !*display)
		display = "wayland-0";
	const char *base = strrchr(display, '/');
	snprintf(out, len, "%s/blisswall-%s.sock", dir ? dir : "/tmp", base ? base + 1 : display);
}

static void state_path(char *out, size_t len) {
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/wallpaper", state);
	else
		snprintf(out, len, "%s/.local/state/blisswm/wallpaper", home ? home : "/tmp");
}

static void state_save(const char *path, enum mode mode) {
	char file[1024];
	state_path(file, sizeof(file));
	FILE *f = fopen(file, "w");
	if (!f)
		return;
	fprintf(f, "%s %s\n", mode_names[mode], path);
	fclose(f);
}

static bool state_load(char *path, size_t len, enum mode *mode) {
	char file[1024], line[4200], name[16];
	state_path(file, sizeof(file));
	FILE *f = fopen(file, "r");
	if (!f)
		return false;
	bool ok = fgets(line, sizeof(line), f) != NULL;
	fclose(f);
	if (!ok)
		return false;
	line[strcspn(line, "\n")] = '\0';
	char *space = strchr(line, ' ');
	if (!space)
		return false;
	*space = '\0';
	snprintf(name, sizeof(name), "%.15s", line);
	if (!parse_mode(name, mode))
		*mode = MODE_FILL;
	snprintf(path, len, "%s", space + 1);
	return true;
}

/* ---- pictures ---- */

/* Decode, at most MAX_SIDE on the longest side, into a cairo surface */
static cairo_surface_t *decode(const char *path, char **err) {
	int w, h;
	if (!gdk_pixbuf_get_file_info(path, &w, &h)) {
		*err = "not an image I can read";
		return NULL;
	}
	GError *gerr = NULL;
	GdkPixbuf *pb = w > MAX_SIDE || h > MAX_SIDE ?
		gdk_pixbuf_new_from_file_at_scale(path, MAX_SIDE, MAX_SIDE, TRUE, &gerr) :
		gdk_pixbuf_new_from_file(path, &gerr);
	if (!pb) {
		g_clear_error(&gerr);
		*err = "couldn't decode it";
		return NULL;
	}
	/* Honour camera rotation, then RGB(A) rows to premultiplied ARGB */
	GdkPixbuf *rotated = gdk_pixbuf_apply_embedded_orientation(pb);
	g_object_unref(pb);
	pb = rotated;
	int width = gdk_pixbuf_get_width(pb), height = gdk_pixbuf_get_height(pb);
	int channels = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
	bool alpha = gdk_pixbuf_get_has_alpha(pb);
	const guchar *src = gdk_pixbuf_read_pixels(pb);
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	unsigned char *dst = cairo_image_surface_get_data(s);
	int dstride = cairo_image_surface_get_stride(s);
	for (int y = 0; y < height; y++) {
		uint32_t *row = (uint32_t *)(dst + y * dstride);
		const guchar *in = src + (size_t)y * stride;
		for (int x = 0; x < width; x++) {
			const guchar *p = in + x * channels;
			uint32_t a = alpha ? p[3] : 255;
			row[x] = a << 24 | (p[0] * a / 255) << 16 | (p[1] * a / 255) << 8 | (p[2] * a / 255);
		}
	}
	cairo_surface_mark_dirty(s);
	g_object_unref(pb);
	return s;
}

/* The picture laid out for an output, at its size in pixels */
static cairo_surface_t *compose(cairo_surface_t *image, int w, int h) {
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cairo_t *cr = cairo_create(out);
	theme_set_color(cr, W.theme.bg);
	cairo_paint(cr);
	if (image) {
		double iw = cairo_image_surface_get_width(image);
		double ih = cairo_image_surface_get_height(image);
		cairo_pattern_t *pat = cairo_pattern_create_for_surface(image);
		cairo_pattern_set_filter(pat, CAIRO_FILTER_GOOD);
		cairo_matrix_t m;
		double sx = w / iw, sy = h / ih;
		switch (W.mode) {
		case MODE_FILL: case MODE_FIT: {
			/* Fill covers the output (cropping), fit fits inside it; centred */
			double s = W.mode == MODE_FILL ? (sx > sy ? sx : sy) : (sx < sy ? sx : sy);
			cairo_matrix_init_identity(&m);
			cairo_matrix_translate(&m, (iw * s - w) / 2 / s, (ih * s - h) / 2 / s);
			cairo_matrix_scale(&m, 1 / s, 1 / s);
			break;
		}
		case MODE_STRETCH:
			cairo_matrix_init_scale(&m, 1 / sx, 1 / sy);
			break;
		case MODE_CENTER:
			cairo_matrix_init_translate(&m, (iw - w) / 2, (ih - h) / 2);
			break;
		case MODE_TILE:
			cairo_matrix_init_identity(&m);
			cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
			break;
		}
		cairo_pattern_set_matrix(pat, &m);
		cairo_set_source(cr, pat);
		if (W.mode == MODE_FIT || W.mode == MODE_CENTER) {
			/* Only where the picture is; the rest stays the theme's colour */
			double s = W.mode == MODE_FIT ? (sx < sy ? sx : sy) : 1;
			cairo_rectangle(cr, (w - iw * s) / 2, (h - ih * s) / 2, iw * s, ih * s);
			cairo_fill(cr);
		} else {
			cairo_paint(cr);
		}
		cairo_pattern_destroy(pat);
	}
	cairo_destroy(cr);
	return out;
}

/* ---- drawing ---- */

static void render(struct wall_output *o);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	struct wall_output *o = data;
	wl_callback_destroy(cb);
	o->frame = NULL;
	if (o->previous)
		render(o);
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void render(struct wall_output *o) {
	if (!o->configured || o->frame || !o->width)
		return;
	int w = o->width * o->scale, h = o->height * o->scale;
	if (!o->current || cairo_image_surface_get_width(o->current) != w ||
			cairo_image_surface_get_height(o->current) != h) {
		if (o->current)
			cairo_surface_destroy(o->current);
		o->current = compose(W.image, w, h);
	}
	struct buffer *b = buffer_pick(W.shm, o->buffers, w, h);
	if (!b)
		return;
	cairo_t *cr = cairo_create(b->cairo);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	bool fading = false;
	if (o->previous) {
		float p = (now_ms() - o->fade_start) / (float)FADE_MS;
		if (p >= 1) {
			cairo_surface_destroy(o->previous);
			o->previous = NULL;
		} else {
			/* Ease in and out: a fade that starts and lands softly */
			float e = p < 0.5f ? 2 * p * p : 1 - 2 * (1 - p) * (1 - p);
			cairo_set_source_surface(cr, o->previous, 0, 0);
			cairo_paint(cr);
			cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
			cairo_set_source_surface(cr, o->current, 0, 0);
			cairo_paint_with_alpha(cr, e);
			fading = true;
		}
	}
	if (!fading) {
		cairo_set_source_surface(cr, o->current, 0, 0);
		cairo_paint(cr);
	}
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(o->surface, o->scale);
	wl_surface_attach(o->surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(o->surface, 0, 0, w, h);
	if (fading) {
		o->frame = wl_surface_frame(o->surface);
		wl_callback_add_listener(o->frame, &frame_listener, o);
	}
	wl_surface_commit(o->surface);
	b->busy = true;
}

/* Show W.image everywhere; with fade, cross over from what was there */
static void show(bool fade) {
	struct wall_output *o;
	wl_list_for_each(o, &W.outputs, link) {
		if (o->previous) {
			cairo_surface_destroy(o->previous);
			o->previous = NULL;
		}
		if (fade && o->current) {
			o->previous = o->current;
			o->fade_start = now_ms();
		} else if (o->current) {
			cairo_surface_destroy(o->current);
		}
		o->current = NULL;
		if (o->frame) {
			wl_callback_destroy(o->frame);
			o->frame = NULL;
		}
		render(o);
	}
}

static bool set_wallpaper(const char *path, enum mode mode, bool fade, char **err) {
	cairo_surface_t *image = NULL;
	if (path && *path) {
		image = decode(path, err);
		if (!image)
			return false;
	}
	if (W.image)
		cairo_surface_destroy(W.image);
	W.image = image;
	W.mode = mode;
	snprintf(W.path, sizeof(W.path), "%s", path ? path : "");
	show(fade);
	state_save(W.path, W.mode);
	return true;
}

/* ---- outputs ---- */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial,
		uint32_t width, uint32_t height) {
	struct wall_output *o = data;
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	o->width = width;
	o->height = height;
	o->configured = true;
	render(o);
}

static void output_destroy(struct wall_output *o);

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	output_destroy(data);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static void output_geometry(void *data, struct wl_output *wo, int32_t x, int32_t y,
		int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model, int32_t t) {}
static void output_mode(void *data, struct wl_output *wo, uint32_t flags, int32_t w,
		int32_t h, int32_t refresh) {}
static void output_name(void *data, struct wl_output *wo, const char *name) {}
static void output_description(void *data, struct wl_output *wo, const char *d) {}

static void output_scale(void *data, struct wl_output *wo, int32_t factor) {
	struct wall_output *o = data;
	o->scale = factor > 0 ? factor : 1;
}

static void output_done(void *data, struct wl_output *wo) {
	struct wall_output *o = data;
	if (o->surface) {
		render(o);
		return;
	}
	o->surface = wl_compositor_create_surface(W.compositor);
	o->layer = zwlr_layer_shell_v1_get_layer_surface(W.layer_shell, o->surface, o->wl_output,
		ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "blisswall");
	zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
	zwlr_layer_surface_v1_set_anchor(o->layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
	/* The desktop doesn't take clicks */
	struct wl_region *none = wl_compositor_create_region(W.compositor);
	wl_surface_set_input_region(o->surface, none);
	wl_region_destroy(none);
	wl_surface_commit(o->surface);
}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

static void output_destroy(struct wall_output *o) {
	if (o->frame)
		wl_callback_destroy(o->frame);
	for (int i = 0; i < 2; i++)
		buffer_destroy(&o->buffers[i]);
	if (o->current)
		cairo_surface_destroy(o->current);
	if (o->previous)
		cairo_surface_destroy(o->previous);
	if (o->layer)
		zwlr_layer_surface_v1_destroy(o->layer);
	if (o->surface)
		wl_surface_destroy(o->surface);
	wl_output_release(o->wl_output);
	wl_list_remove(&o->link);
	free(o);
}

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	if (!strcmp(interface, wl_compositor_interface.name)) {
		W.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	} else if (!strcmp(interface, wl_shm_interface.name)) {
		W.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name)) {
		W.layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
			version < 4 ? version : 4);
	} else if (!strcmp(interface, wl_output_interface.name) && version >= 4) {
		struct wall_output *o = calloc(1, sizeof(*o));
		if (!o)
			return;
		o->global = name;
		o->scale = 1;
		o->wl_output = wl_registry_bind(registry, name, &wl_output_interface, 4);
		wl_output_add_listener(o->wl_output, &output_listener, o);
		wl_list_insert(W.outputs.prev, &o->link);
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
	struct wall_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &W.outputs, link)
		if (o->global == name)
			output_destroy(o);
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- random pick ---- */

static bool is_image(const char *name) {
	const char *dot = strrchr(name, '.');
	if (!dot)
		return false;
	const char *exts[] = {".png", ".jpg", ".jpeg", ".webp", ".avif", ".heic", ".bmp", ".gif"};
	for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
		if (!strcasecmp(dot, exts[i]))
			return true;
	return false;
}

/* A different picture from dir, or NULL */
static char *pick_random(const char *dir, const char *current) {
	DIR *d = opendir(dir);
	if (!d)
		return NULL;
	char **names = NULL;
	size_t n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || !is_image(e->d_name))
			continue;
		char *full;
		if (asprintf(&full, "%s/%s", dir, e->d_name) < 0)
			continue;
		if (n > 1 && current && !strcmp(full, current)) {
			free(full);
			continue;
		}
		char **grown = realloc(names, (n + 1) * sizeof(*grown));
		if (!grown) {
			free(full);
			break;
		}
		names = grown;
		names[n++] = full;
	}
	closedir(d);
	char *pick = NULL;
	if (n) {
		/* Not the one showing, when there's a choice */
		size_t i = (size_t)(now_ms() ^ getpid()) % n;
		if (n > 1 && current && !strcmp(names[i], current))
			i = (i + 1) % n;
		pick = names[i];
		names[i] = NULL;
	}
	for (size_t i = 0; i < n; i++)
		free(names[i]);
	free(names);
	return pick;
}

static void default_dir(char *out, size_t len) {
	const char *home = getenv("HOME");
	snprintf(out, len, "%s/%s", home ? home : "", DEFAULT_DIR);
}

/* ---- control socket ---- */

static void reply(int fd, const char *msg) {
	size_t len = strlen(msg);
	if (write(fd, msg, len) != (ssize_t)len) {
		/* the client went away */
	}
}

static void handle_command(int fd, char *line) {
	line[strcspn(line, "\r\n")] = '\0';
	char *err = NULL;
	if (!strncmp(line, "set ", 4)) {
		/* "set MODE PATH" */
		char *mode_s = line + 4, *path = strchr(mode_s, ' ');
		enum mode mode;
		if (!path || (*path = '\0', !parse_mode(mode_s, &mode))) {
			reply(fd, "error: set wants a mode and a path\n");
			return;
		}
		if (set_wallpaper(path + 1, mode, true, &err))
			reply(fd, "ok\n");
		else
			dprintf(fd, "error: %s: %s\n", path + 1, err);
	} else if (!strncmp(line, "random", 6)) {
		char dir[4096];
		if (line[6] == ' ' && line[7])
			snprintf(dir, sizeof(dir), "%.4095s", line + 7);
		else
			default_dir(dir, sizeof(dir));
		char *pick = pick_random(dir, W.path);
		if (!pick) {
			dprintf(fd, "error: no pictures in %s\n", dir);
			return;
		}
		if (set_wallpaper(pick, W.mode, true, &err))
			dprintf(fd, "%s\n", pick);
		else
			dprintf(fd, "error: %s: %s\n", pick, err);
		free(pick);
	} else if (!strncmp(line, "mode ", 5)) {
		enum mode mode;
		if (!parse_mode(line + 5, &mode)) {
			reply(fd, "error: modes are fill, fit, center, stretch and tile\n");
			return;
		}
		char path[4096];
		snprintf(path, sizeof(path), "%s", W.path);
		if (set_wallpaper(path, mode, true, &err))
			reply(fd, "ok\n");
		else
			dprintf(fd, "error: %s\n", err);
	} else if (!strcmp(line, "get")) {
		dprintf(fd, "%s %s\n", mode_names[W.mode], W.path);
	} else {
		reply(fd, "error: commands are set, random, mode and get\n");
	}
}

static void accept_client(void) {
	int fd = accept4(W.listen_fd, NULL, NULL, SOCK_CLOEXEC);
	if (fd < 0)
		return;
	/* One short line; don't let a silent client hang us */
	struct pollfd p = {fd, POLLIN, 0};
	char line[4200];
	ssize_t n = 0;
	if (poll(&p, 1, 1000) > 0)
		n = read(fd, line, sizeof(line) - 1);
	if (n > 0) {
		line[n] = '\0';
		handle_command(fd, line);
	}
	close(fd);
}

static int listen_socket(void) {
	char path[512];
	socket_path(path, sizeof(path));
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", path);
	/* A socket left by a crashed run is in the way; a live one isn't ours */
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
		fprintf(stderr, "blisswall: already running\n");
		close(fd);
		return -1;
	}
	unlink(path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Send one command line to the running daemon and read its reply.
 * false if it isn't running. */
bool wall_request(const char *line, char *reply, size_t len) {
	char path[512];
	socket_path(path, sizeof(path));
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return false;
	}
	ssize_t n = -1;
	if (write(fd, line, strlen(line)) >= 0)
		n = read(fd, reply, len - 1);
	close(fd);
	reply[n > 0 ? n : 0] = '\0';
	return n > 0;
}

int pick_main(void);

/* `blisswall set ...` and friends: talk to the running one */
static int client(int argc, char *argv[]) {
	char line[4200];
	const char *cmd = argv[1];
	char abs[4096];
	if (!strcmp(cmd, "set") && argc >= 3) {
		if (!realpath(argv[2], abs)) {
			fprintf(stderr, "blisswall: %s: %s\n", argv[2], strerror(errno));
			return 1;
		}
		const char *mode = argc >= 4 ? argv[3] : "fill";
		enum mode m;
		if (!parse_mode(mode, &m)) {
			fprintf(stderr, "blisswall: modes are fill, fit, center, stretch and tile\n");
			return 1;
		}
		snprintf(line, sizeof(line), "set %s %s\n", mode, abs);
	} else if (!strcmp(cmd, "random")) {
		if (argc >= 3 && realpath(argv[2], abs))
			snprintf(line, sizeof(line), "random %s\n", abs);
		else
			snprintf(line, sizeof(line), "random\n");
	} else if (!strcmp(cmd, "mode") && argc >= 3) {
		snprintf(line, sizeof(line), "mode %s\n", argv[2]);
	} else if (!strcmp(cmd, "get")) {
		snprintf(line, sizeof(line), "get\n");
	} else {
		fprintf(stderr, "usage: blisswall [set PATH [fill|fit|center|stretch|tile] | "
			"random [DIR] | mode MODE | get]\n");
		return strcmp(cmd, "-h") && strcmp(cmd, "--help");
	}

	char buf[4200];
	if (!wall_request(line, buf, sizeof(buf))) {
		/* Not running: remember it for when it starts */
		if (!strcmp(cmd, "set")) {
			enum mode m = MODE_FILL;
			parse_mode(argc >= 4 ? argv[3] : "fill", &m);
			state_save(abs, m);
			fprintf(stderr, "blisswall isn't running; it'll show this when it starts\n");
			return 0;
		}
		fprintf(stderr, "blisswall: isn't running\n");
		return 1;
	}
	bool failed = !strncmp(buf, "error", 5);
	if (strcmp(buf, "ok\n"))
		fputs(buf, failed ? stderr : stdout);
	return failed;
}

static void handle_signal(int sig) {
	W.running = false;
}

int main(int argc, char *argv[]) {
	if (argc > 1 && !strcmp(argv[1], "pick"))
		return pick_main();
	if (argc > 1)
		return client(argc, argv);

	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {.sa_handler = handle_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	W.listen_fd = listen_socket();
	if (W.listen_fd < 0)
		return 1;
	wl_list_init(&W.outputs);
	W.display = wl_display_connect(NULL);
	if (!W.display) {
		fprintf(stderr, "blisswall: can't connect to a Wayland compositor\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(W.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(W.display);
	if (!W.compositor || !W.shm || !W.layer_shell) {
		fprintf(stderr, "blisswall: the compositor doesn't support layer-shell\n");
		return 1;
	}
	theme_load(&W.theme);

	/* Whatever showed last time; the theme's colour if there's nothing */
	char path[4096];
	enum mode mode = MODE_FILL;
	char *err = NULL;
	if (!state_load(path, sizeof(path), &mode) || !set_wallpaper(path, mode, false, &err))
		set_wallpaper(NULL, MODE_FILL, false, &err);

	W.running = true;
	while (W.running) {
		while (wl_display_prepare_read(W.display) != 0)
			wl_display_dispatch_pending(W.display);
		wl_display_flush(W.display);
		struct pollfd fds[] = {
			{wl_display_get_fd(W.display), POLLIN, 0},
			{W.listen_fd, POLLIN, 0},
		};
		if (poll(fds, 2, -1) < 0) {
			wl_display_cancel_read(W.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(W.display) < 0)
				break;
		} else {
			wl_display_cancel_read(W.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break;
		if (wl_display_dispatch_pending(W.display) < 0)
			break;
		if (fds[1].revents)
			accept_client();
	}

	char sock[512];
	socket_path(sock, sizeof(sock));
	unlink(sock);
	struct wall_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &W.outputs, link)
		output_destroy(o);
	if (W.image)
		cairo_surface_destroy(W.image);
	wl_display_disconnect(W.display);
	return 0;
}
