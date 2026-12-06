#define _POSIX_C_SOURCE 200809L
#include <pango/pangocairo.h>
#include <string.h>

#include "../common/power.h"
#include "launch.h"

/* A square box a little above the middle of the screen: the query on top,
 * the results below, the selected one filled with the accent colour. */

#define PAD 14
#define FADE_MS 110

#define FONT "JetBrainsMono Nerd Font 11"
#define SMALL_FONT "JetBrainsMono Nerd Font 9"
#define ICON_FONT "Material Symbols Outlined 18"

#define GLYPH_SEARCH "\xee\xa2\xb6"
#define GLYPH_TERMINAL "\xee\x97\x8c" /* chevron_right, like the > */
#define GLYPH_CALCULATE "\xee\xa9\x9f"
#define GLYPH_CLIPBOARD "\xee\x85\x8f" /* content_paste */
#define GLYPH_IMAGE "\xee\x8f\xb4"     /* image */
#define GLYPH_KEYBOARD "\xee\x8c\x92"  /* keyboard */
#define GLYPH_LOCK "\xee\xa2\x97"      /* lock */

static PangoFontDescription *font, *small_font, *icon_font;

static int shown_rows(void) {
	return L.nresults < VISIBLE_ROWS ? L.nresults : VISIBLE_ROWS;
}

struct box launcher_box(void) {
	int rows = shown_rows();
	int h = INPUT_HEIGHT + (rows ? 1 + rows * ROW_HEIGHT + 6 : 0);
	return (struct box){
		(L.width - BOX_WIDTH) / 2, L.height * 22 / 100, BOX_WIDTH, h,
	};
}

int row_at(double x, double y) {
	struct box b = launcher_box();
	int top = b.y + INPUT_HEIGHT + 1 + 3;
	if (x < b.x || x >= b.x + b.width || y < top)
		return -1;
	int row = (int)(y - top) / ROW_HEIGHT;
	if (row >= shown_rows())
		return -1;
	return L.scroll + row;
}

/* Text at (x, centred in a line of height h at y), at most `width` wide */
static int text(cairo_t *cr, PangoFontDescription *f, const char *s, double x, double y,
		double h, int width, struct color c, bool ink_center) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, f);
	pango_layout_set_text(l, s, -1);
	if (width > 0) {
		pango_layout_set_width(l, width * PANGO_SCALE);
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	}
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	double ty = ink_center ? y + (h - ink.height) / 2.0 - ink.y : y + (h - logical.height) / 2.0;
	theme_set_color(cr, c);
	cairo_move_to(cr, x, ty);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return logical.width;
}

