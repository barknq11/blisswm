#define _GNU_SOURCE
#include <errno.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "../common/ipc.h"
#include "../common/shm.h"
#include "../common/theme.h"
#include "cursors.h"
#include "cursor-shape-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

/* blisstheme: the theme picker, in the launcher's style. Two pages, Tab
 * between them:
 *
 * Theme: every theme blisswm can find, each tile a small desktop drawn in
 * that theme's own colours.
 * Cursor: every cursor theme installed, each tile showing its arrow, hand,
 * text beam and busy cursor; - and + change the size.
 *
 * Enter or a click switches to it and writes it into the config, so it
 * stays; everything changes at once, and the picker stays open so you can
 * try another. Escape or a click outside closes it. */

#define COLS 5
#define ROWS 3
#define TILE_W 168
#define TILE_H 104
#define LABEL_H 26
#define GAP 10
#define PAD 14
#define HEADER 40
#define BOX_W (2 * PAD + COLS * TILE_W + (COLS - 1) * GAP)
#define BOX_H (HEADER + ROWS * TILE_H + (ROWS - 1) * GAP + PAD)
#define FADE_MS 110

#define FONT "JetBrainsMono Nerd Font 10"
#define BOLD_FONT "JetBrainsMono Nerd Font Bold 10"
#define SMALL_FONT "JetBrainsMono Nerd Font 9"

struct item {
	char *name, *title;
	struct theme colors;
	bool current;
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

	struct theme theme; /* the picker's own colours: the current theme */
	struct item *items;
	int nitems;
	int selected, scroll; /* scroll: first visible row */
	char error[256];
	double px, py, scroll_acc;

	bool cursor_page; /* the second page: cursor themes */
	char cursor_current[256];
	int cursor_size;
	double tab_theme[2], tab_cursor[2]; /* the page labels' x ranges, for clicks */
} P = {.scale = 1, .repeat_fd = -1};

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* How many tiles the page showing has */
static int count(void) {
	return P.cursor_page ? cursors_count() : P.nitems;
}

/* ---- the themes ---- */

static void color(struct json *j, const char *key, struct color *c) {
	const char *hex = json_str(json_get(j, key), NULL);
	unsigned int r, g, b;
	if (hex && sscanf(hex, "#%02x%02x%02x", &r, &g, &b) == 3)
		*c = (struct color){r / 255.0, g / 255.0, b / 255.0};
}

static void free_items(void) {
	for (int i = 0; i < P.nitems; i++) {
		free(P.items[i].name);
		free(P.items[i].title);
	}
	free(P.items);
	P.items = NULL;
	P.nitems = 0;
}

/* Asks blisswm again: after a switch, `current` has moved */
static bool load_themes(void) {
	struct json *reply = bliss_request("get themes");
	struct json *list = json_get(reply, "result");
	if (!reply || !json_len(list)) {
		json_free(reply);
		return false;
	}
	free_items();
	P.items = calloc(json_len(list), sizeof(*P.items));
	if (!P.items)
		abort();
	for (size_t i = 0; i < json_len(list); i++) {
		struct json *t = json_at(list, i);
		struct item *it = &P.items[P.nitems++];
		it->name = strdup(json_str(json_get(t, "name"), "?"));
		it->title = strdup(json_str(json_get(t, "title"), it->name));
		it->current = json_bool(json_get(t, "current"), false);
		struct theme *c = &it->colors;
		color(t, "bg", &c->bg);
		color(t, "surface", &c->surface);
		color(t, "border", &c->border);
		color(t, "accent", &c->accent);
		color(t, "text", &c->text);
		color(t, "muted", &c->muted);
		color(t, "urgent", &c->urgent);
	}
	json_free(reply);
	return true;
}

/* ---- layout and drawing ---- */

static int rows_total(void) {
	return (count() + COLS - 1) / COLS;
}

static int box_x(void) { return (P.width - BOX_W) / 2; }
static int box_y(void) { return P.height * 20 / 100; }

static void cell(int index, int *x, int *y) {
	int r = index / COLS - P.scroll, c = index % COLS;
	*x = box_x() + PAD + c * (TILE_W + GAP);
	*y = box_y() + HEADER + r * (TILE_H + GAP);
}

