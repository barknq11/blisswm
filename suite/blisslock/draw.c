#define _GNU_SOURCE
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lock.h"

/* The lock screen: the wallpaper, blurred and darkened; a big clock and the
 * date; a square password field that shows a square per character; a line
 * under it for "wrong password", "checking" and caps lock. All in the
 * theme's colours. */

#define FIELD_W 320
#define FIELD_H 44
#define DOT 8
#define DOT_GAP 6
#define WRONG_MS 1600
#define SHAKE_MS 360
#define DOWNSCALE 4 /* blur a quarter-size copy: as smooth, far cheaper */

/* ---- background ---- */

/* blisswall's "mode path" line */
static char *wallpaper_path(void) {
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	char file[1024], line[4200];
	if (state && *state)
		snprintf(file, sizeof(file), "%s/blisswm/wallpaper", state);
	else
		snprintf(file, sizeof(file), "%s/.local/state/blisswm/wallpaper", home ? home : "");
	FILE *f = fopen(file, "r");
	if (!f)
		return NULL;
	char *path = NULL;
	if (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = '\0';
		char *space = strchr(line, ' ');
		if (space && space[1])
			path = strdup(space + 1);
	}
	fclose(f);
	return path;
}

/* One horizontal and one vertical box pass over 0xffRRGGBB pixels */
static void box_blur(uint32_t *px, int w, int h, int stride, int r) {
	uint32_t *tmp = malloc((size_t)(w > h ? w : h) * sizeof(*tmp));
	if (!tmp)
		return;
	for (int pass = 0; pass < 2; pass++) {
		int lines = pass ? w : h, len = pass ? h : w;
		for (int l = 0; l < lines; l++) {
			uint32_t sum[3] = {0};
			#define AT(i) (*(pass ? &px[(size_t)(i) * stride + l] : &px[(size_t)l * stride + (i)]))
			for (int i = -r; i <= r; i++) {
				uint32_t p = AT(i < 0 ? 0 : i >= len ? len - 1 : i);
				sum[0] += p >> 16 & 0xff;
				sum[1] += p >> 8 & 0xff;
				sum[2] += p & 0xff;
			}
			int n = 2 * r + 1;
			for (int i = 0; i < len; i++) {
				tmp[i] = 0xff000000u | (sum[0] / n) << 16 | (sum[1] / n) << 8 | sum[2] / n;
				uint32_t out = AT(i - r < 0 ? 0 : i - r);
				uint32_t in = AT(i + r + 1 >= len ? len - 1 : i + r + 1);
				sum[0] += (in >> 16 & 0xff) - (out >> 16 & 0xff);
				sum[1] += (in >> 8 & 0xff) - (out >> 8 & 0xff);
				sum[2] += (in & 0xff) - (out & 0xff);
			}
			for (int i = 0; i < len; i++)
				AT(i) = tmp[i];
			#undef AT
		}
	}
	free(tmp);
}

/* The wallpaper cropped to fill w x h, at a quarter size, blurred and
 * darkened; NULL if there's none (then the theme's colour is used) */
cairo_surface_t *background_load(int w, int h) {
	char *path = wallpaper_path();
	if (!path)
		return NULL;
	int sw = w / DOWNSCALE > 1 ? w / DOWNSCALE : 1, sh = h / DOWNSCALE > 1 ? h / DOWNSCALE : 1;
	GError *err = NULL;
	/* Big enough to cover the small size either way, then cropped */
	int iw, ih;
	if (!gdk_pixbuf_get_file_info(path, &iw, &ih)) {
		free(path);
		return NULL;
	}
	double s = (double)sw / iw > (double)sh / ih ? (double)sw / iw : (double)sh / ih;
	GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, (int)ceil(iw * s) + 1,
		(int)ceil(ih * s) + 1, TRUE, &err);
	free(path);
	if (!pb) {
		g_clear_error(&err);
		return NULL;
	}
	int pw = gdk_pixbuf_get_width(pb), ph = gdk_pixbuf_get_height(pb);
	int channels = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
	const guchar *src = gdk_pixbuf_read_pixels(pb);
	cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
	uint32_t *dst = (uint32_t *)cairo_image_surface_get_data(out);
	int dstride = cairo_image_surface_get_stride(out) / 4;
	int ox = (pw - sw) / 2, oy = (ph - sh) / 2;
	for (int y = 0; y < sh; y++) {
		for (int x = 0; x < sw; x++) {
			int sx = x + ox < pw ? x + ox : pw - 1, sy = y + oy < ph ? y + oy : ph - 1;
			const guchar *p = src + (size_t)sy * stride + sx * channels;
			/* Darkened to 60%, so the clock reads on any picture */
			dst[(size_t)y * dstride + x] = 0xff000000u | (p[0] * 6 / 10) << 16 |
				(p[1] * 6 / 10) << 8 | p[2] * 6 / 10;
		}
	}
	g_object_unref(pb);
	/* Three box passes come out close to a gaussian */
	for (int i = 0; i < 3; i++)
		box_blur(dst, sw, sh, dstride, 4);
	cairo_surface_mark_dirty(out);
	return out;
}

