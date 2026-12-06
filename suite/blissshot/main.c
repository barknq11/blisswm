#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "../common/ipc.h"
#include "../common/shm.h"
#include "../common/theme.h"
#include "cursor-shape-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

/* blissshot: the blisswm suite's screenshot tool.
 *
 *   blissshot [region]   freeze the screen and pick: drag a box, or click a
 *                        window; Enter takes the whole screen, Escape cancels
 *   blissshot screen     the focused output
 *   blissshot window     the focused window
 *   blissshot record     start a screen recording, or stop it (record.c)
 *   blissshot mic        the mic in the recording, on or off
 *
 * The picture goes to ~/Pictures/Screenshots and the clipboard, and a
 * notification shows it; clicking that opens it. Screens are captured with
 * wlr-screencopy before anything is drawn, so region mode picks from a
 * still frame: menus and tooltips stay as they were. */

#define DRAG_START 4

struct shot_output {
	struct wl_list link;
	struct wl_output *wl_output;
	char *name;
	int x, y, width, height; /* logical, layout coordinates */
	int scale;

	/* The capture */
	struct zwlr_screencopy_frame_v1 *frame;
	struct wl_buffer *capture_buffer;
	void *capture_data;
	size_t capture_size;
	uint32_t format;
	int cap_w, cap_h, cap_stride;
	bool y_invert, captured, failed;
	cairo_surface_t *image; /* the frozen frame, in pixels */

	/* The overlay we pick on */
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	bool configured;
	struct buffer buffers[2];
	struct wl_callback *frame_cb;
	bool dirty;
};

struct rect {
	int x, y, width, height;
};

static struct {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct zwlr_screencopy_manager_v1 *screencopy;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wl_keyboard *keyboard;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	struct xkb_context *xkb;
	struct xkb_keymap *keymap;
	struct xkb_state *xkb_state;
	struct wl_list outputs;
	struct theme theme;
	bool running;

	/* Picking */
	struct shot_output *pointer_output;
	double px, py;         /* layout coordinates */
	bool pressed, dragging;
	double ax, ay;         /* where the drag started */
	struct rect windows[64];
	int nwindows;
	bool done, cancelled;
	struct rect result;
	struct shot_output *result_output;
} S;

/* ---- outputs ---- */

static void output_geometry(void *data, struct wl_output *wo, int32_t x, int32_t y,
		int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model, int32_t t) {}

static void output_mode(void *data, struct wl_output *wo, uint32_t flags, int32_t w, int32_t h,
		int32_t refresh) {
	struct shot_output *o = data;
	if (flags & WL_OUTPUT_MODE_CURRENT) {
		o->width = w;
		o->height = h;
	}
}

static void output_done(void *data, struct wl_output *wo) {}

static void output_scale(void *data, struct wl_output *wo, int32_t factor) {
	struct shot_output *o = data;
	o->scale = factor > 0 ? factor : 1;
}

static void output_name(void *data, struct wl_output *wo, const char *name) {
	struct shot_output *o = data;
	free(o->name);
	o->name = strdup(name);
}

static void output_description(void *data, struct wl_output *wo, const char *d) {}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

/* ---- capture ---- */

static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t format,
		uint32_t width, uint32_t height, uint32_t stride) {
	struct shot_output *o = data;
	o->format = format;
	o->cap_w = width;
	o->cap_h = height;
	o->cap_stride = stride;
}

static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags) {
	struct shot_output *o = data;
	o->y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
}

/* Shared memory in the format and stride the compositor asked for */
static void copy_into_buffer(struct shot_output *o) {
	o->capture_size = (size_t)o->cap_stride * o->cap_h;
	int fd = memfd_create("blissshot", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, o->capture_size) < 0) {
		o->failed = true;
		if (fd >= 0)
			close(fd);
		return;
	}
	o->capture_data = mmap(NULL, o->capture_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (o->capture_data == MAP_FAILED) {
		o->capture_data = NULL;
		o->failed = true;
		close(fd);
		return;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(S.shm, fd, o->capture_size);
	o->capture_buffer = wl_shm_pool_create_buffer(pool, 0, o->cap_w, o->cap_h, o->cap_stride,
		o->format);
	wl_shm_pool_destroy(pool);
	close(fd);
	zwlr_screencopy_frame_v1_copy(o->frame, o->capture_buffer);
}

static void frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame) {
	copy_into_buffer(data);
}

