#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "../common/shm.h"
#include "../common/theme.h"
#include "cursor-shape-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

/* `blisswall pick`: a small picker in the launcher's style. The wallpapers
 * folder as a grid of thumbnails, newest first; Enter or a click sets one
 * (with the daemon's crossfade) and the picker stays, so you can try
 * another; Escape or a click outside closes it.
 *
 * Thumbnails are made on worker threads, the visible ones first, and
 * cached in ~/.cache/blisswm/wallthumbs, so after the first time it opens
 * at once. */

#define COLS 4
#define ROWS 3
#define THUMB_W 176
#define THUMB_H 99
#define GAP 10
#define PAD 14
#define HEADER 40
#define BOX_W (2 * PAD + COLS * THUMB_W + (COLS - 1) * GAP)
#define BOX_H (HEADER + ROWS * THUMB_H + (ROWS - 1) * GAP + PAD)
#define FADE_MS 110
#define WORKERS 4 /* big pictures take a while to decode; share them out */

#define FONT "JetBrainsMono Nerd Font 10"
#define SMALL_FONT "JetBrainsMono Nerd Font 9"

bool wall_request(const char *line, char *reply, size_t len);

enum thumb_state { THUMB_NONE, THUMB_WORKING, THUMB_DONE, THUMB_FAILED };

struct item {
	char *path, *name;
	time_t mtime;
	off_t size;
	cairo_surface_t *thumb;
	enum thumb_state state;
};

static struct {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wl_seat *seat;
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	bool running;

	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	bool configured;
	int width, height, scale;
	struct buffer buffers[2];
	struct wl_callback *frame;
	bool dirty;
	uint64_t opened;

	struct xkb_context *xkb;
	struct xkb_keymap *keymap;
	struct xkb_state *xkb_state;
	int repeat_rate, repeat_delay, repeat_fd;
	uint32_t repeat_key;

	struct theme theme;
	char dir[1024];
	struct item *items;
	int nitems;
	int selected, scroll; /* scroll: first visible row */
	char current[4096], mode[16];
	bool daemon;
	double px, py, scroll_acc;

	/* The workers making thumbnails */
	pthread_t workers[WORKERS];
	pthread_mutex_t lock;
	pthread_cond_t wake;
	bool quit;
	int done_fd; /* eventfd: a thumbnail is ready */
} P = {.scale = 1, .repeat_fd = -1, .done_fd = -1};

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the folder ---- */

static int newest_first(const void *a, const void *b) {
	const struct item *x = a, *y = b;
	return x->mtime < y->mtime ? 1 : x->mtime > y->mtime ? -1 : strcmp(x->name, y->name);
}

static bool is_image(const char *name) {
	const char *dot = strrchr(name, '.');
	const char *exts[] = {".png", ".jpg", ".jpeg", ".webp", ".avif", ".heic", ".bmp", ".gif"};
	for (size_t i = 0; dot && i < sizeof(exts) / sizeof(exts[0]); i++)
		if (!strcasecmp(dot, exts[i]))
			return true;
	return false;
}

static void load_folder(void) {
	DIR *d = opendir(P.dir);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || !is_image(e->d_name))
			continue;
		char *path;
		if (asprintf(&path, "%s/%s", P.dir, e->d_name) < 0)
			continue;
		struct stat st;
		if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
			free(path);
			continue;
		}
		struct item *grown = realloc(P.items, (P.nitems + 1) * sizeof(*grown));
		if (!grown) {
			free(path);
			break;
		}
		P.items = grown;
		P.items[P.nitems++] = (struct item){
			.path = path, .name = strdup(e->d_name), .mtime = st.st_mtime, .size = st.st_size,
		};
	}
	closedir(d);
	qsort(P.items, P.nitems, sizeof(*P.items), newest_first);
}

/* ---- thumbnails, on the worker thread ---- */

static void cache_file(const struct item *it, int scale, char *out, size_t len) {
	/* FNV-1a over the path, size and time: a new version gets a new file */
	uint64_t h = 1469598103934665603ULL;
	char key[4200];
	snprintf(key, sizeof(key), "%s:%lld:%lld:%d", it->path, (long long)it->mtime,
		(long long)it->size, scale);
	for (const char *p = key; *p; p++)
		h = (h ^ (unsigned char)*p) * 1099511628211ULL;
	const char *cache = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	if (cache && *cache)
		snprintf(out, len, "%s/blisswm/wallthumbs/%016llx.png", cache, (unsigned long long)h);
	else
		snprintf(out, len, "%s/.cache/blisswm/wallthumbs/%016llx.png", home ? home : "/tmp",
			(unsigned long long)h);
}