static int item_at(double x, double y) {
	for (int r = 0; r < ROWS; r++) {
		for (int c = 0; c < COLS; c++) {
			int i = (P.scroll + r) * COLS + c, cx, cy;
			if (i >= count())
				return -1;
			cell(i, &cx, &cy);
			if (x >= cx && x < cx + TILE_W && y >= cy && y < cy + TILE_H)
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
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	}
	int w, h;
	pango_layout_get_pixel_size(l, &w, &h);
	theme_set_color(cr, c);
	cairo_move_to(cr, x, y - h / 2.0);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return w;
}

static void rect(cairo_t *cr, double x, double y, double w, double h, struct color c) {
	theme_set_color(cr, c);
	cairo_rectangle(cr, x, y, w, h);
	cairo_fill(cr);
}

/* A small desktop in the theme's colours: a sidebar, a title and a line of
 * text, and a card with an accent pill; the theme's name underneath */
static void draw_tile(cairo_t *cr, const struct item *it, double x, double y) {
	const struct theme *c = &it->colors;
	double body = TILE_H - LABEL_H;
	rect(cr, x, y, TILE_W, TILE_H, c->bg);
	rect(cr, x + 6, y + 6, 30, body - 6, c->surface);
	rect(cr, x + 36, y + 6, 1, body - 6, c->border);
	rect(cr, x + 46, y + 14, 46, 4, c->text);
	rect(cr, x + 46, y + 23, 76, 3, c->muted);
	rect(cr, x + 46, y + 34, TILE_W - 56, 30, c->surface);
	theme_set_color(cr, c->border);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, x + 46.5, y + 34.5, TILE_W - 57, 29);
	cairo_stroke(cr);
	rect(cr, x + 53, y + 46, 20, 6, c->accent);
	rect(cr, x + 80, y + 47.5, 48, 3, c->muted);
	text(cr, BOLD_FONT, it->title, x + 10, y + body + LABEL_H / 2.0 - 2, TILE_W - 20, c->text);
	/* Its own edge, so a dark tile still reads on a dark picker */
	theme_set_color(cr, c->border);
	cairo_rectangle(cr, x + 0.5, y + 0.5, TILE_W - 1, TILE_H - 1);
	cairo_stroke(cr);
}

/* A cursor theme: its arrow, hand, text beam and busy cursor on the
 * picker's own surface colour, the name underneath */
static void draw_cursor_tile(cairo_t *cr, struct cursor_theme *t, double x, double y) {
	const struct theme *th = &P.theme;
	double body = TILE_H - LABEL_H;
	cursors_preview(t, 32);
	rect(cr, x, y, TILE_W, TILE_H, th->surface);
	int slot = (TILE_W - 16) / CURSOR_SHAPES;
	for (int i = 0; i < CURSOR_SHAPES; i++) {
		cairo_surface_t *img = t->shapes[i];
		if (!img)
			continue;
		int w = cairo_image_surface_get_width(img), h = cairo_image_surface_get_height(img);
		double k = 32.0 / (w > h ? w : h);
		if (k > 1)
			k = 1;
		cairo_save(cr);
		cairo_translate(cr, x + 8 + i * slot + (slot - w * k) / 2, y + (body - h * k) / 2 + 2);
		cairo_scale(cr, k, k);
		cairo_set_source_surface(cr, img, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
		cairo_restore(cr);
	}
	text(cr, BOLD_FONT, t->title, x + 10, y + body + LABEL_H / 2.0 - 2, TILE_W - 20, th->text);
	theme_set_color(cr, th->border);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, x + 0.5, y + 0.5, TILE_W - 1, TILE_H - 1);
	cairo_stroke(cr);
}

static bool is_current(int i) {
	if (P.cursor_page)
		return !strcmp(cursors_get(i)->name, P.cursor_current);
	return P.items[i].current;
}