/* Where red, green and blue sit in a pixel of the formats compositors
 * offer for capture (little-endian, so ARGB8888 is stored B, G, R, A);
 * NVIDIA hands out 3-byte BGR888 */
static bool pixel_layout(uint32_t format, int *bpp, int *r, int *g, int *b) {
	switch (format) {
	case WL_SHM_FORMAT_ARGB8888: case WL_SHM_FORMAT_XRGB8888:
		*bpp = 4; *b = 0; *g = 1; *r = 2; return true;
	case WL_SHM_FORMAT_ABGR8888: case WL_SHM_FORMAT_XBGR8888:
		*bpp = 4; *r = 0; *g = 1; *b = 2; return true;
	case WL_SHM_FORMAT_RGB888:
		*bpp = 3; *b = 0; *g = 1; *r = 2; return true;
	case WL_SHM_FORMAT_BGR888:
		*bpp = 3; *r = 0; *g = 1; *b = 2; return true;
	default:
		return false;
	}
}

/* Into a cairo surface: flipped if needed, opaque (a screen's alpha means
 * nothing) */
static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t sec_hi,
		uint32_t sec_lo, uint32_t nsec) {
	struct shot_output *o = data;
	int bpp, ri, gi, bi;
	if (!o->capture_data || !pixel_layout(o->format, &bpp, &ri, &gi, &bi) ||
			o->cap_stride < o->cap_w * bpp) {
		fprintf(stderr, "blissshot: the screen came in a format I can't read (0x%08x)\n",
			o->format);
		o->failed = true;
		zwlr_screencopy_frame_v1_destroy(frame);
		o->frame = NULL;
		return;
	}
	o->image = cairo_image_surface_create(CAIRO_FORMAT_RGB24, o->cap_w, o->cap_h);
	uint8_t *dst = cairo_image_surface_get_data(o->image);
	int dstride = cairo_image_surface_get_stride(o->image);
	for (int y = 0; y < o->cap_h; y++) {
		const uint8_t *in = (const uint8_t *)o->capture_data +
			(size_t)(o->y_invert ? o->cap_h - 1 - y : y) * o->cap_stride;
		uint32_t *out = (uint32_t *)(dst + (size_t)y * dstride);
		for (int x = 0; x < o->cap_w; x++, in += bpp)
			out[x] = 0xff000000u | (uint32_t)in[ri] << 16 | (uint32_t)in[gi] << 8 | in[bi];
	}
	cairo_surface_mark_dirty(o->image);
	o->captured = true;
	zwlr_screencopy_frame_v1_destroy(frame);
	o->frame = NULL;
}

static void frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
	struct shot_output *o = data;
	o->failed = true;
	zwlr_screencopy_frame_v1_destroy(frame);
	o->frame = NULL;
}

static void frame_damage(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y,
		uint32_t w, uint32_t h) {}

static void frame_linux_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t format,
		uint32_t w, uint32_t h) {}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
	.buffer = frame_buffer,
	.flags = frame_flags,
	.ready = frame_ready,
	.failed = frame_failed,
	.damage = frame_damage,
	.linux_dmabuf = frame_linux_dmabuf,
	.buffer_done = frame_buffer_done,
};

