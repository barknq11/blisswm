#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../common/ipc.h"
#include "../common/power.h"
#include "bar.h"

/* Layout: square workspace cells on the left; network, volume, the date,
 * the clock and the power button on the right. Everything you can point at
 * lights up under the pointer, and stays lit while the panel it opened is
 * up. */

#define TEXT_FONT "JetBrainsMono Nerd Font 10"
#define ICON_FONT "Material Symbols Outlined 15"
#define PAD 12      /* inside each right-hand module */
#define ICON_GAP 6  /* between an icon and its text */

/* Material Symbols code points */
#define ICON_VOLUME_UP   ""
#define ICON_VOLUME_DOWN ""
#define ICON_VOLUME_MUTE ""
#define ICON_VOLUME_OFF  ""
#define ICON_WIFI        ""
#define ICON_OFFLINE     ""
#define ICON_SCHEDULE    ""
#define ICON_CALENDAR    ""
#define ICON_LAYOUT      "\xee\xa2\x94" /* language (a globe) */
#define ICON_BELL        "\xee\x9f\xb4" /* notifications */
#define ICON_BELL_OFF    "\xee\x9f\xb6" /* notifications_off */
#define ICON_BRIGHT_LOW  "\xee\x86\xad" /* brightness_low */
#define ICON_BRIGHT_MID  "\xee\x86\xae" /* brightness_medium */
#define ICON_BRIGHT_HIGH "\xee\x86\xac" /* brightness_high */

static PangoFontDescription *text_font, *icon_font;

static void set_color(cairo_t *cr, struct color c) {
	cairo_set_source_rgb(cr, c.r, c.g, c.b);
}

/* Draw text vertically centred at x (or only measure it); returns its width */
static int text(cairo_t *cr, PangoFontDescription *font, const char *s,
		double x, struct color c, bool draw) {
	PangoLayout *layout = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(layout, font);
	pango_layout_set_text(layout, s, -1);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(layout, &ink, &logical);
	if (draw) {
		set_color(cr, c);
		/* Centre on the ink for icons (their line box is tall), on the
		 * line box for text so baselines agree */
		double y = font == icon_font
			? (BAR_HEIGHT - ink.height) / 2.0 - ink.y
			: (BAR_HEIGHT - logical.height) / 2.0;
		cairo_move_to(cr, x, y);
		pango_cairo_show_layout(cr, layout);
	}
	g_object_unref(layout);
	return logical.width;
}

static void add_hit(struct bar_output *o, int x, int width, enum module m, int index) {
	if (o->nhits < MAX_HITS)
		o->hits[o->nhits++] = (struct hit){x, width, m, index};
}

static enum panel_id module_panel(enum module m) {
	return m == MOD_CLOCK || m == MOD_DATE ? PANEL_CALENDAR : m == MOD_BELL ? PANEL_HISTORY :
		m == MOD_POWER ? PANEL_POWER : PANEL_NONE;
}

/* Under the pointer, or its panel is open */
static bool hovered(struct bar_output *o, enum module m, int index) {
	if (module_panel(m) != PANEL_NONE && panel_open_id() == module_panel(m))
		return true;
	return bar.pointer_output == o && bar.hover_module == m && bar.hover_index == index;
}

/* An icon and a label in a padded block, right-aligned so it ends at
 * `right`. Returns where the block starts. */
static int module(struct bar_output *o, cairo_t *cr, int right, enum module m,
		const char *icon, const char *label, struct color fg) {
	int iw = text(cr, icon_font, icon, 0, fg, false);
	int lw = label ? text(cr, text_font, label, 0, fg, false) : 0;
	int width = PAD + iw + (label ? ICON_GAP + lw : 0) + PAD;
	int x = right - width;

	if (hovered(o, m, 0)) {
		set_color(cr, bar.theme.surface);
		cairo_rectangle(cr, x, 0, width, BAR_HEIGHT);
		cairo_fill(cr);
	}
	text(cr, icon_font, icon, x + PAD, hovered(o, m, 0) ? bar.theme.accent : fg, true);
	if (label)
		text(cr, text_font, label, x + PAD + iw + ICON_GAP, fg, true);
	add_hit(o, x, width, m, 0);
	return x;
}

