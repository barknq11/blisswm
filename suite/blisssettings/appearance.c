#define _POSIX_C_SOURCE 200809L
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../blisstheme/cursors.h"
#include "settings.h"

/* Appearance: the theme (each one a small desktop in its own colours), the
 * wallpaper, the mouse pointer, and whether apps follow the theme. */

#define TILE_COLS 4
#define TILE_H 92
#define TILE_LABEL 26
#define TILE_GAP 12
#define THUMB_W 160
#define THUMB_H 90

struct theme_item {
	char name[64], title[96];
	struct theme colors;
};

static struct theme_item *themes;
static int nthemes;

static struct {
	char path[1024], mode[16];
	cairo_surface_t *thumb;
	char thumb_path[1024];
	uint64_t read_at;
} wall;

static const char *const modes[] = {"fill", "fit", "center", "stretch", "tile"};
static const char *const mode_titles[] = {
	"Fill the screen", "Fit inside", "Centre", "Stretch", "Tile",
};
#define NMODES 5

static const char **cursor_titles;
static int ncursors;
static const char *const cursor_sizes[] = {"16", "20", "24", "28", "32", "40", "48", "64"};
#define NSIZES 8

static struct color hex(const char *s) {
	unsigned r = 0, g = 0, b = 0;
	if (s && *s == '#')
		sscanf(s + 1, "%2x%2x%2x", &r, &g, &b);
	return (struct color){r / 255.0, g / 255.0, b / 255.0};
}

static void load_themes(void) {
	free(themes);
	themes = NULL;
	nthemes = 0;
	struct json *list = bliss_get("themes");
	size_t n = json_len(list);
	themes = calloc(n ? n : 1, sizeof(*themes));
	for (size_t i = 0; themes && i < n; i++) {
		struct json *t = json_at(list, i);
		struct theme_item *it = &themes[nthemes++];
		snprintf(it->name, sizeof(it->name), "%s", json_str(json_get(t, "name"), ""));
		snprintf(it->title, sizeof(it->title), "%s", json_str(json_get(t, "title"), it->name));
		it->colors = (struct theme){
			.bg = hex(json_str(json_get(t, "bg"), "")),
			.surface = hex(json_str(json_get(t, "surface"), "")),
			.border = hex(json_str(json_get(t, "border"), "")),
			.accent = hex(json_str(json_get(t, "accent"), "")),
			.text = hex(json_str(json_get(t, "text"), "")),
			.muted = hex(json_str(json_get(t, "muted"), "")),
			.urgent = hex(json_str(json_get(t, "urgent"), "")),
		};
	}
	json_free(list);
}

/* "fill /path/to/it.jpg" from the wallpaper daemon */
static void read_wallpaper(void) {
	wall.read_at = now_ms();
	char *out = capture("blisswall get 2>/dev/null");
	wall.path[0] = '\0';
	snprintf(wall.mode, sizeof(wall.mode), "fill");
	if (out) {
		out[strcspn(out, "\n")] = '\0';
		char *space = strchr(out, ' ');
		if (space) {
			*space = '\0';
			snprintf(wall.mode, sizeof(wall.mode), "%s", out);
			snprintf(wall.path, sizeof(wall.path), "%s", space + 1);
		}
		free(out);
	}
	if (strcmp(wall.path, wall.thumb_path)) {
		if (wall.thumb)
			cairo_surface_destroy(wall.thumb);
		wall.thumb = NULL;
		snprintf(wall.thumb_path, sizeof(wall.thumb_path), "%s", wall.path);
		GdkPixbuf *pb = wall.path[0] ?
			gdk_pixbuf_new_from_file_at_scale(wall.path, THUMB_W * 2, THUMB_H * 2, TRUE, NULL) :
			NULL;
		if (pb) {
			int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
			wall.thumb = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
			unsigned char *dst = cairo_image_surface_get_data(wall.thumb);
			int ds = cairo_image_surface_get_stride(wall.thumb);
			int n = gdk_pixbuf_get_n_channels(pb), ss = gdk_pixbuf_get_rowstride(pb);
			const guchar *src = gdk_pixbuf_read_pixels(pb);
			for (int y = 0; y < h; y++)
				for (int x = 0; x < w; x++) {
					const guchar *p = src + (size_t)y * ss + x * n;
					((uint32_t *)(dst + y * ds))[x] =
						0xff000000u | p[0] << 16 | p[1] << 8 | p[2];
				}
			cairo_surface_mark_dirty(wall.thumb);
			g_object_unref(pb);
		}
	}
}