static bool capture_all(void) {
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link) {
		o->frame = zwlr_screencopy_manager_v1_capture_output(S.screencopy, 0, o->wl_output);
		zwlr_screencopy_frame_v1_add_listener(o->frame, &frame_listener, o);
	}
	/* Version 1 and 2 send no buffer_done: copy after the buffer event */
	bool v3 = zwlr_screencopy_manager_v1_get_version(S.screencopy) >= 3;
	wl_display_roundtrip(S.display);
	if (!v3)
		wl_list_for_each(o, &S.outputs, link)
			if (o->frame && !o->capture_buffer)
				copy_into_buffer(o);
	for (;;) {
		bool pending = false;
		wl_list_for_each(o, &S.outputs, link)
			if (!o->captured && !o->failed)
				pending = true;
		if (!pending)
			break;
		if (wl_display_dispatch(S.display) < 0)
			return false;
	}
	wl_list_for_each(o, &S.outputs, link)
		if (o->failed)
			return false;
	return true;
}

/* ---- picking a region ---- */

static struct shot_output *output_at(double x, double y) {
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link)
		if (x >= o->x && x < o->x + o->width && y >= o->y && y < o->y + o->height)
			return o;
	return NULL;
}

static struct rect selection(void) {
	int x0 = S.ax < S.px ? S.ax : S.px, y0 = S.ay < S.py ? S.ay : S.py;
	int x1 = S.ax > S.px ? S.ax : S.px, y1 = S.ay > S.py ? S.ay : S.py;
	return (struct rect){x0, y0, x1 - x0, y1 - y0};
}

/* The window under (x, y). blisswm lists windows in tiling order, not
 * stacking order, so take the smallest one there: a floating window over a
 * tiled one is always the smaller of the two. */
static int window_at(double x, double y) {
	int best = -1;
	long best_area = 0;
	for (int i = 0; i < S.nwindows; i++) {
		struct rect *r = &S.windows[i];
		long area = (long)r->width * r->height;
		if (x >= r->x && x < r->x + r->width && y >= r->y && y < r->y + r->height &&
				(best < 0 || area < best_area)) {
			best = i;
			best_area = area;
		}
	}
	return best;
}

static void load_windows(void) {
	struct json *reply = bliss_request("get windows");
	struct json *list = json_get(reply, "result");
	struct json *ws = NULL;
	struct json *wreply = bliss_request("get workspaces");
	ws = json_get(wreply, "result");
	for (size_t i = 0; i < json_len(list) && S.nwindows < 64; i++) {
		struct json *w = json_at(list, i);
		/* Only what's on screen: windows on an active workspace */
		int id = (int)json_num(json_get(w, "workspace"), 0);
		const char *out = json_str(json_get(w, "output"), "");
		bool visible = false;
		for (size_t j = 0; j < json_len(ws); j++) {
			struct json *k = json_at(ws, j);
			if ((int)json_num(json_get(k, "id"), -1) == id &&
					!strcmp(json_str(json_get(k, "output"), ""), out) &&
					json_bool(json_get(k, "active"), false))
				visible = true;
		}
		if (!visible)
			continue;
		S.windows[S.nwindows++] = (struct rect){
			(int)json_num(json_get(w, "x"), 0), (int)json_num(json_get(w, "y"), 0),
			(int)json_num(json_get(w, "width"), 0), (int)json_num(json_get(w, "height"), 0),
		};
	}
	json_free(reply);
	json_free(wreply);
}

static void finish(struct rect r, struct shot_output *o) {
	S.result = r;
	S.result_output = o;
	S.done = true;
	S.running = false;
}

static void draw_label(cairo_t *cr, struct rect sel, int surface_h) {
	char text[32];
	snprintf(text, sizeof(text), "%d × %d", sel.width, sel.height);
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *f = pango_font_description_from_string("JetBrainsMono Nerd Font 9");
	pango_layout_set_font_description(l, f);
	pango_font_description_free(f);
	pango_layout_set_text(l, text, -1);
	int w, h;
	pango_layout_get_pixel_size(l, &w, &h);
	/* Below the box, or inside its bottom if there's no room */
	double x = sel.x, y = sel.y + sel.height + 6;
	if (y + h + 6 > surface_h)
		y = sel.y + sel.height - h - 10;
	theme_set_color(cr, S.theme.bg);
	cairo_rectangle(cr, x, y, w + 12, h + 4);
	cairo_fill(cr);
	theme_set_color(cr, S.theme.text);
	cairo_move_to(cr, x + 6, y + 2);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

static void render(struct shot_output *o);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	struct shot_output *o = data;
	wl_callback_destroy(cb);
	o->frame_cb = NULL;
	if (o->dirty)
		render(o);
}