/* ---- the lock screen ---- */

static void centred_text(cairo_t *cr, const char *font, const char *s, double cx, double cy,
		struct color c) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *f = pango_font_description_from_string(font);
	pango_layout_set_font_description(l, f);
	pango_font_description_free(f);
	pango_layout_set_text(l, s, -1);
	int w, h;
	pango_layout_get_pixel_size(l, &w, &h);
	theme_set_color(cr, c);
	cairo_move_to(cr, cx - w / 2.0, cy - h / 2.0);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

static void draw_media(struct lock_output *o, cairo_t *cr);

bool lock_animating(void) {
	return K.state == STATE_WRONG && now_ms() - K.wrong_at < SHAKE_MS;
}

void lock_draw(struct lock_output *o, cairo_t *cr) {
	struct theme *th = &K.theme;
	int w = o->width, h = o->height;
	if (o->background) {
		cairo_save(cr);
		cairo_scale(cr, (double)w / cairo_image_surface_get_width(o->background),
			(double)h / cairo_image_surface_get_height(o->background));
		cairo_set_source_surface(cr, o->background, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
		cairo_restore(cr);
	} else {
		theme_set_color(cr, th->bg);
		cairo_paint(cr);
	}

	double cx = w / 2.0, cy = h / 2.0;
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char clock[16], date[64];
	strftime(clock, sizeof(clock), "%H:%M", &tm);
	strftime(date, sizeof(date), "%A %d %B", &tm);
	centred_text(cr, "JetBrainsMono Nerd Font 54", clock, cx, cy - 90, th->text);
	centred_text(cr, "JetBrainsMono Nerd Font 11", date, cx, cy - 34, th->muted);

	/* The field, shaking briefly after a wrong password */
	double fx = cx - FIELD_W / 2.0, fy = cy + 10;
	if (K.state == STATE_WRONG) {
		uint64_t t = now_ms() - K.wrong_at;
		if (t < SHAKE_MS)
			fx += sin(t / 22.0) * 8 * (1 - (double)t / SHAKE_MS);
	}
	theme_set_color(cr, th->bg);
	cairo_rectangle(cr, fx, fy, FIELD_W, FIELD_H);
	cairo_fill(cr);
	struct color edge = K.state == STATE_WRONG ? th->urgent :
		K.state == STATE_CHECKING ? th->muted :
		K.state == STATE_TYPING ? th->accent : th->border;
	theme_set_color(cr, edge);
	cairo_set_line_width(cr, K.state == STATE_IDLE ? 1 : 2);
	double inset = K.state == STATE_IDLE ? 0.5 : 1;
	cairo_rectangle(cr, fx + inset, fy + inset, FIELD_W - 2 * inset, FIELD_H - 2 * inset);
	cairo_stroke(cr);

	/* A square per character typed (UTF-8 continuation bytes don't count),
	 * as many as fit */
	int chars = 0;
	for (size_t i = 0; i < K.password_len; i++)
		if ((K.password[i] & 0xc0) != 0x80)
			chars++;
	int fit = (FIELD_W - 24) / (DOT + DOT_GAP);
	int shown = chars < fit ? chars : fit;
	if (shown) {
		double total = shown * DOT + (shown - 1) * DOT_GAP;
		double x = fx + (FIELD_W - total) / 2, y = fy + (FIELD_H - DOT) / 2.0;
		theme_set_color(cr, K.state == STATE_CHECKING ? th->muted : th->text);
		for (int i = 0; i < shown; i++) {
			cairo_rectangle(cr, x + i * (DOT + DOT_GAP), y, DOT, DOT);
			cairo_fill(cr);
		}
	} else if (K.state != STATE_CHECKING) {
		centred_text(cr, "JetBrainsMono Nerd Font 10", "type your password", fx + FIELD_W / 2.0,
			fy + FIELD_H / 2.0, th->muted);
	}

	/* What's going on, under the field */
	const char *status = NULL;
	struct color sc = th->muted;
	if (K.state == STATE_CHECKING) {
		status = "checking";
	} else if (K.state == STATE_WRONG) {
		status = "wrong password";
		sc = th->urgent;
	} else if (K.caps) {
		status = "caps lock is on";
		sc = th->accent;
	}
	if (status)
		centred_text(cr, "JetBrainsMono Nerd Font 10", status, cx, fy + FIELD_H + 22, sc);

	draw_media(o, cr);
}



/* ---- what's playing: a card under the field ---- */

#define CARD_W 360
#define CARD_PAD 8
#define CARD_H (MEDIA_ART + 2 * CARD_PAD)
#define CARD_GAP 56 /* from the field's bottom edge */
#define MEDIA_BUTTON 36
#define ICON_FONT "Material Symbols Outlined 22"
#define ICON_PREV "\xee\x81\x85"
#define ICON_PLAY "\xee\x80\xb7"
#define ICON_PAUSE "\xee\x80\xb4"
#define ICON_NEXT "\xee\x81\x84"
#define ICON_MUSIC "\xee\x90\x85"

static void card_origin(struct lock_output *o, double *x, double *y) {
	*x = o->width / 2.0 - CARD_W / 2.0;
	*y = o->height / 2.0 + 10 + FIELD_H + CARD_GAP;
}

static double button_x(double card_x, int i) {
	return card_x + CARD_W - CARD_PAD - (3 - i) * MEDIA_BUTTON;
}

int lock_media_target(struct lock_output *o, double x, double y) {
	struct media_info m;
	if (!media_now(&m))
		return -1;
	double cx, cy;
	card_origin(o, &cx, &cy);
	if (y < cy + CARD_PAD || y >= cy + CARD_H - CARD_PAD)
		return -1;
	for (int i = 0; i < 3; i++) {
		double bx = button_x(cx, i);
		if (x >= bx && x < bx + MEDIA_BUTTON)
			return i;
	}
	return -1;
}

static void text_line(cairo_t *cr, const char *font, const char *s, double x, double y,
		int width, struct color c) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *f = pango_font_description_from_string(font);
	pango_layout_set_font_description(l, f);
	pango_font_description_free(f);
	pango_layout_set_text(l, s, -1);
	pango_layout_set_width(l, width * PANGO_SCALE);
	pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	pango_layout_set_single_paragraph_mode(l, TRUE);
	theme_set_color(cr, c);
	cairo_move_to(cr, x, y);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
}