static void draw_row(cairo_t *cr, struct result *r, int x, int y, bool selected) {
	struct theme *th = &L.theme;
	struct color fg = selected ? th->bg : th->text;
	struct color dim = selected ? th->bg : th->muted;
	if (selected) {
		theme_set_color(cr, th->accent);
		cairo_rectangle(cr, x + 1, y, BOX_WIDTH - 2, ROW_HEIGHT);
		cairo_fill(cr);
	}
	int tx = x + PAD + ICON_SIZE + 12;
	int room = BOX_WIDTH - (tx - x) - PAD;
	if (r->kind == RESULT_APP) {
		cairo_surface_t *icon = app_icon(r->app);
		if (icon) {
			cairo_save(cr);
			cairo_translate(cr, x + PAD, y + (ROW_HEIGHT - ICON_SIZE) / 2.0);
			double s = (double)ICON_SIZE / cairo_image_surface_get_width(icon);
			cairo_scale(cr, s, s);
			cairo_set_source_surface(cr, icon, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
		}
		int w = text(cr, font, r->app->name, tx, y, ROW_HEIGHT, room, fg, false);
		if (r->app->generic && w + 12 < room)
			text(cr, small_font, r->app->generic, tx + w + 12, y, ROW_HEIGHT,
				room - w - 12, dim, false);
	} else if (r->kind == RESULT_RUN) {
		text(cr, icon_font, GLYPH_TERMINAL, x + PAD + 4, y, ROW_HEIGHT, 0, fg, true);
		const char *cmd = L.query;
		while (*cmd == ' ' || *cmd == '>')
			cmd++;
		int w = text(cr, small_font, "run", tx, y, ROW_HEIGHT, 0, dim, false);
		text(cr, font, *cmd ? cmd : "type a command", tx + w + 10, y, ROW_HEIGHT,
			room - w - 10, *cmd ? fg : dim, false);
	} else if (r->kind == RESULT_POWER) {
		const struct power_action *a = &power_actions[r->index];
		bool armed = L.armed == r->index;
		if (armed) {
			theme_set_color(cr, th->urgent);
			cairo_rectangle(cr, x + 1, y, BOX_WIDTH - 2, ROW_HEIGHT);
			cairo_fill(cr);
			fg = dim = th->bg;
		}
		text(cr, icon_font, a->icon, x + PAD + 4, y, ROW_HEIGHT, 0,
			selected || armed ? fg : th->accent, true);
		int w = text(cr, font, a->label, tx, y, ROW_HEIGHT, room, fg, false);
		if (armed && w + 12 < room)
			text(cr, small_font, "Enter again to confirm", tx + w + 12, y, ROW_HEIGHT, 0,
				dim, false);
	} else if (r->kind == RESULT_KEY) {
		/* The keys in a column, what they do after it */
		const char *keys, *command;
		bool runnable;
		key_text(r->index, &keys, &command, &runnable);
		int col = 210;
		text(cr, font, keys, x + PAD, y, ROW_HEIGHT, col - 12, selected ? fg : th->accent, false);
		text(cr, small_font, command, x + PAD + col, y, ROW_HEIGHT,
			BOX_WIDTH - PAD - col - PAD, runnable ? fg : dim, false);
	} else if (r->kind == RESULT_CLIP) {
		bool image = clip_is_image(r->index);
		text(cr, icon_font, image ? GLYPH_IMAGE : GLYPH_CLIPBOARD, x + PAD + 4, y, ROW_HEIGHT,
			0, dim, true);
		char line[512];
		text(cr, font, clip_text(r->index, line, sizeof(line)), tx, y, ROW_HEIGHT, room,
			image ? dim : fg, false);
	} else {
		text(cr, icon_font, GLYPH_CALCULATE, x + PAD + 4, y, ROW_HEIGHT, 0, fg, true);
		char line[96];
		snprintf(line, sizeof(line), "= %s", L.math);
		int w = text(cr, font, line, tx, y, ROW_HEIGHT, room, fg, false);
		if (w + 12 < room)
			text(cr, small_font, "Enter copies", tx + w + 12, y, ROW_HEIGHT, 0, dim, false);
	}
}

void launcher_draw(cairo_t *cr) {
	if (!font) {
		font = pango_font_description_from_string(FONT);
		small_font = pango_font_description_from_string(SMALL_FONT);
		icon_font = pango_font_description_from_string(ICON_FONT);
	}
	struct theme *th = &L.theme;
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	struct box b = launcher_box();
	cairo_push_group(cr);
	theme_set_color(cr, th->bg);
	cairo_rectangle(cr, b.x, b.y, b.width, b.height);
	cairo_fill(cr);

	/* The query, with a square caret after it */
	const char *glyph = L.mode == MODE_POWER ? POWER_ICON :
		L.mode == MODE_CLIPBOARD ? GLYPH_CLIPBOARD :
		L.mode == MODE_KEYS ? GLYPH_KEYBOARD :
		L.mode == MODE_SECRET ? GLYPH_LOCK : GLYPH_SEARCH;
	const char *hint = L.mode == MODE_SECRET ? L.prompt :
		L.mode == MODE_POWER ? "lock, suspend, log out, reboot, shut down" :
		L.mode == MODE_KEYS ? "every keybind; type to find one, Enter runs it" :
		L.mode == MODE_CLIPBOARD ? (L.nresults ? "clipboard history; Shift+Del forgets" :
			"the clipboard history is empty") :
		"apps, > command, or 2+2";
	text(cr, icon_font, glyph, b.x + PAD, b.y, INPUT_HEIGHT, 0, th->muted, true);
	int qx = b.x + PAD + ICON_SIZE + 12;
	int room = b.width - (qx - b.x) - PAD - 10;
	int w = 0;
	if (L.query[0] && L.mode == MODE_SECRET) {
		/* A square per character, like the lock screen */
		int chars = 0;
		for (const char *c = L.query; *c; c++)
			chars += (*c & 0xc0) != 0x80;
		theme_set_color(cr, th->text);
		for (int i = 0; i < chars && 4 + i * 12 + 8 < room; i++) {
			cairo_rectangle(cr, qx + 4 + i * 12, b.y + (INPUT_HEIGHT - 8) / 2.0, 8, 8);
			w = 4 + i * 12 + 8;
		}
		cairo_fill(cr);
	} else if (L.query[0])
		w = text(cr, font, L.query, qx, b.y, INPUT_HEIGHT, room, th->text, false);
	else
		/* After the caret, so it doesn't sit on the first letter */
		text(cr, font, hint, qx + 8, b.y, INPUT_HEIGHT, room - 8,
			th->muted, false);
	theme_set_color(cr, th->accent);
	cairo_rectangle(cr, qx + (w < room ? w : room) + 2, b.y + (INPUT_HEIGHT - 20) / 2.0, 2, 20);
	cairo_fill(cr);

	if (L.nresults) {
		theme_set_color(cr, th->border);
		cairo_rectangle(cr, b.x, b.y + INPUT_HEIGHT, b.width, 1);
		cairo_fill(cr);
		int y = b.y + INPUT_HEIGHT + 1 + 3;
		for (int i = 0; i < shown_rows(); i++) {
			int idx = L.scroll + i;
			draw_row(cr, &L.results[idx], b.x, y, idx == L.selected);
			y += ROW_HEIGHT;
		}
	}

	/* The frame last, over the selected row's edges */
	theme_set_color(cr, th->accent);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, b.x + 0.5, b.y + 0.5, b.width - 1, b.height - 1);
	cairo_stroke(cr);

	cairo_pop_group_to_source(cr);
	float p = (now_ms() - L.opened) / (float)FADE_MS;
	cairo_paint_with_alpha(cr, p >= 1 ? 1 : p);
}

bool launcher_fading(void) {
	return now_ms() - L.opened < FADE_MS;
}
