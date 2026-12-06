#define _POSIX_C_SOURCE 200809L
#include <pango/pangocairo.h>
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

/* The OSD: when volume or brightness changes from somewhere other than the
 * bar (keys, pavucontrol, an app), a square box at the bottom of the screen
 * shows the icon, a level and the number, then fades away. Clicks go
 * through it. Changes made by scrolling the bar don't show it: the bar
 * already does. */

#define WIDTH 300
#define HEIGHT 52
#define BOTTOM 64      /* from the screen's bottom edge */
#define SHOW_MS 1400   /* after the last change */
#define FADE_IN_MS 120
#define FADE_OUT_MS 220
#define LEVEL_MS 120   /* the level glides to its new value */

#define FONT "JetBrainsMono Nerd Font 10"
#define ICON_FONT "Material Symbols Outlined 18"

static struct {
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	bool configured;
	struct buffer buffers[2];
	struct wl_callback *frame;
	bool dirty;

	enum osd_kind kind;
	int value;
	bool muted;
	double shown_value, from_value; /* the level, gliding */
	uint64_t changed, appeared, hide_at, hiding;
	int timer_fd;
} osd = {.timer_fd = -1};

static PangoFontDescription *font, *icon_font;
static char osd_text[64]; /* OSD_LAYOUT's line */

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static float ease_out(float p) {
	float q = 1 - p;
	return 1 - q * q * q;
}

int osd_init(void) {
	osd.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	return osd.timer_fd;
}

static void arm(uint64_t at) {
	struct itimerspec spec = {.it_value = {at / 1000, (at % 1000) * 1000000}};
	timerfd_settime(osd.timer_fd, TFD_TIMER_ABSTIME, &spec, NULL);
}

static void render(void);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	wl_callback_destroy(cb);
	osd.frame = NULL;
	render();
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer,
		uint32_t serial, uint32_t width, uint32_t height) {
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	osd.configured = true;
	render();
}

static void destroy(void) {
	if (osd.frame)
		wl_callback_destroy(osd.frame);
	osd.frame = NULL;
	for (int i = 0; i < 2; i++)
		buffer_destroy(&osd.buffers[i]);
	if (osd.layer)
		zwlr_layer_surface_v1_destroy(osd.layer);
	if (osd.surface)
		wl_surface_destroy(osd.surface);
	osd.layer = NULL;
	osd.surface = NULL;
	osd.configured = false;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	destroy();
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static void create(void) {
	osd.surface = wl_compositor_create_surface(bar.compositor);
	/* Overlay, so it shows over a fullscreen game when you change the volume */
	osd.layer = zwlr_layer_shell_v1_get_layer_surface(bar.layer_shell, osd.surface, NULL,
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "blissosd");
	zwlr_layer_surface_v1_add_listener(osd.layer, &layer_listener, NULL);
	zwlr_layer_surface_v1_set_anchor(osd.layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
	zwlr_layer_surface_v1_set_margin(osd.layer, 0, 0, BOTTOM, 0);
	zwlr_layer_surface_v1_set_size(osd.layer, WIDTH, HEIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(osd.layer, -1);
	/* Clicks go through: an empty input region */
	struct wl_region *none = wl_compositor_create_region(bar.compositor);
	wl_surface_set_input_region(osd.surface, none);
	wl_region_destroy(none);
	wl_surface_commit(osd.surface);
}

static const char *icon(void) {
	if (osd.kind == OSD_NIGHTLIGHT)
		return osd.value ? "\xef\x80\xbd" : "\xee\x94\x98"; /* nightlight, light_mode */
	if (osd.kind == OSD_LAYOUT)
		return "\xee\x8c\x92"; /* keyboard */
	if (osd.kind == OSD_BRIGHTNESS)
		return osd.value < 34 ? "\xee\x86\xad" : osd.value < 67 ? "\xee\x86\xae" : "\xee\x86\xac";
	if (osd.muted)
		return "\xee\x81\x8f"; /* volume_off */
	return osd.value == 0 ? "\xee\x81\x8e" : osd.value < 50 ? "\xee\x81\x8d" : "\xee\x81\x90";
}

static int show_text(cairo_t *cr, PangoFontDescription *f, const char *s, double x,
		struct color c, bool right_align, bool ink_center) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, f);
	pango_layout_set_text(l, s, -1);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	double y = ink_center ? (HEIGHT - ink.height) / 2.0 - ink.y : (HEIGHT - logical.height) / 2.0;
	theme_set_color(cr, c);
	cairo_move_to(cr, right_align ? x - logical.width : x, y);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return logical.width;
}

static void draw(cairo_t *cr, double alpha) {
	if (!font) {
		font = pango_font_description_from_string(FONT);
		icon_font = pango_font_description_from_string(ICON_FONT);
	}
	struct theme *th = &bar.theme;
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	cairo_push_group(cr);
	theme_set_color(cr, th->bg);
	cairo_paint(cr);
	theme_set_color(cr, th->border);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, WIDTH - 1, HEIGHT - 1);
	cairo_stroke(cr);

	struct color fg = osd.muted ? th->muted : th->text;
	int x = 16;
	x += show_text(cr, icon_font, icon(), x, fg, false, true) + 14;
	if (osd.kind == OSD_NIGHTLIGHT || osd.kind == OSD_LAYOUT) {
		show_text(cr, font, osd.kind == OSD_LAYOUT ? osd_text :
			osd.value ? "Night light on" : "Night light off", x, fg, false, false);
		cairo_pop_group_to_source(cr);
		cairo_paint_with_alpha(cr, alpha);
		return;
	}
	char num[16];
	if (osd.muted && osd.kind == OSD_VOLUME)
		snprintf(num, sizeof(num), "mute");
	else
		snprintf(num, sizeof(num), "%d%%", osd.value);
	/* Room for "100%" so the level doesn't jump as the number changes */
	int num_w = show_text(cr, font, "100%", -1000, fg, false, false);
	show_text(cr, font, num, WIDTH - 16, fg, true, false);

	/* The level: a flat track and a square fill */
	int track_x = x, track_w = WIDTH - 16 - num_w - 14 - x, track_h = 6;
	double track_y = (HEIGHT - track_h) / 2.0;
	theme_set_color(cr, th->surface);
	cairo_rectangle(cr, track_x, track_y, track_w, track_h);
	cairo_fill(cr);
	double level = osd.shown_value < 0 ? 0 : osd.shown_value > 100 ? 100 : osd.shown_value;
	theme_set_color(cr, osd.muted ? th->muted : th->accent);
	cairo_rectangle(cr, track_x, track_y, track_w * level / 100, track_h);
	cairo_fill(cr);

	cairo_pop_group_to_source(cr);
	cairo_paint_with_alpha(cr, alpha);
}