static void mkdirs(const char *file) {
	char dir[1200];
	snprintf(dir, sizeof(dir), "%s", file);
	for (char *p = dir + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(dir, 0755);
			*p = '/';
		}
	}
}

/* Cropped to fill the thumbnail, like the wallpaper's own fill */
static cairo_surface_t *make_thumb(const char *path, int w, int h) {
	GError *err = NULL;
	GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, w * 2, h * 2, TRUE, &err);
	if (!pb) {
		g_clear_error(&err);
		return NULL;
	}
	GdkPixbuf *rotated = gdk_pixbuf_apply_embedded_orientation(pb);
	g_object_unref(pb);
	pb = rotated;
	int iw = gdk_pixbuf_get_width(pb), ih = gdk_pixbuf_get_height(pb);
	int channels = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
	bool alpha = gdk_pixbuf_get_has_alpha(pb);
	const guchar *src = gdk_pixbuf_read_pixels(pb);
	cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
	unsigned char *dst = cairo_image_surface_get_data(img);
	int dstride = cairo_image_surface_get_stride(img);
	for (int y = 0; y < ih; y++) {
		uint32_t *row = (uint32_t *)(dst + y * dstride);
		const guchar *in = src + (size_t)y * stride;
		for (int x = 0; x < iw; x++) {
			const guchar *p = in + x * channels;
			uint32_t a = alpha ? p[3] : 255;
			row[x] = a << 24 | (p[0] * a / 255) << 16 | (p[1] * a / 255) << 8 | (p[2] * a / 255);
		}
	}
	cairo_surface_mark_dirty(img);
	g_object_unref(pb);

	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
	cairo_t *cr = cairo_create(out);
	double s = (double)w / iw > (double)h / ih ? (double)w / iw : (double)h / ih;
	cairo_translate(cr, (w - iw * s) / 2, (h - ih * s) / 2);
	cairo_scale(cr, s, s);
	cairo_set_source_surface(cr, img, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
	cairo_paint(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(img);
	return out;
}

/* Next to make: the visible ones (and a row past them) first */
static int next_job(void) {
	int first = P.scroll * COLS, last = first + (ROWS + 1) * COLS;
	for (int i = first; i < last && i < P.nitems; i++)
		if (P.items[i].state == THUMB_NONE)
			return i;
	for (int i = 0; i < P.nitems; i++)
		if (P.items[i].state == THUMB_NONE)
			return i;
	return -1;
}

static void *worker(void *data) {
	pthread_mutex_lock(&P.lock);
	while (!P.quit) {
		int i = next_job();
		if (i < 0) {
			pthread_cond_wait(&P.wake, &P.lock);
			continue;
		}
		P.items[i].state = THUMB_WORKING;
		struct item it = P.items[i]; /* path and times don't change */
		int scale = P.scale;
		pthread_mutex_unlock(&P.lock);

		char cache[1200];
		cache_file(&it, scale, cache, sizeof(cache));
		cairo_surface_t *thumb = cairo_image_surface_create_from_png(cache);
		if (cairo_surface_status(thumb) != CAIRO_STATUS_SUCCESS) {
			cairo_surface_destroy(thumb);
			thumb = make_thumb(it.path, THUMB_W * scale, THUMB_H * scale);
			if (thumb) {
				mkdirs(cache);
				cairo_surface_write_to_png(thumb, cache);
			}
		}

		pthread_mutex_lock(&P.lock);
		P.items[i].thumb = thumb;
		P.items[i].state = thumb ? THUMB_DONE : THUMB_FAILED;
		uint64_t one = 1;
		if (write(P.done_fd, &one, sizeof(one)) < 0) {
			/* the main loop will catch up on the next one */
		}
	}
	pthread_mutex_unlock(&P.lock);
	return NULL;
}

/* ---- layout and drawing ---- */

static int rows_total(void) {
	return (P.nitems + COLS - 1) / COLS;
}

static int box_x(void) { return (P.width - BOX_W) / 2; }
static int box_y(void) { return P.height * 22 / 100; }

static void cell(int index, int *x, int *y) {
	int r = index / COLS - P.scroll, c = index % COLS;
	*x = box_x() + PAD + c * (THUMB_W + GAP);
	*y = box_y() + HEADER + r * (THUMB_H + GAP);
}

static int item_at(double x, double y) {
	for (int r = 0; r < ROWS; r++) {
		for (int c = 0; c < COLS; c++) {
			int i = (P.scroll + r) * COLS + c, cx, cy;
			if (i >= P.nitems)
				return -1;
			cell(i, &cx, &cy);
			if (x >= cx && x < cx + THUMB_W && y >= cy && y < cy + THUMB_H)
				return i;
		}
	}
	return -1;
}

static int text(cairo_t *cr, const char *font, const char *s, double x, double y, int width,
		struct color c) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *f = pango_font_description_from_string(font);
	pango_layout_set_font_description(l, f);
	pango_font_description_free(f);
	pango_layout_set_text(l, s, -1);
	if (width > 0) {
		pango_layout_set_width(l, width * PANGO_SCALE);
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_MIDDLE);
	}
	int w, h;
	pango_layout_get_pixel_size(l, &w, &h);
	theme_set_color(cr, c);
	cairo_move_to(cr, x, y - h / 2.0);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return w;
}

