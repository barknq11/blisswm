#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <string.h>

#include "settings.h"

/* The widgets: square like the rest of blisswm, in the theme's colours.
 * Rows sit on hairlines; switches, sliders and drop-downs are the
 * bar's panels' shapes, a little bigger. */

struct ui U;

#define COMBO_ROWS 10
#define COMBO_ROW_H 30
#define SWITCH_W 40
#define SWITCH_H 22

unsigned ui_id(const char *label, int n) {
	unsigned h = 2166136261u;
	for (const char *c = label; *c; c++)
		h = (h ^ (unsigned char)*c) * 16777619u;
	return (h ^ (unsigned)n) * 16777619u | 1;
}

/* ---- text ---- */

static PangoFontDescription *fonts[F_COUNT];

static PangoFontDescription *font(enum font f) {
	static const char *const names[F_COUNT] = {
		[F_TEXT] = "JetBrainsMono Nerd Font 10",
		[F_BOLD] = "JetBrainsMono Nerd Font Bold 10",
		[F_SMALL] = "JetBrainsMono Nerd Font 9",
		[F_TITLE] = "JetBrainsMono Nerd Font Bold 16",
		[F_HEAD] = "JetBrainsMono Nerd Font Bold 11",
		[F_ICON] = "Material Symbols Outlined 18",
		[F_ICON_SMALL] = "Material Symbols Outlined 15",
	};
	if (!fonts[f])
		fonts[f] = pango_font_description_from_string(names[f]);
	return fonts[f];
}

static PangoLayout *layout(enum font f, const char *s, double max_w) {
	PangoLayout *l = pango_cairo_create_layout(U.cr);
	pango_layout_set_font_description(l, font(f));
	pango_layout_set_text(l, s, -1);
	if (max_w > 0) {
		pango_layout_set_width(l, (int)(max_w * PANGO_SCALE));
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
		pango_layout_set_single_paragraph_mode(l, TRUE);
	}
	return l;
}

static bool is_icon(enum font f) {
	return f == F_ICON || f == F_ICON_SMALL;
}

/* Top-left at x, y (icons by their ink); returns the width */
int ui_text(enum font f, const char *s, double x, double y, struct color c, double max_w) {
	PangoLayout *l = layout(f, s, max_w);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	theme_set_color(U.cr, c);
	cairo_move_to(U.cr, is_icon(f) ? x - ink.x : x, is_icon(f) ? y - ink.y : y);
	pango_cairo_show_layout(U.cr, l);
	g_object_unref(l);
	return is_icon(f) ? ink.width : logical.width;
}

int ui_text_width(enum font f, const char *s) {
	PangoLayout *l = layout(f, s, 0);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	g_object_unref(l);
	return is_icon(f) ? ink.width : logical.width;
}

static int text_size(enum font f, const char *s, int *h) {
	PangoLayout *l = layout(f, s, 0);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	g_object_unref(l);
	*h = is_icon(f) ? ink.height : logical.height;
	return is_icon(f) ? ink.width : logical.width;
}

int ui_text_height(enum font f) {
	int h;
	text_size(f, "Ag", &h);
	return h;
}

void ui_text_centred(enum font f, const char *s, double x, double y, double w, double h,
		struct color c) {
	int th, tw = text_size(f, s, &th);
	if (tw > w)
		tw = (int)w;
	ui_text(f, s, x + (w - tw) / 2.0, y + (h - th) / 2.0, c, w);
}

/* ---- shapes ---- */

void ui_fill(double x, double y, double w, double h, struct color c) {
	theme_set_color(U.cr, c);
	cairo_rectangle(U.cr, x, y, w, h);
	cairo_fill(U.cr);
}

void ui_frame(double x, double y, double w, double h, struct color c) {
	theme_set_color(U.cr, c);
	cairo_set_line_width(U.cr, 1);
	cairo_rectangle(U.cr, x + 0.5, y + 0.5, w - 1, h - 1);
	cairo_stroke(U.cr);
}

/* ---- the pointer ---- */

static bool in_overlay; /* the open list is handling the pointer */