static struct workspace *screen_workspaces(struct bar_output *o) {
	for (int i = 0; i < bar.nscreens; i++)
		if (o->name && !strcmp(bar.screens[i].output, o->name))
			return bar.screens[i].ws;
	/* Unknown name (older compositor): use the first screen */
	return bar.nscreens > 0 ? bar.screens[0].ws : NULL;
}

static void draw_workspaces(struct bar_output *o, cairo_t *cr) {
	struct workspace *ws = screen_workspaces(o);
	if (!ws)
		return;
	for (int i = 0; i < MAX_WORKSPACES; i++) {
		int x = i * BAR_HEIGHT;
		struct color fg = ws[i].windows ? bar.theme.text : bar.theme.muted;
		if (ws[i].active) {
			set_color(cr, bar.theme.accent);
			cairo_rectangle(cr, x, 0, BAR_HEIGHT, BAR_HEIGHT);
			cairo_fill(cr);
			fg = bar.theme.bg;
		} else if (hovered(o, MOD_WORKSPACE, i + 1)) {
			set_color(cr, bar.theme.surface);
			cairo_rectangle(cr, x, 0, BAR_HEIGHT, BAR_HEIGHT);
			cairo_fill(cr);
		}
		if (ws[i].windows && !ws[i].active) {
			/* A small square marks workspaces with windows on them */
			set_color(cr, bar.theme.accent);
			cairo_rectangle(cr, x + BAR_HEIGHT / 2.0 - 3, BAR_HEIGHT - 5, 6, 2);
			cairo_fill(cr);
		}
		char num[12];
		snprintf(num, sizeof(num), "%d", i + 1);
		int w = text(cr, text_font, num, 0, fg, false);
		text(cr, text_font, num, x + (BAR_HEIGHT - w) / 2.0, fg, true);
		add_hit(o, x, BAR_HEIGHT, MOD_WORKSPACE, i + 1);
	}
}

static int draw_clock(struct bar_output *o, cairo_t *cr, int right) {
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char buf[16];
	strftime(buf, sizeof(buf), "%H:%M", &tm);
	return module(o, cr, right, MOD_CLOCK, ICON_SCHEDULE, buf, bar.theme.text);
}

/* Its own module, left of the clock: Sat 2026/12/5 */
static int draw_date(struct bar_output *o, cairo_t *cr, int right) {
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char day[8], buf[64];
	strftime(day, sizeof(day), "%a", &tm);
	snprintf(buf, sizeof(buf), "%s %d/%d/%d", day, tm.tm_year + 1900, tm.tm_mon + 1,
		tm.tm_mday);
	return module(o, cr, right, MOD_DATE, ICON_CALENDAR, buf, bar.theme.text);
}

static int draw_power(struct bar_output *o, cairo_t *cr, int right) {
	return module(o, cr, right, MOD_POWER, POWER_ICON, NULL, bar.theme.text);
}

static int draw_volume(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.audio_ok)
		return right;
	char buf[16];
	if (bar.muted)
		return module(o, cr, right, MOD_VOLUME, ICON_VOLUME_OFF, "mute", bar.theme.muted);
	snprintf(buf, sizeof(buf), "%d%%", bar.volume);
	const char *icon = bar.volume == 0 ? ICON_VOLUME_MUTE :
		bar.volume < 50 ? ICON_VOLUME_DOWN : ICON_VOLUME_UP;
	return module(o, cr, right, MOD_VOLUME, icon, buf, bar.theme.text);
}