static const struct wl_callback_listener redraw_listener = {.done = frame_done};

static void render(struct shot_output *o) {
	if (!o->configured || o->frame_cb) {
		o->dirty = true;
		return;
	}
	int pw = o->width * o->scale, ph = o->height * o->scale;
	struct buffer *b = buffer_pick(S.shm, o->buffers, pw, ph);
	if (!b) {
		o->dirty = true;
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	/* The frozen frame, dimmed */
	cairo_set_source_surface(cr, o->image, 0, 0);
	cairo_paint(cr);
	cairo_scale(cr, o->scale, o->scale);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
	cairo_paint(cr);

	struct rect sel = {0};
	bool have = false;
	if (S.dragging) {
		sel = selection();
		have = true;
	} else if (S.pointer_output == o) {
		int i = window_at(S.px, S.py);
		if (i >= 0) {
			sel = S.windows[i];
			have = true;
		}
	}
	if (have) {
		/* Into this output's coordinates, then undimmed inside */
		sel.x -= o->x;
		sel.y -= o->y;
		cairo_save(cr);
		cairo_rectangle(cr, sel.x, sel.y, sel.width, sel.height);
		cairo_clip(cr);
		cairo_scale(cr, 1.0 / o->scale, 1.0 / o->scale);
		cairo_set_source_surface(cr, o->image, 0, 0);
		cairo_paint(cr);
		cairo_restore(cr);
		theme_set_color(cr, S.theme.accent);
		cairo_set_line_width(cr, 1);
		cairo_rectangle(cr, sel.x + 0.5, sel.y + 0.5, sel.width - 1, sel.height - 1);
		cairo_stroke(cr);
		if (S.dragging)
			draw_label(cr, sel, o->height);
	}
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(o->surface, o->scale);
	wl_surface_attach(o->surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(o->surface, 0, 0, pw, ph);
	o->frame_cb = wl_surface_frame(o->surface);
	wl_callback_add_listener(o->frame_cb, &redraw_listener, o);
	wl_surface_commit(o->surface);
	b->busy = true;
	o->dirty = false;
}

static void redraw_all(void) {
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link)
		render(o);
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial,
		uint32_t width, uint32_t height) {
	struct shot_output *o = data;
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	o->configured = true;
	render(o);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	S.cancelled = true;
	S.running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

/* ---- pointer and keys while picking ---- */

static struct shot_output *output_of_surface(struct wl_surface *s) {
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link)
		if (o->surface == s)
			return o;
	return NULL;
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
	S.pointer_output = output_of_surface(surface);
	if (S.pointer_output) {
		S.px = S.pointer_output->x + wl_fixed_to_double(x);
		S.py = S.pointer_output->y + wl_fixed_to_double(y);
	}
	if (S.cursor_device)
		wp_cursor_shape_device_v1_set_shape(S.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
	redraw_all();
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface) {}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x,
		wl_fixed_t y) {
	if (!S.pointer_output)
		return;
	S.px = S.pointer_output->x + wl_fixed_to_double(x);
	S.py = S.pointer_output->y + wl_fixed_to_double(y);
	if (S.pressed && !S.dragging &&
			(S.px - S.ax) * (S.px - S.ax) + (S.py - S.ay) * (S.py - S.ay) > DRAG_START * DRAG_START)
		S.dragging = true;
	redraw_all();
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state) {
	if (button == 0x111) { /* right click cancels */
		S.cancelled = true;
		S.running = false;
		return;
	}
	if (button != 0x110)
		return;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		S.pressed = true;
		S.ax = S.px;
		S.ay = S.py;
		return;
	}
	S.pressed = false;
	struct shot_output *o = output_at(S.ax, S.ay);
	if (S.dragging) {
		struct rect r = selection();
		if (r.width > 0 && r.height > 0)
			finish(r, o);
		return;
	}
	/* A click: the window under it, or the whole output */
	int i = window_at(S.px, S.py);
	if (i >= 0)
		finish(S.windows[i], o);
	else if (o)
		finish((struct rect){o->x, o->y, o->width, o->height}, o);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static void pointer_frame(void *data, struct wl_pointer *p) {}
static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t s) {}
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a) {}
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

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd,
		uint32_t size) {
	char *map = format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ?
		mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	close(fd);
	if (map == MAP_FAILED)
		return;
	struct xkb_keymap *km = xkb_keymap_new_from_string(S.xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km)
		return;
	xkb_state_unref(S.xkb_state);
	xkb_keymap_unref(S.keymap);
	S.keymap = km;
	S.xkb_state = xkb_state_new(km);
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s, struct wl_array *keys) {}
static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s) {}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
		uint32_t key, uint32_t state) {
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !S.xkb_state)
		return;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(S.xkb_state, key + 8);
	if (sym == XKB_KEY_Escape || sym == XKB_KEY_q) {
		S.cancelled = true;
		S.running = false;
	} else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) {
		/* The whole output under the pointer */
		struct shot_output *o = S.pointer_output ? S.pointer_output :
			wl_container_of(S.outputs.next, o, link);
		finish((struct rect){o->x, o->y, o->width, o->height}, o);
	}
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
		uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
	if (S.xkb_state)
		xkb_state_update_mask(S.xkb_state, dep, lat, lock, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t r, int32_t d) {}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap,
	.enter = keyboard_enter,
	.leave = keyboard_leave,
	.key = keyboard_key,
	.modifiers = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !S.pointer) {
		S.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(S.pointer, &pointer_listener, NULL);
		if (S.cursor_shape)
			S.cursor_device = wp_cursor_shape_manager_v1_get_pointer(S.cursor_shape, S.pointer);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !S.keyboard) {
		S.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(S.keyboard, &keyboard_listener, NULL);
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	if (!strcmp(interface, wl_compositor_interface.name)) {
		S.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	} else if (!strcmp(interface, wl_shm_interface.name)) {
		S.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name)) {
		S.layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
			version < 4 ? version : 4);
	} else if (!strcmp(interface, zwlr_screencopy_manager_v1_interface.name)) {
		S.screencopy = wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface,
			version < 3 ? version : 3);
	} else if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name)) {
		S.cursor_shape = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
	} else if (!strcmp(interface, wl_seat_interface.name) && !S.seat) {
		S.seat = wl_registry_bind(registry, name, &wl_seat_interface, version < 5 ? version : 5);
		wl_seat_add_listener(S.seat, &seat_listener, NULL);
	} else if (!strcmp(interface, wl_output_interface.name) && version >= 4) {
		struct shot_output *o = calloc(1, sizeof(*o));
		if (!o)
			return;
		o->scale = 1;
		o->wl_output = wl_registry_bind(registry, name, &wl_output_interface, 4);
		wl_output_add_listener(o->wl_output, &output_listener, o);
		wl_list_insert(S.outputs.prev, &o->link);
	}
}