bool ui_hover(double x, double y, double w, double h) {
	if (!U.inside || (U.combo.id && !in_overlay))
		return false;
	if (!in_overlay && (U.my < U.clip_top || U.my >= U.clip_bottom))
		return false;
	return U.mx >= x && U.mx < x + w && U.my >= y && U.my < y + h;
}

bool ui_clicked(unsigned id, double x, double y, double w, double h) {
	bool over = ui_hover(x, y, w, h);
	if (over)
		U.hot = id;
	if (over && U.pressed)
		U.active = id;
	return U.released && U.active == id && over;
}

bool ui_dragging(unsigned id, double x, double y, double w, double h) {
	bool over = ui_hover(x, y, w, h);
	if (over)
		U.hot = id;
	if (over && U.pressed)
		U.active = id;
	return U.active == id && (U.down || U.released);
}

/* ---- frames ---- */

void ui_begin(cairo_t *cr, int width, int height) {
	U.cr = cr;
	U.width = width;
	U.height = height;
	U.hot = 0;
	U.clip_top = 0;
	U.clip_bottom = height;
	U.again = false;
}

/* The open list, over everything; then this frame's input is spent */
void ui_end(void) {
	if (U.combo.id) {
		struct theme *th = &U.th;
		int rows = U.combo.n < COMBO_ROWS ? U.combo.n : COMBO_ROWS;
		double h = rows * COMBO_ROW_H + 2, x = U.combo.x, w = U.combo.w;
		double y = U.combo.y;
		if (y + h > U.height - 8)
			y = U.height - 8 - h; /* no room below: as far down as it fits */
		if (y < 8)
			y = 8;
		int max_top = U.combo.n - rows;
		in_overlay = true;
		bool over = ui_hover(x, y, w, h);
		if (over && U.wheel) {
			U.combo.top += (int)U.wheel;
			U.wheel = 0;
		}
		if (U.combo.top > max_top)
			U.combo.top = max_top;
		if (U.combo.top < 0)
			U.combo.top = 0;
		/* A shadow, so it reads as on top */
		cairo_set_source_rgba(U.cr, 0, 0, 0, 0.25);
		cairo_rectangle(U.cr, x + 4, y + 6, w, h);
		cairo_fill(U.cr);
		ui_fill(x, y, w, h, th->bg);
		for (int r = 0; r < rows; r++) {
			int i = U.combo.top + r;
			double ry = y + 1 + r * COMBO_ROW_H;
			unsigned rid = ui_id("combo-row", i);
			bool hover = ui_hover(x, ry, w, COMBO_ROW_H);
			if (ui_clicked(rid, x, ry, w, COMBO_ROW_H)) {
				U.combo.done_id = U.combo.id;
				U.combo.done_index = i;
				U.combo.id = 0;
				U.again = true;
			}
			if (hover)
				ui_fill(x + 1, ry, w - 2, COMBO_ROW_H, th->surface);
			struct color c = i == U.combo.sel ? th->accent : th->text;
			ui_text(F_TEXT, U.combo.items[i], x + 12,
				ry + (COMBO_ROW_H - ui_text_height(F_TEXT)) / 2.0, c, w - 24);
		}
		/* Where it is in a long list */
		if (U.combo.n > rows) {
			double bar_h = h * rows / U.combo.n;
			double bar_y = y + (h - bar_h) * U.combo.top / (double)(max_top ? max_top : 1);
			ui_fill(x + w - 4, bar_y, 3, bar_h, th->border);
		}
		ui_frame(x, y, w, h, th->accent);
		/* A press anywhere else closes it, and does nothing else */
		if ((U.pressed && !over) || U.key_escape) {
			U.combo.id = 0;
			U.again = true;
		}
		in_overlay = false;
	}
	if (U.released)
		U.active = 0;
	U.pressed = U.released = false;
	U.wheel = 0;
	U.key_escape = false;
}

/* ---- the column ---- */

void ui_column(double x, double y, double w, double clip_top, double clip_bottom) {
	U.x = x;
	U.y = y;
	U.w = w;
	U.clip_top = clip_top;
	U.clip_bottom = clip_bottom;
}