static void draw(cairo_t *cr) {
	struct theme *th = &P.theme;
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	int bx = box_x(), by = box_y();
	cairo_push_group(cr);
	theme_set_color(cr, th->bg);
	cairo_rectangle(cr, bx, by, BOX_W, BOX_H);
	cairo_fill(cr);

	/* Header: the selected picture's name, and how many there are */
	char count[64];
	snprintf(count, sizeof(count), P.daemon ? "%d pictures" : "blisswall isn't running",
		P.nitems);
	int cw = text(cr, SMALL_FONT, count, -1000, 0, 0, th->muted);
	text(cr, SMALL_FONT, count, bx + BOX_W - PAD - cw, by + HEADER / 2.0, 0,
		P.daemon ? th->muted : th->urgent);
	const char *name = P.nitems ? P.items[P.selected].name : "no pictures in ~/Pictures/wallpapers";
	text(cr, FONT, name, bx + PAD, by + HEADER / 2.0, BOX_W - 3 * PAD - cw, th->text);

	pthread_mutex_lock(&P.lock);
	for (int r = 0; r < ROWS; r++) {
		for (int c = 0; c < COLS; c++) {
			int i = (P.scroll + r) * COLS + c, x, y;
			if (i >= P.nitems)
				break;
			cell(i, &x, &y);
			struct item *it = &P.items[i];
			if (it->thumb) {
				cairo_save(cr);
				cairo_translate(cr, x, y);
				cairo_scale(cr, 1.0 / P.scale, 1.0 / P.scale);
				cairo_set_source_surface(cr, it->thumb, 0, 0);
				cairo_paint(cr);
				cairo_restore(cr);
			} else {
				theme_set_color(cr, it->state == THUMB_FAILED ? th->border : th->surface);
				cairo_rectangle(cr, x, y, THUMB_W, THUMB_H);
				cairo_fill(cr);
			}
			if (!strcmp(it->path, P.current)) {
				/* The one showing now: a small square in the corner */
				theme_set_color(cr, th->accent);
				cairo_rectangle(cr, x + THUMB_W - 12, y + 6, 6, 6);
				cairo_fill(cr);
			}
			if (i == P.selected) {
				theme_set_color(cr, th->accent);
				cairo_set_line_width(cr, 2);
				cairo_rectangle(cr, x - 2, y - 2, THUMB_W + 4, THUMB_H + 4);
				cairo_stroke(cr);
			}
		}
	}
	pthread_mutex_unlock(&P.lock);

	/* A thin scrollbar when there's more than fits */
	int total = rows_total();
	if (total > ROWS) {
		int track = ROWS * THUMB_H + (ROWS - 1) * GAP;
		int h = track * ROWS / total, top = track * P.scroll / total;
		theme_set_color(cr, th->border);
		cairo_rectangle(cr, bx + BOX_W - 5, by + HEADER + top, 2, h);
		cairo_fill(cr);
	}

	theme_set_color(cr, th->accent);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, bx + 0.5, by + 0.5, BOX_W - 1, BOX_H - 1);
	cairo_stroke(cr);
	cairo_pop_group_to_source(cr);
	float p = (now_ms() - P.opened) / (float)FADE_MS;
	cairo_paint_with_alpha(cr, p >= 1 ? 1 : p);
}