static void registry_global_remove(void *data, struct wl_registry *r, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* wl_output gives modes in pixels and no place in the layout; blisswm
 * knows both, by name. Without it, assume one output at 0,0. */
static void place_outputs(void) {
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link) {
		o->x = o->y = 0;
		o->width /= o->scale;
		o->height /= o->scale;
	}
	struct json *reply = bliss_request("get outputs");
	struct json *list = json_get(reply, "result");
	for (size_t i = 0; i < json_len(list); i++) {
		struct json *j = json_at(list, i);
		const char *name = json_str(json_get(j, "name"), "");
		wl_list_for_each(o, &S.outputs, link) {
			if (!o->name || strcmp(o->name, name))
				continue;
			o->x = (int)json_num(json_get(j, "x"), 0);
			o->y = (int)json_num(json_get(j, "y"), 0);
			o->width = (int)json_num(json_get(j, "width"), o->width);
			o->height = (int)json_num(json_get(j, "height"), o->height);
		}
	}
	json_free(reply);
}

static bool pick_region(void) {
	load_windows();
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link) {
		o->surface = wl_compositor_create_surface(S.compositor);
		o->layer = zwlr_layer_shell_v1_get_layer_surface(S.layer_shell, o->surface, o->wl_output,
			ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "blissshot");
		zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
		zwlr_layer_surface_v1_set_anchor(o->layer,
			ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
		zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
		zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer,
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
		wl_surface_commit(o->surface);
	}
	S.running = true;
	while (S.running && wl_display_dispatch(S.display) >= 0)
		;
	/* Gone from the screen before anything else happens */
	wl_list_for_each(o, &S.outputs, link) {
		if (o->frame_cb)
			wl_callback_destroy(o->frame_cb);
		zwlr_layer_surface_v1_destroy(o->layer);
		wl_surface_destroy(o->surface);
		for (int i = 0; i < 2; i++)
			buffer_destroy(&o->buffers[i]);
	}
	wl_display_roundtrip(S.display);
	return S.done && !S.cancelled;
}