double ui_take(double h) {
	double y = U.y;
	U.y += h;
	return y;
}

void ui_space(double h) {
	U.y += h;
}

void ui_title(const char *title, const char *subtitle) {
	double y = ui_take(subtitle ? 64 : 44);
	ui_text(F_TITLE, title, U.x, y, U.th.text, U.w);
	if (subtitle)
		ui_text(F_SMALL, subtitle, U.x, y + 30, U.th.muted, U.w);
}

void ui_section(const char *title) {
	double y = ui_take(40);
	ui_text(F_HEAD, title, U.x, y + 16, U.th.accent, U.w);
}

void ui_note(const char *s) {
	double y = ui_take(28);
	ui_text(F_SMALL, s, U.x, y + 6, U.th.muted, U.w);
}

/* A row's label and description, beside a control `ctrl_w` wide; returns
 * its top */
static double row_beside(const char *label, const char *desc, double ctrl_w) {
	double y = ui_take(ROW_H);
	double room = U.w - ctrl_w - 24;
	if (desc && *desc) {
		ui_text(F_TEXT, label, U.x, y + 8, U.th.text, room);
		ui_text(F_SMALL, desc, U.x, y + 27, U.th.muted, room);
	} else {
		ui_text(F_TEXT, label, U.x, y + (ROW_H - ui_text_height(F_TEXT)) / 2.0, U.th.text,
			room);
	}
	cairo_set_source_rgba(U.cr, U.th.border.r, U.th.border.g, U.th.border.b, 0.6);
	cairo_rectangle(U.cr, U.x, y + ROW_H - 1, U.w, 1);
	cairo_fill(U.cr);
	return y;
}

static double row(const char *label, const char *desc) {
	return row_beside(label, desc, CTRL_W);
}

static double control_x(void) {
	return U.x + U.w - CTRL_W;
}

/* ---- controls ---- */

bool ui_switch_at(unsigned id, double x, double y, bool *v) {
	struct theme *th = &U.th;
	bool hover = ui_hover(x - 4, y - 4, SWITCH_W + 8, SWITCH_H + 8);
	bool clicked = ui_clicked(id, x - 4, y - 4, SWITCH_W + 8, SWITCH_H + 8);
	if (clicked)
		*v = !*v;
	ui_fill(x, y, SWITCH_W, SWITCH_H, *v ? th->accent : th->surface);
	if (!*v)
		ui_frame(x, y, SWITCH_W, SWITCH_H, hover ? th->muted : th->border);
	double k = SWITCH_H - 8;
	ui_fill(*v ? x + SWITCH_W - 4 - k : x + 4, y + 4, k, k, *v ? th->bg : th->muted);
	return clicked;
}

enum change ui_toggle(const char *label, const char *desc, bool *v) {
	double y = row_beside(label, desc, SWITCH_W);
	return ui_switch_at(ui_id(label, 0), U.x + U.w - SWITCH_W, y + (ROW_H - SWITCH_H) / 2.0, v)
		? UI_SET : UI_SAME;
}

enum change ui_slider_at(unsigned id, double x, double y, double w, double *v, double min,
		double max, double step) {
	struct theme *th = &U.th;
	double knob = 14;
	bool drag = ui_dragging(id, x - knob / 2, y - 12, w + knob, 24);
	enum change ch = UI_SAME;
	if (drag) {
		double f = (U.mx - x) / w;
		f = f < 0 ? 0 : f > 1 ? 1 : f;
		double nv = min + f * (max - min);
		if (step > 0)
			nv = min + round((nv - min) / step) * step;
		if (nv > max)
			nv = max;
		if (fabs(nv - *v) > 1e-9)
			ch = UI_LIVE;
		*v = nv;
		if (U.released)
			ch = UI_SET;
	}
	double f = max > min ? (*v - min) / (max - min) : 0;
	f = f < 0 ? 0 : f > 1 ? 1 : f;
	ui_fill(x, y - 2, w, 4, th->surface);
	ui_fill(x, y - 2, w * f, 4, th->accent);
	double k = drag || U.hot == id ? knob + 2 : knob;
	ui_fill(x + w * f - k / 2, y - k / 2, k, k, th->accent);
	return ch;
}