static void appearance_open(void) {
	load_themes();
	read_wallpaper();
	if (!cursor_titles) {
		ncursors = cursors_load();
		cursor_titles = calloc(ncursors ? ncursors : 1, sizeof(*cursor_titles));
		for (int i = 0; i < ncursors; i++)
			cursor_titles[i] = cursors_get(i)->title;
	}
}

/* A small desktop in the theme's colours: a bar, two windows, some text */
static void draw_tile(struct theme_item *it, double x, double y, double w, bool current,
		bool hover) {
	struct theme *c = &it->colors;
	double h = TILE_H;
	ui_fill(x, y, w, h, c->bg);
	ui_fill(x, y, w, 9, c->surface);
	ui_fill(x + 5, y + 3, 10, 3, c->accent);
	ui_fill(x + w - 22, y + 3, 16, 3, c->muted);
	double wy = y + 16, wh = h - 23, ww = (w - 18) * 0.58;
	ui_fill(x + 6, wy, ww, wh, c->surface);
	ui_frame(x + 6, wy, ww, wh, c->accent);
	ui_fill(x + 14, wy + 9, ww * 0.6, 3, c->text);
	ui_fill(x + 14, wy + 17, ww * 0.4, 3, c->muted);
	ui_fill(x + 14, wy + 25, ww * 0.5, 3, c->muted);
	ui_fill(x + 14, wy + wh - 14, 18, 6, c->urgent);
	double x2 = x + 12 + ww, w2 = w - 18 - ww;
	ui_fill(x2, wy, w2, wh, c->surface);
	ui_frame(x2, wy, w2, wh, c->border);
	ui_fill(x2 + 6, wy + 9, w2 * 0.55, 3, c->muted);
	struct theme *th = &U.th;
	if (current) {
		ui_frame(x - 3, y - 3, w + 6, h + 6, th->accent);
		ui_frame(x - 2, y - 2, w + 4, h + 4, th->accent);
	} else if (hover) {
		ui_frame(x - 3, y - 3, w + 6, h + 6, th->muted);
	}
	ui_text(current ? F_BOLD : F_TEXT, it->title, x, y + h + 7, current ? th->accent : th->text,
		w);
}

static void set_general(const char *key, const char *value) {
	if (bliss("config set general %s %s", key, value))
		config_refresh();
}