static void draw(cairo_t *cr) {
	struct theme *th = &P.theme;
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	int bx = box_x(), by = box_y();
	cairo_push_group(cr);
	rect(cr, bx, by, BOX_W, BOX_H, th->bg);

	/* Header: the two pages (Tab between them), the selected one's name,
	 * and what Enter does or what went wrong */
	char hint_buf[96];
	if (P.cursor_page)
		snprintf(hint_buf, sizeof(hint_buf), "size %d  (- +)   Enter or click to use it",
			P.cursor_size);
	const char *hint = P.error[0] ? P.error : P.cursor_page ? hint_buf : "Enter or click to use it";
	int hw = text(cr, SMALL_FONT, hint, -1000, 0, 0, th->muted);
	text(cr, SMALL_FONT, hint, bx + BOX_W - PAD - hw, by + HEADER / 2.0, 0,
		P.error[0] ? th->urgent : th->muted);
	double lx = bx + PAD;
	int tw = text(cr, BOLD_FONT, "Theme", lx, by + HEADER / 2.0, 0,
		P.cursor_page ? th->muted : th->text);
	P.tab_theme[0] = lx, P.tab_theme[1] = lx + tw;
	lx += tw + 12;
	int cw = text(cr, BOLD_FONT, "Cursor", lx, by + HEADER / 2.0, 0,
		P.cursor_page ? th->text : th->muted);
	P.tab_cursor[0] = lx, P.tab_cursor[1] = lx + cw;
	/* The page you're on is underlined in the accent */
	double *on = P.cursor_page ? P.tab_cursor : P.tab_theme;
	rect(cr, on[0], by + HEADER / 2.0 + 10, on[1] - on[0], 2, th->accent);
	lx += cw + 14;
	if (count()) {
		const char *title = P.cursor_page ? cursors_get(P.selected)->title :
			P.items[P.selected].title;
		char line[300];
		snprintf(line, sizeof(line), "%s%s", title, is_current(P.selected) ? "  (in use)" : "");
		text(cr, FONT, line, lx, by + HEADER / 2.0, bx + BOX_W - 2 * PAD - hw - lx, th->muted);
	}

	for (int r = 0; r < ROWS; r++) {
		for (int c = 0; c < COLS; c++) {
			int i = (P.scroll + r) * COLS + c, x, y;
			if (i >= count())
				break;
			cell(i, &x, &y);
			if (P.cursor_page)
				draw_cursor_tile(cr, cursors_get(i), x, y);
			else
				draw_tile(cr, &P.items[i], x, y);
			if (is_current(i)) {
				/* The one in use: a small square in the corner */
				rect(cr, x + TILE_W - 14, y + 8, 6, 6,
					P.cursor_page ? th->accent : P.items[i].colors.accent);
			}
			if (i == P.selected) {
				theme_set_color(cr, th->accent);
				cairo_set_line_width(cr, 2);
				cairo_rectangle(cr, x - 2, y - 2, TILE_W + 4, TILE_H + 4);
				cairo_stroke(cr);
			}
		}
	}

	/* A thin scrollbar when there's more than fits */
	int total = rows_total();
	if (total > ROWS) {
		int track = ROWS * TILE_H + (ROWS - 1) * GAP;
		int h = track * ROWS / total, top = track * P.scroll / total;
		rect(cr, bx + BOX_W - 5, by + HEADER + top, 2, h, th->border);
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
	if (!count())
		return;
	i = i < 0 ? 0 : i >= count() ? count() - 1 : i;
	P.selected = i;
	int row = i / COLS;
	if (row < P.scroll)
		P.scroll = row;
	if (row >= P.scroll + ROWS)
		P.scroll = row - ROWS + 1;
	redraw();
}

/* blisswm switches its pointer and writes the config's cursor line; the
 * apps hear about it from us */
static void use_cursor(void) {
	struct cursor_theme *t = cursors_get(P.selected);
	if (!t)
		return;
	char command[400];
	snprintf(command, sizeof(command), "cursor save %s %d", t->name, P.cursor_size);
	struct json *reply = bliss_request(command);
	P.error[0] = '\0';
	if (!reply || !json_bool(json_get(reply, "ok"), false)) {
		snprintf(P.error, sizeof(P.error), "%s",
			json_str(json_get(reply, "error"), "blisswm didn't answer"));
	} else {
		snprintf(P.cursor_current, sizeof(P.cursor_current), "%s", t->name);
		cursors_apply_apps(t->name, P.cursor_size);
	}
	json_free(reply);
	redraw();
}

/* Bigger or smaller, through the usual cursor sizes; on at once if the
 * selected theme is the one in use */
static void cursor_resize(int dir) {
	static const int sizes[] = {16, 24, 32, 40, 48, 64, 96};
	int n = sizeof(sizes) / sizeof(sizes[0]), at = 0;
	for (int i = 0; i < n; i++)
		if (sizes[i] <= P.cursor_size)
			at = i;
	at += dir;
	P.cursor_size = sizes[at < 0 ? 0 : at >= n ? n - 1 : at];
	if (P.cursor_current[0] && cursors_get(P.selected) &&
			!strcmp(cursors_get(P.selected)->name, P.cursor_current))
		use_cursor();
	redraw();
}

/* The other page, starting on what's in use there */
static void switch_page(bool cursors) {
	if (P.cursor_page == cursors)
		return;
	P.cursor_page = cursors;
	P.error[0] = '\0';
	P.selected = P.scroll = 0;
	for (int i = 0; i < count(); i++)
		if (is_current(i))
			P.selected = i;
	P.scroll = P.selected / COLS >= ROWS ? P.selected / COLS - ROWS + 1 : 0;
	select_item(P.selected);
}

/* Switch to it and keep it: blisswm writes the config's theme line */
static void use_selected(void) {
	if (P.cursor_page) {
		use_cursor();
		return;
	}
	if (!P.nitems)
		return;
	char command[128], *name = strdup(P.items[P.selected].name);
	snprintf(command, sizeof(command), "theme save %s", name);
	struct json *reply = bliss_request(command);
	P.error[0] = '\0';
	if (!reply || !json_bool(json_get(reply, "ok"), false))
		snprintf(P.error, sizeof(P.error), "%s",
			json_str(json_get(reply, "error"), "blisswm didn't answer"));
	json_free(reply);
	/* Recolour ourselves, and find it again in the new list */
	theme_load(&P.theme);
	load_themes();
	for (int i = 0; i < P.nitems; i++)
		if (!strcmp(P.items[i].name, name))
			P.selected = i;
	free(name);
	select_item(P.selected);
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
		use_selected();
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
	case XKB_KEY_Home:
		select_item(0);
		break;
	case XKB_KEY_End:
		select_item(count() - 1);
		break;
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab:
		switch_page(!P.cursor_page);
		break;
	case XKB_KEY_minus:
	case XKB_KEY_KP_Subtract:
		if (P.cursor_page)
			cursor_resize(-1);
		break;
	case XKB_KEY_plus:
	case XKB_KEY_equal:
	case XKB_KEY_KP_Add:
		if (P.cursor_page)
			cursor_resize(1);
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
	/* Arrows held down keep moving; Enter doesn't keep switching */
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
	/* The page labels in the header */
	if (P.py < box_y() + HEADER) {
		if (P.px >= P.tab_theme[0] && P.px < P.tab_theme[1])
			switch_page(false);
		else if (P.px >= P.tab_cursor[0] && P.px < P.tab_cursor[1])
			switch_page(true);
		return;
	}
	int i = item_at(P.px, P.py);
	if (i >= 0 && button == 0x110) {
		P.selected = i;
		use_selected();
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
		int first = P.scroll * COLS, last = (P.scroll + ROWS) * COLS - 1;
		if (P.selected < first || P.selected > last)
			P.selected = P.selected < first ? first : last < count() ? last : count() - 1;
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

static void usage(void) {
	printf("Usage: blisstheme [cursor | apply]\n\n"
		"The theme picker: every theme blisswm can find, drawn in its own colours,\n"
		"and (Tab, or `blisstheme cursor`) every cursor theme installed. Arrows or\n"
		"the mouse choose, Enter or a click switches to it and saves it in the\n"
		"config, - and + size the cursor, Escape closes.\n\n"
		"apply   give the current theme to your apps: GTK, Qt/KDE, Alacritty,\n"
		"        kitty, foot, rofi and VS Code (blisswm runs it when the theme\n"
		"        changes)\n");
}

int apply_main(void);

int main(int argc, char **argv) {
	if (argc == 2 && !strcmp(argv[1], "apply"))
		return apply_main();
	bool cursor_page = argc == 2 && !strcmp(argv[1], "cursor");
	if (argc > 1 && !cursor_page) {
		usage();
		return strcmp(argv[1], "-h") && strcmp(argv[1], "--help") ? 1 : 0;
	}
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {.sa_handler = handle_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (!load_themes()) {
		fprintf(stderr, "blisstheme: blisswm isn't running, or has no themes\n");
		return 1;
	}
	theme_load(&P.theme);
	for (int i = 0; i < P.nitems; i++)
		if (P.items[i].current)
			P.selected = i;
	P.scroll = P.selected / COLS >= ROWS ? P.selected / COLS - ROWS + 1 : 0;

	/* The cursor page: what's installed, and what blisswm is showing */
	cursors_load();
	P.cursor_size = 24;
	struct json *cur = bliss_request("get cursor");
	struct json *res = json_get(cur, "result");
	snprintf(P.cursor_current, sizeof(P.cursor_current), "%s",
		json_str(json_get(res, "theme"), ""));
	if (json_num(json_get(res, "size"), 0) > 0)
		P.cursor_size = (int)json_num(json_get(res, "size"), 24);
	json_free(cur);
	if (cursor_page)
		switch_page(true);

	P.display = wl_display_connect(NULL);
	if (!P.display) {
		fprintf(stderr, "blisstheme: can't connect to a Wayland compositor\n");
		return 1;
	}
	P.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	P.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	struct wl_registry *registry = wl_display_get_registry(P.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(P.display);
	if (!P.compositor || !P.shm || !P.layer_shell) {
		fprintf(stderr, "blisstheme: the compositor doesn't support layer-shell\n");
		return 1;
	}

	P.surface = wl_compositor_create_surface(P.compositor);
	P.layer = zwlr_layer_shell_v1_get_layer_surface(P.layer_shell, P.surface, NULL,
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "blisstheme");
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
		};
		if (poll(fds, 2, -1) < 0) {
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
	}

	zwlr_layer_surface_v1_destroy(P.layer);
	wl_surface_destroy(P.surface);
	wl_display_flush(P.display);
	for (int i = 0; i < 2; i++)
		buffer_destroy(&P.buffers[i]);
	free_items();
	cursors_free();
	wl_display_disconnect(P.display);
	return 0;
}