static void render(void);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	wl_callback_destroy(cb);
	P.frame = NULL;
	if (P.dirty || now_ms() - P.opened < FADE_MS)
		render();
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void render(void) {
	if (!P.configured || P.frame) {
		P.dirty = true;
		return;
	}
	struct buffer *b = buffer_pick(P.shm, P.buffers, P.width * P.scale, P.height * P.scale);
	if (!b) {
		P.dirty = true;
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, P.scale, P.scale);
	draw(cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(P.surface, P.scale);
	wl_surface_attach(P.surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(P.surface, 0, 0, b->width, b->height);
	P.frame = wl_surface_frame(P.surface);
	wl_callback_add_listener(P.frame, &frame_listener, NULL);
	wl_surface_commit(P.surface);
	b->busy = true;
	P.dirty = false;
}

static void redraw(void) {
	P.dirty = true;
	if (!P.frame)
		render();
}

/* ---- acting ---- */

static void select_item(int i) {
	if (!P.nitems)
		return;
	i = i < 0 ? 0 : i >= P.nitems ? P.nitems - 1 : i;
	P.selected = i;
	int row = i / COLS;
	if (row < P.scroll)
		P.scroll = row;
	if (row >= P.scroll + ROWS)
		P.scroll = row - ROWS + 1;
	/* What's visible now goes to the front of the workers' queue */
	pthread_mutex_lock(&P.lock);
	pthread_cond_broadcast(&P.wake);
	pthread_mutex_unlock(&P.lock);
	redraw();
}

static void set_selected(void) {
	if (!P.nitems || !P.daemon)
		return;
	char line[4200], reply[4200];
	snprintf(line, sizeof(line), "set %s %s\n", P.mode[0] ? P.mode : "fill",
		P.items[P.selected].path);
	if (wall_request(line, reply, sizeof(reply)) && !strncmp(reply, "ok", 2))
		snprintf(P.current, sizeof(P.current), "%s", P.items[P.selected].path);
	redraw();
}

static void handle_key(uint32_t key) {
	xkb_keysym_t sym = xkb_state_key_get_one_sym(P.xkb_state, key);
	switch (sym) {
	case XKB_KEY_Escape:
	case XKB_KEY_q:
		P.running = false;
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
	case XKB_KEY_space:
		set_selected();
		break;
	case XKB_KEY_Left: case XKB_KEY_h:
		select_item(P.selected - 1);
		break;
	case XKB_KEY_Right: case XKB_KEY_l:
		select_item(P.selected + 1);
		break;
	case XKB_KEY_Up: case XKB_KEY_k:
		select_item(P.selected - COLS);
		break;
	case XKB_KEY_Down: case XKB_KEY_j:
		select_item(P.selected + COLS);
		break;
	case XKB_KEY_Page_Up:
		select_item(P.selected - COLS * ROWS);
		break;
	case XKB_KEY_Page_Down:
		select_item(P.selected + COLS * ROWS);
		break;
	case XKB_KEY_Home:
		select_item(0);
		break;
	case XKB_KEY_End:
		select_item(P.nitems - 1);
		break;
	default:
		break;
	}
}

/* ---- Wayland ---- */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial,
		uint32_t width, uint32_t height) {
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	P.width = width;
	P.height = height;
	P.configured = true;
	render();
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	P.running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd,
		uint32_t size) {
	char *map = format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ?
		mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	close(fd);
	if (map == MAP_FAILED)
		return;
	struct xkb_keymap *km = xkb_keymap_new_from_string(P.xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km)
		return;
	xkb_state_unref(P.xkb_state);
	xkb_keymap_unref(P.keymap);
	P.keymap = km;
	P.xkb_state = xkb_state_new(km);
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s, struct wl_array *keys) {}

static void stop_repeat(void) {
	struct itimerspec off = {0};
	timerfd_settime(P.repeat_fd, 0, &off, NULL);
	P.repeat_key = 0;
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s) {
	stop_repeat();
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
		uint32_t key, uint32_t state) {
	if (!P.xkb_state)
		return;
	uint32_t code = key + 8;
	if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
		if (code == P.repeat_key)
			stop_repeat();
		return;
	}
	handle_key(code);
	/* Arrows held down keep moving; Enter doesn't keep setting */
	xkb_keysym_t sym = xkb_state_key_get_one_sym(P.xkb_state, code);
	bool movement = sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter && sym != XKB_KEY_space;
	if (P.running && movement && P.repeat_rate > 0 && xkb_keymap_key_repeats(P.keymap, code)) {
		P.repeat_key = code;
		struct itimerspec spec = {
			.it_value = {P.repeat_delay / 1000, (P.repeat_delay % 1000) * 1000000L},
			.it_interval = {0, 1000000000L / P.repeat_rate},
		};
		timerfd_settime(P.repeat_fd, 0, &spec, NULL);
	}
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
		uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
	if (P.xkb_state)
		xkb_state_update_mask(P.xkb_state, dep, lat, lock, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
	P.repeat_rate = rate;
	P.repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap,
	.enter = keyboard_enter,
	.leave = keyboard_leave,
	.key = keyboard_key,
	.modifiers = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	P.px = wl_fixed_to_double(x);
	P.py = wl_fixed_to_double(y);
	if (P.cursor_device)
		wp_cursor_shape_device_v1_set_shape(P.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x,
		wl_fixed_t y) {
	P.px = wl_fixed_to_double(x);
	P.py = wl_fixed_to_double(y);
	int i = item_at(P.px, P.py);
	if (i >= 0 && i != P.selected) {
		P.selected = i;
		redraw();
	}
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state) {
	if (state != WL_POINTER_BUTTON_STATE_PRESSED)
		return;
	bool inside = P.px >= box_x() && P.px < box_x() + BOX_W &&
		P.py >= box_y() && P.py < box_y() + BOX_H;
	if (!inside) {
		P.running = false;
		return;
	}
	int i = item_at(P.px, P.py);
	if (i >= 0 && button == 0x110) {
		P.selected = i;
		set_selected();
	}
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
		wl_fixed_t value) {
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
		P.scroll_acc += wl_fixed_to_double(value);
}

static void pointer_frame(void *data, struct wl_pointer *p) {
	/* A wheel notch moves a row */
	int max = rows_total() - ROWS;
	bool moved = false;
	while (P.scroll_acc >= 10) {
		if (P.scroll < max) {
			P.scroll++;
			moved = true;
		}
		P.scroll_acc -= 10;
	}
	while (P.scroll_acc <= -10) {
		if (P.scroll > 0) {
			P.scroll--;
			moved = true;
		}
		P.scroll_acc += 10;
	}
	if (moved) {
		/* Keep the selection in view, then wake the worker for the new rows */
		int first = P.scroll * COLS, last = (P.scroll + ROWS) * COLS - 1;
		if (P.selected < first || P.selected > last)
			P.selected = P.selected < first ? first : last < P.nitems ? last : P.nitems - 1;
		select_item(P.selected);
	}
}

static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t s) {}
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a) {
	P.scroll_acc = 0;
}
static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t a, int32_t d) {}