static int draw_brightness(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.bright_ok)
		return right;
	char buf[16];
	snprintf(buf, sizeof(buf), "%d%%", bar.brightness);
	const char *icon = bar.brightness < 34 ? ICON_BRIGHT_LOW :
		bar.brightness < 67 ? ICON_BRIGHT_MID : ICON_BRIGHT_HIGH;
	return module(o, cr, right, MOD_BRIGHTNESS, icon, buf, bar.theme.text);
}

/* EN, AR...: the layout's code, shortened; "us" and "gb" read as EN */
static int draw_layout(struct bar_output *o, cairo_t *cr, int right) {
	if (bar.kb_count < 2)
		return right; /* one layout: nothing to show */
	const char *code = bar.kb_codes[bar.kb_active < bar.kb_count ? bar.kb_active : 0];
	char label[4];
	if (!strcmp(code, "us") || !strcmp(code, "gb"))
		snprintf(label, sizeof(label), "EN");
	else
		snprintf(label, sizeof(label), "%c%c", toupper((unsigned char)code[0]),
			code[1] ? toupper((unsigned char)code[1]) : ' ');
	return module(o, cr, right, MOD_LAYOUT, ICON_LAYOUT, label, bar.theme.text);
}

/* A bell, crossed out in do-not-disturb */
static int draw_bell(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.dnd_known)
		return right;
	return module(o, cr, right, MOD_BELL, bar.dnd ? ICON_BELL_OFF : ICON_BELL, NULL,
		bar.dnd ? bar.theme.muted : bar.theme.text);
}

static int draw_network(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.net_up)
		return module(o, cr, right, MOD_NETWORK, ICON_OFFLINE, "offline", bar.theme.muted);
	const char *label = bar.net_show_ip && bar.net_ip[0] ? bar.net_ip :
		bar.net_wifi ? (bar.net_ssid[0] ? bar.net_ssid : "wi-fi") : "wired";
	/* Wired gets the Wi-Fi glyph too: one clean shape for "online" */
	return module(o, cr, right, MOD_NETWORK, ICON_WIFI, label, bar.theme.text);
}

/* Tray icons in square cells, like the workspaces; a line under one that
 * wants attention */
static int draw_tray(struct bar_output *o, cairo_t *cr, int right) {
	int px = TRAY_ICON_SIZE * o->scale;
	for (int i = tray_count - 1; i >= 0; i--) {
		struct tray_item *it = &tray_items[i];
		if (!it->loaded || it->status == TRAY_PASSIVE)
			continue;
		cairo_surface_t *icon = tray_icon(it, px);
		if (!icon)
			continue;
		right -= BAR_HEIGHT;
		if (hovered(o, MOD_TRAY, i)) {
			set_color(cr, bar.theme.surface);
			cairo_rectangle(cr, right, 0, BAR_HEIGHT, BAR_HEIGHT);
			cairo_fill(cr);
		}
		double at = (BAR_HEIGHT - TRAY_ICON_SIZE) / 2.0;
		cairo_save(cr);
		cairo_translate(cr, right + at, at);
		cairo_scale(cr, 1.0 / o->scale, 1.0 / o->scale);
		cairo_set_source_surface(cr, icon, 0, 0);
		cairo_paint(cr);
		cairo_restore(cr);
		if (it->status == TRAY_ATTENTION) {
			set_color(cr, bar.theme.urgent);
			cairo_rectangle(cr, right + BAR_HEIGHT / 2.0 - 3, BAR_HEIGHT - 5, 6, 2);
			cairo_fill(cr);
		}
		add_hit(o, right, BAR_HEIGHT, MOD_TRAY, i);
	}
	return right;
}