enum change ui_slider(const char *label, const char *desc, double *v, double min, double max,
		double step, const char *fmt) {
	double y = row(label, desc);
	char value[32];
	snprintf(value, sizeof(value), fmt, *v);
	int vw = 56;
	enum change ch = ui_slider_at(ui_id(label, 1), control_x() + 8, y + ROW_H / 2.0,
		CTRL_W - vw - 20, v, min, max, step);
	snprintf(value, sizeof(value), fmt, *v);
	int tw = ui_text_width(F_SMALL, value);
	ui_text(F_SMALL, value, U.x + U.w - tw, y + (ROW_H - ui_text_height(F_SMALL)) / 2.0,
		U.th.muted, vw);
	return ch;
}

enum change ui_combo_at(unsigned id, double x, double y, double w, const char *const *items,
		int n, int *sel) {
	struct theme *th = &U.th;
	double h = 32;
	enum change ch = UI_SAME;
	if (U.combo.done_id == id) {
		*sel = U.combo.done_index;
		U.combo.done_id = 0;
		ch = UI_SET;
	}
	bool open = U.combo.id == id;
	bool hover = ui_hover(x, y, w, h);
	if (ui_clicked(id, x, y, w, h) && n > 0) {
		U.combo.id = id;
		U.combo.items = items;
		U.combo.n = n;
		U.combo.sel = *sel;
		U.combo.x = x;
		U.combo.y = y + h + 2;
		U.combo.w = w;
		/* The chosen one in view */
		U.combo.top = *sel - COMBO_ROWS / 2;
		U.again = true;
	}
	ui_fill(x, y, w, h, th->surface);
	ui_frame(x, y, w, h, open ? th->accent : hover ? th->muted : th->border);
	const char *text = *sel >= 0 && *sel < n ? items[*sel] : "—";
	ui_text(F_TEXT, text, x + 10, y + (h - ui_text_height(F_TEXT)) / 2.0, th->text, w - 40);
	ui_text_centred(F_ICON_SMALL, open ? "\xee\x97\x8e" : "\xee\x97\x8f", x + w - 30, y, 26, h,
		th->muted); /* expand_less, expand_more */
	return ch;
}

enum change ui_combo(const char *label, const char *desc, const char *const *items, int n,
		int *sel) {
	double y = row(label, desc);
	return ui_combo_at(ui_id(label, 2), control_x(), y + (ROW_H - 32) / 2.0, CTRL_W, items, n,
		sel);
}

bool ui_button(unsigned id, double x, double y, double w, double h, const char *label,
		bool primary) {
	struct theme *th = &U.th;
	bool hover = ui_hover(x, y, w, h);
	bool clicked = ui_clicked(id, x, y, w, h);
	bool held = U.active == id && U.down && hover;
	if (primary) {
		ui_fill(x, y, w, h, held ? th->text : th->accent);
		ui_text_centred(F_BOLD, label, x, y, w, h, th->bg);
	} else {
		ui_fill(x, y, w, h, hover ? th->surface : th->bg);
		ui_frame(x, y, w, h, hover ? th->accent : th->border);
		ui_text_centred(F_TEXT, label, x, y, w, h, hover ? th->accent : th->text);
	}
	return clicked;
}

bool ui_button_row(const char *label, const char *desc, const char *button) {
	int w = ui_text_width(F_TEXT, button) + 32;
	if (w < 110)
		w = 110;
	double y = row_beside(label, desc, w);
	return ui_button(ui_id(label, 3), U.x + U.w - w, y + (ROW_H - 32) / 2.0, w, 32, button,
		false);
}

void ui_value_row(const char *label, const char *value) {
	/* The value gets what the label leaves */
	double room = U.w - ui_text_width(F_TEXT, label) - 32;
	double y = row_beside(label, NULL, room);
	int tw = ui_text_width(F_TEXT, value);
	if (tw > room)
		tw = (int)room;
	ui_text(F_TEXT, value, U.x + U.w - tw, y + (ROW_H - ui_text_height(F_TEXT)) / 2.0,
		U.th.muted, room);
}