static void render(void) {
	if (!osd.surface)
		return;
	if (!osd.configured || osd.frame) {
		osd.dirty = true;
		return;
	}
	uint64_t now = now_ms();
	double alpha = 1;
	bool animating = false;
	if (now - osd.appeared < FADE_IN_MS) {
		alpha = ease_out((now - osd.appeared) / (float)FADE_IN_MS);
		animating = true;
	}
	if (osd.hiding) {
		float p = (now - osd.hiding) / (float)FADE_OUT_MS;
		if (p >= 1) {
			destroy();
			return;
		}
		alpha *= 1 - p;
		animating = true;
	}
	float lp = (now - osd.changed) / (float)LEVEL_MS;
	if (lp < 1) {
		osd.shown_value = osd.from_value + (osd.value - osd.from_value) * ease_out(lp);
		animating = true;
	} else {
		osd.shown_value = osd.value;
	}

	int scale = 1;
	struct bar_output *o;
	wl_list_for_each(o, &bar.outputs, link)
		if (o->scale > scale)
			scale = o->scale;
	struct buffer *b = buffer_pick(bar.shm, osd.buffers, WIDTH * scale, HEIGHT * scale);
	if (!b) {
		osd.dirty = true;
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, scale, scale);
	draw(cr, alpha);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(osd.surface, scale);
	wl_surface_attach(osd.surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(osd.surface, 0, 0, b->width, b->height);
	/* Frames only while something moves; the timer wakes us to hide */
	if (animating) {
		osd.frame = wl_surface_frame(osd.surface);
		wl_callback_add_listener(osd.frame, &frame_listener, NULL);
	}
	wl_surface_commit(osd.surface);
	b->busy = true;
	osd.dirty = false;
}

/* Switched keyboard layout: its name, briefly; the bar shows no layout */
void osd_show_layout(const char *name) {
	snprintf(osd_text, sizeof(osd_text), "%s", name);
	osd_show(OSD_LAYOUT, 0, false);
}

void osd_show(enum osd_kind kind, int value, bool muted) {
	if (!bar.layer_shell)
		return;
	uint64_t now = now_ms();
	bool fresh = !osd.surface || osd.hiding || osd.kind != kind;
	osd.from_value = fresh ? value : osd.shown_value;
	osd.kind = kind;
	osd.value = value;
	osd.muted = muted;
	osd.changed = now;
	if (!osd.surface) {
		osd.appeared = now;
		create();
	} else if (osd.hiding) {
		osd.appeared = now; /* coming back mid-fade: fade in again */
	}
	osd.hiding = 0;
	osd.hide_at = now + SHOW_MS;
	arm(osd.hide_at);
	render();
}

void osd_timer(void) {
	uint64_t expirations;
	if (read(osd.timer_fd, &expirations, sizeof(expirations)) < 0)
		return;
	if (osd.surface && !osd.hiding && now_ms() >= osd.hide_at) {
		osd.hiding = now_ms();
		render();
	}
}

void osd_finish(void) {
	destroy();
}