void draw_output(struct bar_output *o, cairo_t *cr) {
	if (!text_font) {
		text_font = pango_font_description_from_string(TEXT_FONT);
		icon_font = pango_font_description_from_string(ICON_FONT);
	}
	o->nhits = 0;

	set_color(cr, bar.theme.bg);
	cairo_paint(cr);
	/* A hairline under the bar, in the same colour as inactive borders */
	set_color(cr, bar.theme.border);
	cairo_rectangle(cr, 0, BAR_HEIGHT - 1, o->width, 1);
	cairo_fill(cr);

	draw_workspaces(o, cr);
	int right = o->width;
	right = draw_power(o, cr, right);
	right = draw_clock(o, cr, right);
	right = draw_date(o, cr, right);
	right = draw_volume(o, cr, right);
	right = draw_brightness(o, cr, right);
	right = draw_network(o, cr, right);
	right = draw_layout(o, cr, right);
	right = draw_bell(o, cr, right);
	draw_tray(o, cr, right - 4);
}

/* ---- pointer actions ---- */

/* Open the module's panel under it */
static void toggle_panel(enum module m) {
	struct bar_output *o = bar.pointer_output;
	if (!o)
		return;
	for (int i = 0; i < o->nhits; i++)
		if (o->hits[i].module == m)
			panel_toggle(module_panel(m), o, o->hits[i].x, o->hits[i].width,
				bar.button_serial);
}

void hit_click(enum module m, int index, uint32_t button) {
	enum { LEFT = 0x110, RIGHT = 0x111, MIDDLE = 0x112 };
	char cmd[32];
	switch (m) {
	case MOD_WORKSPACE:
		snprintf(cmd, sizeof(cmd), "workspace %d", index);
		bliss_command(cmd);
		break;
	case MOD_VOLUME:
		if (button == RIGHT)
			spawn((const char *const[]){"pavucontrol", NULL});
		else
			audio_toggle_mute();
		break;
	case MOD_NETWORK:
		if (button == RIGHT)
			spawn((const char *const[]){"nm-connection-editor", NULL});
		else {
			bar.net_show_ip = !bar.net_show_ip;
			bar_redraw();
		}
		break;
	case MOD_BRIGHTNESS:
		brightness_refresh();
		break;
	case MOD_LAYOUT:
		bliss_command("keyboard_layout next");
		break;
	case MOD_BELL:
		if (button == RIGHT)
			dnd_toggle();
		else
			toggle_panel(m);
		break;
	case MOD_CLOCK:
	case MOD_DATE:
	case MOD_POWER:
		toggle_panel(m);
		break;
	case MOD_TRAY:
		if (index < tray_count && bar.pointer_output) {
			struct bar_output *o = bar.pointer_output;
			int cell_x = 0;
			for (int i = 0; i < o->nhits; i++)
				if (o->hits[i].module == MOD_TRAY && o->hits[i].index == index)
					cell_x = o->hits[i].x;
			tray_activate(&tray_items[index], o, cell_x, button);
		}
		break;
	case MOD_NONE:
		break;
	}
}

/* steps > 0 is the wheel turned down (towards you) */
void hit_scroll(enum module m, int index, int steps) {
	switch (m) {
	case MOD_WORKSPACE:
		for (int i = 0; i < (steps > 0 ? steps : -steps); i++)
			bliss_command(steps > 0 ? "workspace next" : "workspace prev");
		break;
	case MOD_VOLUME:
		if (bar.audio_ok)
			audio_set_volume(bar.volume - 5 * steps);
		break;
	case MOD_NETWORK:
		bar.net_show_ip = !bar.net_show_ip;
		bar_redraw();
		break;
	case MOD_BRIGHTNESS:
		brightness_set(bar.brightness - 5 * steps);
		break;
	case MOD_LAYOUT:
		bliss_command(steps > 0 ? "keyboard_layout next" : "keyboard_layout prev");
		break;
	case MOD_BELL:
	case MOD_POWER:
	case MOD_CLOCK:
	case MOD_DATE:
		break;
	case MOD_TRAY:
		if (index < tray_count)
			tray_scroll(&tray_items[index], steps);
		break;
	case MOD_NONE:
		break;
	}
}