static const struct wl_pointer_listener pointer_listener = {
	.enter = pointer_enter,
	.leave = pointer_leave,
	.motion = pointer_motion,
	.button = pointer_button,
	.axis = pointer_axis,
	.frame = pointer_frame,
	.axis_source = pointer_axis_source,
	.axis_stop = pointer_axis_stop,
	.axis_discrete = pointer_axis_discrete,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !P.keyboard) {
		P.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(P.keyboard, &keyboard_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !P.pointer) {
		P.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(P.pointer, &pointer_listener, NULL);
		if (P.cursor_shape)
			P.cursor_device = wp_cursor_shape_manager_v1_get_pointer(P.cursor_shape, P.pointer);
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	if (!strcmp(interface, wl_compositor_interface.name))
		P.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	else if (!strcmp(interface, wl_shm_interface.name))
		P.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name))
		P.layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
			version < 4 ? version : 4);
	else if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name))
		P.cursor_shape = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
	else if (!strcmp(interface, wl_seat_interface.name) && !P.seat) {
		P.seat = wl_registry_bind(registry, name, &wl_seat_interface, version < 5 ? version : 5);
		wl_seat_add_listener(P.seat, &seat_listener, NULL);
	}
}

static void registry_global_remove(void *data, struct wl_registry *r, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

static void handle_signal(int sig) {
	P.running = false;
}

int pick_main(void) {
	const char *home = getenv("HOME");
	snprintf(P.dir, sizeof(P.dir), "%s/Pictures/wallpapers", home ? home : "");
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {.sa_handler = handle_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	P.display = wl_display_connect(NULL);
	if (!P.display) {
		fprintf(stderr, "blisswall: can't connect to a Wayland compositor\n");
		return 1;
	}
	P.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	P.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	P.done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	struct wl_registry *registry = wl_display_get_registry(P.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(P.display);
	if (!P.compositor || !P.shm || !P.layer_shell) {
		fprintf(stderr, "blisswall: the compositor doesn't support layer-shell\n");
		return 1;
	}
	theme_load(&P.theme);
	load_folder();

	/* What's showing, to mark it and start there */
	char reply[4200];
	P.daemon = wall_request("get\n", reply, sizeof(reply));
	if (P.daemon) {
		reply[strcspn(reply, "\n")] = '\0';
		char *space = strchr(reply, ' ');
		if (space) {
			*space = '\0';
			snprintf(P.mode, sizeof(P.mode), "%.15s", reply);
			snprintf(P.current, sizeof(P.current), "%s", space + 1);
		}
	}
	for (int i = 0; i < P.nitems; i++)
		if (!strcmp(P.items[i].path, P.current))
			P.selected = i;
	P.scroll = P.selected / COLS >= ROWS ? P.selected / COLS - ROWS + 1 : 0;

	pthread_mutex_init(&P.lock, NULL);
	pthread_cond_init(&P.wake, NULL);
	for (int i = 0; i < WORKERS; i++)
		pthread_create(&P.workers[i], NULL, worker, NULL);

	P.surface = wl_compositor_create_surface(P.compositor);
	P.layer = zwlr_layer_shell_v1_get_layer_surface(P.layer_shell, P.surface, NULL,
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "blisswall-pick");
	zwlr_layer_surface_v1_add_listener(P.layer, &layer_listener, NULL);
	zwlr_layer_surface_v1_set_anchor(P.layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(P.layer, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(P.layer,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	wl_surface_commit(P.surface);
	P.opened = now_ms();

	P.running = true;
	while (P.running) {
		while (wl_display_prepare_read(P.display) != 0)
			wl_display_dispatch_pending(P.display);
		wl_display_flush(P.display);
		struct pollfd fds[] = {
			{wl_display_get_fd(P.display), POLLIN, 0},
			{P.repeat_fd, POLLIN, 0},
			{P.done_fd, POLLIN, 0},
		};
		if (poll(fds, 3, -1) < 0) {
			wl_display_cancel_read(P.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(P.display) < 0)
				break;
		} else {
			wl_display_cancel_read(P.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break;
		if (wl_display_dispatch_pending(P.display) < 0)
			break;
		uint64_t n;
		if (fds[1].revents && read(P.repeat_fd, &n, sizeof(n)) > 0 && P.repeat_key)
			for (uint64_t i = 0; i < n && P.running; i++)
				handle_key(P.repeat_key);
		if (fds[2].revents && read(P.done_fd, &n, sizeof(n)) > 0)
			redraw();
	}

	/* Close the window first, then let the worker finish what it's on */
	zwlr_layer_surface_v1_destroy(P.layer);
	wl_surface_destroy(P.surface);
	wl_display_flush(P.display);
	pthread_mutex_lock(&P.lock);
	P.quit = true;
	pthread_cond_broadcast(&P.wake);
	pthread_mutex_unlock(&P.lock);
	for (int i = 0; i < WORKERS; i++)
		pthread_join(P.workers[i], NULL);
	for (int i = 0; i < 2; i++)
		buffer_destroy(&P.buffers[i]);
	for (int i = 0; i < P.nitems; i++) {
		free(P.items[i].path);
		free(P.items[i].name);
		if (P.items[i].thumb)
			cairo_surface_destroy(P.items[i].thumb);
	}
	free(P.items);
	wl_display_disconnect(P.display);
	return 0;
}