/* ---- saving ---- */

static struct shot_output *find_output(const char *name) {
	struct shot_output *o;
	wl_list_for_each(o, &S.outputs, link)
		if (o->name && name && !strcmp(o->name, name))
			return o;
	return wl_list_empty(&S.outputs) ? NULL : wl_container_of(S.outputs.next, o, link);
}

static bool focused_output_rect(void) {
	struct json *reply = bliss_request("get outputs");
	struct json *list = json_get(reply, "result");
	const char *name = NULL;
	for (size_t i = 0; i < json_len(list); i++)
		if (json_bool(json_get(json_at(list, i), "focused"), false))
			name = json_str(json_get(json_at(list, i), "name"), NULL);
	struct shot_output *o = find_output(name);
	json_free(reply);
	if (!o)
		return false;
	finish((struct rect){o->x, o->y, o->width, o->height}, o);
	return true;
}

static bool focused_window_rect(void) {
	struct json *reply = bliss_request("get focused");
	struct json *w = json_get(reply, "result");
	bool ok = w && w->type == JSON_OBJECT;
	if (ok) {
		struct rect r = {
			(int)json_num(json_get(w, "x"), 0), (int)json_num(json_get(w, "y"), 0),
			(int)json_num(json_get(w, "width"), 0), (int)json_num(json_get(w, "height"), 0),
		};
		finish(r, output_at(r.x + r.width / 2.0, r.y + r.height / 2.0));
	}
	json_free(reply);
	return ok && S.result_output;
}

/* Crop the frozen frame and write it out; returns the file */
static char *save(void) {
	struct shot_output *o = S.result_output;
	struct rect r = S.result;
	/* Clip to the output it started on, in its pixels */
	int x0 = (r.x - o->x) * o->scale, y0 = (r.y - o->y) * o->scale;
	int x1 = x0 + r.width * o->scale, y1 = y0 + r.height * o->scale;
	x0 = x0 < 0 ? 0 : x0;
	y0 = y0 < 0 ? 0 : y0;
	x1 = x1 > o->cap_w ? o->cap_w : x1;
	y1 = y1 > o->cap_h ? o->cap_h : y1;
	if (x1 <= x0 || y1 <= y0)
		return NULL;
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, x1 - x0, y1 - y0);
	cairo_t *cr = cairo_create(out);
	cairo_set_source_surface(cr, o->image, -x0, -y0);
	cairo_paint(cr);
	cairo_destroy(cr);

	const char *home = getenv("HOME");
	char dir[1024], *file;
	/* ~/Pictures may not exist yet either */
	snprintf(dir, sizeof(dir), "%s/Pictures", home ? home : "/tmp");
	mkdir(dir, 0755);
	snprintf(dir, sizeof(dir), "%s/Pictures/Screenshots", home ? home : "/tmp");
	mkdir(dir, 0755);
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char stamp[64];
	strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &tm);
	if (asprintf(&file, "%s/%s.png", dir, stamp) < 0)
		file = NULL;
	/* Two in the same second get a number */
	for (int n = 2; file && access(file, F_OK) == 0 && n < 100; n++) {
		free(file);
		if (asprintf(&file, "%s/%s-%d.png", dir, stamp, n) < 0)
			file = NULL;
	}
	if (file && cairo_surface_write_to_png(out, file) != CAIRO_STATUS_SUCCESS) {
		free(file);
		file = NULL;
	}
	cairo_surface_destroy(out);
	return file;
}