static void draw_media(struct lock_output *o, cairo_t *cr) {
	struct media_info m;
	if (!media_now(&m))
		return;
	struct theme *th = &K.theme;
	double x, y;
	card_origin(o, &x, &y);
	cairo_set_source_rgba(cr, th->bg.r, th->bg.g, th->bg.b, 0.82);
	cairo_rectangle(cr, x, y, CARD_W, CARD_H);
	cairo_fill(cr);
	theme_set_color(cr, th->border);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, x + 0.5, y + 0.5, CARD_W - 1, CARD_H - 1);
	cairo_stroke(cr);

	/* The cover, or a note */
	double ax = x + CARD_PAD, ay = y + CARD_PAD;
	if (m.cover) {
		cairo_save(cr);
		cairo_translate(cr, ax, ay);
		cairo_scale(cr, 0.5, 0.5);
		cairo_set_source_surface(cr, m.cover, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
		cairo_restore(cr);
	} else {
		theme_set_color(cr, th->surface);
		cairo_rectangle(cr, ax, ay, MEDIA_ART, MEDIA_ART);
		cairo_fill(cr);
		centred_text(cr, ICON_FONT, ICON_MUSIC, ax + MEDIA_ART / 2.0, ay + MEDIA_ART / 2.0,
			th->muted);
	}

	/* Title and artist */
	double tx = ax + MEDIA_ART + 12;
	int tw = (int)(button_x(x, 0) - 8 - tx);
	if (m.artist[0]) {
		text_line(cr, "JetBrainsMono Nerd Font Bold 11", m.title, tx, y + CARD_H / 2.0 - 20,
			tw, th->text);
		text_line(cr, "JetBrainsMono Nerd Font 10", m.artist, tx, y + CARD_H / 2.0 + 2, tw,
			th->muted);
	} else {
		text_line(cr, "JetBrainsMono Nerd Font Bold 11", m.title, tx, y + CARD_H / 2.0 - 9,
			tw, th->text);
	}

	/* Previous, play/pause, next */
	const char *icons[3] = {ICON_PREV, m.playing ? ICON_PAUSE : ICON_PLAY, ICON_NEXT};
	for (int i = 0; i < 3; i++) {
		double bx = button_x(x, i);
		if (K.media_hover == i && K.pointer_output == o) {
			theme_set_color(cr, th->surface);
			cairo_rectangle(cr, bx, y + CARD_PAD, MEDIA_BUTTON, MEDIA_ART);
			cairo_fill(cr);
		}
		centred_text(cr, ICON_FONT, icons[i], bx + MEDIA_BUTTON / 2.0, y + CARD_H / 2.0,
			K.media_hover == i && K.pointer_output == o ? th->accent : th->text);
	}

	/* How far in, along the bottom edge */
	if (m.progress >= 0) {
		theme_set_color(cr, th->accent);
		cairo_rectangle(cr, x, y + CARD_H - 2, CARD_W * (m.progress > 1 ? 1 : m.progress), 2);
		cairo_fill(cr);
	}
}

bool lock_wrong_expired(void) {
	return K.state == STATE_WRONG && now_ms() - K.wrong_at >= WRONG_MS;
}