static void appearance_draw(void) {
	struct theme *th = &U.th;
	ui_title("Appearance", "Colours, wallpaper and pointer. Changes apply at once and are "
		"saved in your config.");

	ui_section("Theme");
	const char *current = cfg_str("theme", "");
	double tw = (U.w - (TILE_COLS - 1) * TILE_GAP) / TILE_COLS;
	int rows = (nthemes + TILE_COLS - 1) / TILE_COLS;
	double top = ui_take(rows * (TILE_H + TILE_LABEL + TILE_GAP) + 4);
	for (int i = 0; i < nthemes; i++) {
		double x = U.x + (i % TILE_COLS) * (tw + TILE_GAP);
		double y = top + 4 + (i / TILE_COLS) * (TILE_H + TILE_LABEL + TILE_GAP);
		unsigned id = ui_id(themes[i].name, 10);
		bool hover = ui_hover(x, y, tw, TILE_H + TILE_LABEL);
		if (ui_clicked(id, x, y, tw, TILE_H + TILE_LABEL) && strcmp(themes[i].name, current)) {
			if (bliss("theme save %s", themes[i].name))
				config_refresh();
			current = cfg_str("theme", "");
		}
		draw_tile(&themes[i], x, y, tw, !strcmp(themes[i].name, current), hover);
	}
	bool apps = cfg_bool("theme_apps", true);
	if (ui_toggle("Theme your apps too", "GTK, Qt and KDE apps, terminals, rofi and VS Code "
			"follow the theme", &apps))
		set_general("theme_apps", apps ? "on" : "off");

	/* The wallpaper: what's on now, and ways to change it */
	ui_section("Wallpaper");
	if (now_ms() - wall.read_at > 3000)
		read_wallpaper();
	double y = ui_take(THUMB_H + 16);
	if (wall.thumb) {
		cairo_save(U.cr);
		double sw = cairo_image_surface_get_width(wall.thumb);
		double sh = cairo_image_surface_get_height(wall.thumb);
		double s = THUMB_W / sw > THUMB_H / sh ? THUMB_W / sw : THUMB_H / sh;
		cairo_rectangle(U.cr, U.x, y, THUMB_W, THUMB_H);
		cairo_clip(U.cr);
		cairo_translate(U.cr, U.x + (THUMB_W - sw * s) / 2, y + (THUMB_H - sh * s) / 2);
		cairo_scale(U.cr, s, s);
		cairo_set_source_surface(U.cr, wall.thumb, 0, 0);
		cairo_paint(U.cr);
		cairo_restore(U.cr);
	} else {
		ui_fill(U.x, y, THUMB_W, THUMB_H, th->surface);
		ui_text_centred(F_ICON, "\xee\x8f\xb4", U.x, y, THUMB_W, THUMB_H, th->muted);
	}
	ui_frame(U.x, y, THUMB_W, THUMB_H, th->border);
	const char *name = strrchr(wall.path, '/');
	double tx = U.x + THUMB_W + 20;
	ui_text(F_TEXT, name ? name + 1 : wall.path[0] ? wall.path : "No wallpaper yet", tx, y + 6,
		th->text, U.w - THUMB_W - 20);
	ui_text(F_SMALL, "Pictures in ~/Pictures/wallpapers show in the picker", tx, y + 26,
		th->muted, U.w - THUMB_W - 20);
	if (ui_button(ui_id("wall-pick", 0), tx, y + THUMB_H - 34, 130, 32, "Choose…", true))
		run((const char *const[]){"blisswall", "pick", NULL});
	if (ui_button(ui_id("wall-random", 0), tx + 140, y + THUMB_H - 34, 110, 32, "Random",
			false)) {
		run((const char *const[]){"blisswall", "random", NULL});
		wall.read_at = 0;
	}
	int mode = 0;
	for (int i = 0; i < NMODES; i++)
		if (!strcmp(wall.mode, modes[i]))
			mode = i;
	if (ui_combo("How it fits", "When the picture and the screen differ in shape",
			mode_titles, NMODES, &mode) == UI_SET) {
		run((const char *const[]){"blisswall", "mode", modes[mode], NULL});
		snprintf(wall.mode, sizeof(wall.mode), "%s", modes[mode]);
		wall.read_at = now_ms() - 2500; /* look again shortly */
	}

	/* The pointer */
	ui_section("Mouse pointer");
	const char *cur = cfg_str("cursor", "");
	int ci = -1;
	for (int i = 0; i < ncursors; i++)
		if (!strcmp(cursors_get(i)->name, cur))
			ci = i;
	int size = (int)cfg_num("cursor_size", 24), si = 2;
	for (int i = 0; i < NSIZES; i++)
		if (atoi(cursor_sizes[i]) == size)
			si = i;
	bool changed = false;
	if (ui_combo("Pointer theme", ncursors ? NULL : "No cursor themes found in ~/.icons or "
			"/usr/share/icons", cursor_titles, ncursors, &ci) == UI_SET)
		changed = true;
	if (ui_combo("Size", NULL, cursor_sizes, NSIZES, &si) == UI_SET)
		changed = true;
	if (changed && ci >= 0) {
		struct cursor_theme *t = cursors_get(ci);
		int sz = atoi(cursor_sizes[si]);
		if (bliss("cursor save %s %d", t->name, sz)) {
			cursors_apply_apps(t->name, sz);
			config_refresh();
		}
	}
	/* What it looks like */
	if (ci >= 0) {
		struct cursor_theme *t = cursors_get(ci);
		cursors_preview(t, 32);
		double py = ui_take(56);
		double px = U.x + U.w - CTRL_W;
		for (int s = 0; s < CURSOR_SHAPES; s++, px += 56) {
			ui_fill(px, py + 8, 44, 44, th->surface);
			if (t->shapes[s]) {
				double iw = cairo_image_surface_get_width(t->shapes[s]);
				double ih = cairo_image_surface_get_height(t->shapes[s]);
				double sc = iw > 32 ? 32 / iw : 1;
				cairo_save(U.cr);
				cairo_translate(U.cr, px + (44 - iw * sc) / 2, py + 8 + (44 - ih * sc) / 2);
				cairo_scale(U.cr, sc, sc);
				cairo_set_source_surface(U.cr, t->shapes[s], 0, 0);
				cairo_paint(U.cr);
				cairo_restore(U.cr);
			}
		}
	}
	ui_space(16);
}

static void appearance_close(void) {
	if (wall.thumb)
		cairo_surface_destroy(wall.thumb);
	wall.thumb = NULL;
	wall.thumb_path[0] = '\0';
}

const struct page appearance_page = {
	.name = "Appearance",
	.icon = "\xee\x90\x8a", /* palette */
	.open = appearance_open,
	.draw = appearance_draw,
	.close = appearance_close,
};