/* Clipboard and the notification, from a child that outlives us: wl-copy
 * serves the clipboard, and notify-send waits for a click to open it */
static void hand_off(const char *file) {
	pid_t pid = fork();
	if (pid != 0)
		return;
	setsid();
	signal(SIGCHLD, SIG_DFL);
	int null = open("/dev/null", O_RDWR);
	if (null >= 0) {
		dup2(null, STDIN_FILENO);
		dup2(null, STDOUT_FILENO);
		dup2(null, STDERR_FILENO);
	}
	execl("/bin/sh", "sh", "-c",
		"wl-copy -t image/png < \"$1\"\n"
		"a=$(notify-send -a Screenshot -i \"$1\" -h \"string:image-path:$1\" "
		"-A default=Open -A folder='Show in folder' 'Screenshot' \"Copied, and saved as ${1##*/}\")\n"
		"case \"$a\" in default) exec xdg-open \"$1\" ;; "
		"folder) exec xdg-open \"${1%/*}\" ;; esac",
		"sh", file, (char *)NULL);
	_exit(127);
}

int record_main(void);
int record_mic(void);

int main(int argc, char *argv[]) {
	const char *mode = argc > 1 ? argv[1] : "region";
	if (!strcmp(mode, "record"))
		return record_main();
	if (!strcmp(mode, "mic"))
		return record_mic();
	if (strcmp(mode, "region") && strcmp(mode, "screen") && strcmp(mode, "window")) {
		fprintf(stderr, "usage: blissshot [region | screen | window | record | mic]\n"
			"  record  start recording the screen, or stop and save it\n"
			"  mic     the microphone in the recording, on or off\n");
		return strcmp(mode, "-h") && strcmp(mode, "--help");
	}
	signal(SIGCHLD, SIG_IGN);
	wl_list_init(&S.outputs);
	S.display = wl_display_connect(NULL);
	if (!S.display) {
		fprintf(stderr, "blissshot: can't connect to a Wayland compositor\n");
		return 1;
	}
	S.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct wl_registry *registry = wl_display_get_registry(S.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(S.display);
	wl_display_roundtrip(S.display); /* the outputs' details */
	if (!S.screencopy || !S.shm || wl_list_empty(&S.outputs)) {
		fprintf(stderr, "blissshot: the compositor can't share the screen (wlr-screencopy)\n");
		return 1;
	}
	theme_load(&S.theme);
	place_outputs();

	/* The frame first, before any of our own surfaces exist */
	if (!capture_all()) {
		fprintf(stderr, "blissshot: capturing the screen failed\n");
		return 1;
	}

	bool chosen = !strcmp(mode, "screen") ? focused_output_rect() :
		!strcmp(mode, "window") ? focused_window_rect() : pick_region();
	if (!chosen)
		return S.cancelled ? 0 : 1;

	char *file = save();
	if (!file) {
		fprintf(stderr, "blissshot: couldn't save the screenshot\n");
		return 1;
	}
	printf("%s\n", file);
	fflush(stdout);
	hand_off(file);
	free(file);
	wl_display_disconnect(S.display);
	return 0;
}
