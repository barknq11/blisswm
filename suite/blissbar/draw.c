#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../common/ipc.h"
#include "../common/power.h"
#include "bar.h"

/* Layout: square workspace cells on the left (1 to 5, more while used);
 * the date and clock in the middle, with the song and a recording to their
 * left while there is one; tray, bell, network, brightness, volume and power
 * on the right, as icons, their words and numbers shown on hover.
 * Everything you can point at lights up under the pointer, and stays lit
 * while the panel it opened is up. */

#define TEXT_FONT "JetBrainsMono Nerd Font 10"
#define ICON_FONT "Material Symbols Outlined 15"
#define PAD 12      /* inside each right-hand module */
#define ICON_GAP 6  /* between an icon and its text */
/* Icons are laid out by their ink, what's actually drawn, not by the font's
 * advance: Material Symbols glyphs carry side bearings of very different
 * sizes, which made the gaps uneven. Text keeps its monospace cells. */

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
#define ICON_PLAYING     "\xee\x90\x85" /* music_note */
#define ICON_RECORD      "\xee\xa0\xb7" /* radio_button_checked */
#define ICON_MIC         "\xee\x80\xa9" /* mic */
#define ICON_MIC_OFF     "\xee\x80\xab" /* mic_off */
#define ICON_PAUSED      "\xee\x80\xb4" /* pause */
#define ICON_BELL_OFF    "\xee\x9f\xb6" /* notifications_off */
#define ICON_BRIGHT_LOW  "\xee\x86\xad" /* brightness_low */
#define ICON_BRIGHT_MID  "\xee\x86\xae" /* brightness_medium */
#define ICON_BRIGHT_HIGH "\xee\x86\xac" /* brightness_high */
#define ICON_BT_ON       "\xee\x86\xa8" /* bluetooth_connected */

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
		cairo_move_to(cr, font == icon_font ? x - ink.x : x, y);
		pango_cairo_show_layout(cr, layout);
	}
	g_object_unref(layout);
	/* Text keeps its cell width (monospace: the clock never makes the bar
	 * shift as digits change); icons are as wide as their ink */
	return font == icon_font ? ink.width : logical.width;
}

static void add_hit(struct bar_output *o, int x, int width, enum module m, int index) {
	if (o->nhits < MAX_HITS)
		o->hits[o->nhits++] = (struct hit){x, width, m, index};
}

static enum panel_id module_panel(enum module m) {
	return m == MOD_CLOCK || m == MOD_DATE ? PANEL_CALENDAR : m == MOD_BELL ? PANEL_HISTORY :
		m == MOD_POWER ? PANEL_POWER : m == MOD_MEDIA ? PANEL_MEDIA :
		m == MOD_VOLUME ? PANEL_SOUND :
		m == MOD_NETWORK || m == MOD_BLUETOOTH ? PANEL_NETWORK : PANEL_NONE;
}

/* Under the pointer, or its panel is open */
static enum module panel_opener; /* network and Bluetooth share a panel */

static bool hovered(struct bar_output *o, enum module m, int index) {
	if (module_panel(m) != PANEL_NONE && panel_open_id() == module_panel(m) &&
			(m != MOD_NETWORK && m != MOD_BLUETOOTH ? true : panel_opener == m))
		return true;
	return bar.pointer_output == o && bar.hover_module == m && bar.hover_index == index;
}

/* An icon and a label in a padded block, right-aligned so it ends at
 * `right`. Returns where the block starts. */
static int module(struct bar_output *o, cairo_t *cr, int right, enum module m,
		const char *icon, const char *label, struct color fg) {
	int iw = icon ? text(cr, icon_font, icon, 0, fg, false) : 0;
	int lw = label ? text(cr, text_font, label, 0, fg, false) : 0;
	int width = PAD + iw + (icon && label ? ICON_GAP : 0) + lw + PAD;
	int x = right - width;

	if (hovered(o, m, 0)) {
		set_color(cr, bar.theme.surface);
		cairo_rectangle(cr, x, 0, width, BAR_HEIGHT);
		cairo_fill(cr);
	}
	if (icon)
		text(cr, icon_font, icon, x + PAD, hovered(o, m, 0) ? bar.theme.accent : fg, true);
	if (label)
		text(cr, text_font, label, x + PAD + iw + (icon ? ICON_GAP : 0), fg, true);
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

#define WORKSPACES_SHOWN 5

/* 1 to 5 always, the empty ones dimmed; 6 to 10 only while they hold
 * windows, light up, or you're on one. Returns where they end. */
static int draw_workspaces(struct bar_output *o, cairo_t *cr) {
	struct workspace *ws = screen_workspaces(o);
	if (!ws)
		return 0;
	int x = -BAR_HEIGHT;
	for (int i = 0; i < MAX_WORKSPACES; i++) {
		if (i >= WORKSPACES_SHOWN && !ws[i].windows && !ws[i].active && !ws[i].urgent)
			continue;
		x += BAR_HEIGHT;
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
		/* Lit: something opened there for you, in the urgent colour with a
		 * line under it, until you go and look */
		if (ws[i].urgent && !ws[i].active) {
			fg = bar.theme.urgent;
			set_color(cr, bar.theme.urgent);
			cairo_rectangle(cr, x + 6, BAR_HEIGHT - 3, BAR_HEIGHT - 12, 2);
			cairo_fill(cr);
		}
		char num[12];
		snprintf(num, sizeof(num), "%d", i + 1);
		int w = text(cr, text_font, num, 0, fg, false);
		text(cr, text_font, num, x + (BAR_HEIGHT - w) / 2.0, fg, true);
		add_hit(o, x, BAR_HEIGHT, MOD_WORKSPACE, i + 1);
	}
	return x + BAR_HEIGHT;
}

/* The middle: "Sun 2026/12/6   19:15", centred on the screen; a click
 * opens the calendar */
static void clock_label(char *buf, size_t len) {
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char day[8], hm[8];
	strftime(day, sizeof(day), "%a", &tm);
	strftime(hm, sizeof(hm), "%H:%M", &tm);
	snprintf(buf, len, "%s %d/%d/%d   %s", day, tm.tm_year + 1900, tm.tm_mon + 1,
		tm.tm_mday, hm);
}

static int clock_width(cairo_t *cr) {
	char buf[64];
	clock_label(buf, sizeof(buf));
	return PAD + text(cr, text_font, buf, 0, bar.theme.text, false) + PAD;
}

static int draw_clock(struct bar_output *o, cairo_t *cr, int right) {
	char buf[64];
	clock_label(buf, sizeof(buf));
	return module(o, cr, right, MOD_CLOCK, NULL, buf, bar.theme.text);
}

static int draw_power(struct bar_output *o, cairo_t *cr, int right) {
	return module(o, cr, right, MOD_POWER, POWER_ICON, NULL, bar.theme.text);
}

static int draw_volume(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.audio_ok)
		return right;
	/* Just the icon (it follows the level); the number on hover */
	bool show = hovered(o, MOD_VOLUME, 0);
	char buf[16];
	if (bar.muted)
		return module(o, cr, right, MOD_VOLUME, ICON_VOLUME_OFF, show ? "mute" : NULL,
			bar.theme.muted);
	snprintf(buf, sizeof(buf), "%d%%", bar.volume);
	const char *icon = bar.volume == 0 ? ICON_VOLUME_MUTE :
		bar.volume < 50 ? ICON_VOLUME_DOWN : ICON_VOLUME_UP;
	return module(o, cr, right, MOD_VOLUME, icon, show ? buf : NULL, bar.theme.text);
}

static int draw_brightness(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.bright_ok)
		return right;
	char buf[16];
	snprintf(buf, sizeof(buf), "%d%%", bar.brightness);
	const char *icon = bar.brightness < 34 ? ICON_BRIGHT_LOW :
		bar.brightness < 67 ? ICON_BRIGHT_MID : ICON_BRIGHT_HIGH;
	return module(o, cr, right, MOD_BRIGHTNESS, icon, hovered(o, MOD_BRIGHTNESS, 0) ? buf : NULL,
		bar.theme.text);
}

/* A bell, crossed out in do-not-disturb */
static int draw_bell(struct bar_output *o, cairo_t *cr, int right) {
	if (!bar.dnd_known)
		return right;
	return module(o, cr, right, MOD_BELL, bar.dnd ? ICON_BELL_OFF : ICON_BELL, NULL,
		bar.dnd ? bar.theme.muted : bar.theme.text);
}

/* Recording: a red dot and the time (click stops), then the mic (click
 * mutes or unmutes it in the recording) */
static int draw_record(struct bar_output *o, cairo_t *cr, int right) {
	bool mic;
	char label[32];
	if (!record_visible(&mic, label, sizeof(label)))
		return right;
	right = module(o, cr, right, MOD_REC_MIC, mic ? ICON_MIC : ICON_MIC_OFF, NULL,
		mic ? bar.theme.text : bar.theme.muted);
	return module(o, cr, right, MOD_RECORD, ICON_RECORD, label, bar.theme.urgent);
}

/* The song, left of the clock: its cover (or a note) and title; hovered,
 * previous / play-pause / next buttons after it; a thin line under it
 * for how far into the track you are */
#define MEDIA_BUTTON 26

/* The song's width at rest (no hover buttons), for centring the middle */
static int media_width(cairo_t *cr) {
	bool playing;
	char label[160];
	if (!media_visible(&playing, label, sizeof(label)))
		return 0;
	cairo_surface_t *art = media_cover_small();
	int iw = art ? cairo_image_surface_get_width(art) :
		text(cr, icon_font, playing ? ICON_PLAYING : ICON_PAUSED, 0, bar.theme.text, false);
	return PAD + iw + ICON_GAP + text(cr, text_font, label, 0, bar.theme.text, false) + PAD;
}

/* A recording's width: the dot and time, and the mic */
static int record_width(cairo_t *cr) {
	bool mic;
	char label[32];
	if (!record_visible(&mic, label, sizeof(label)))
		return 0;
	struct color c = bar.theme.text;
	return PAD + text(cr, icon_font, ICON_RECORD, 0, c, false) + ICON_GAP +
		text(cr, text_font, label, 0, c, false) + PAD +
		PAD + text(cr, icon_font, mic ? ICON_MIC : ICON_MIC_OFF, 0, c, false) + PAD;
}

static int draw_media(struct bar_output *o, cairo_t *cr, int right, int limit) {
	bool playing;
	char label[160];
	if (!media_visible(&playing, label, sizeof(label)))
		return right;
	struct color fg = playing ? bar.theme.text : bar.theme.muted;
	bool hov = panel_open_id() == PANEL_MEDIA ||
		(bar.pointer_output == o && bar.hover_module == MOD_MEDIA);
	cairo_surface_t *art = media_cover_small();
	int iw = art ? cairo_image_surface_get_width(art) :
		text(cr, icon_font, playing ? ICON_PLAYING : ICON_PAUSED, 0, fg, false);
	int lw = text(cr, text_font, label, 0, fg, false);
	int controls = hov ? 8 + 3 * MEDIA_BUTTON : 0;
	int width = PAD + iw + ICON_GAP + lw + controls + PAD;
	int x = right - width;
	if (x < limit)
		return right; /* no room beside the clock: leave it to the panel */

	if (hov) {
		set_color(cr, bar.theme.surface);
		cairo_rectangle(cr, x, 0, width, BAR_HEIGHT);
		cairo_fill(cr);
	}
	if (art) {
		cairo_save(cr);
		cairo_set_source_surface(cr, art, x + PAD, (BAR_HEIGHT - iw) / 2.0);
		cairo_paint_with_alpha(cr, playing ? 1 : 0.5);
		cairo_restore(cr);
	} else {
		text(cr, icon_font, playing ? ICON_PLAYING : ICON_PAUSED, x + PAD, fg, true);
	}
	int tx = x + PAD + iw + ICON_GAP;
	text(cr, text_font, label, tx, fg, true);
	add_hit(o, x, PAD + iw + ICON_GAP + lw + (hov ? 4 : PAD), MOD_MEDIA, 0);
	if (hov) {
		static const char *const icons[3] = {"\xee\x81\x85", NULL, "\xee\x81\x84"};
		int bx = tx + lw + 8;
		for (int i = 0; i < 3; i++, bx += MEDIA_BUTTON) {
			const char *icon = i == 1 ? (playing ? ICON_PAUSED : "\xee\x80\xb7") : icons[i];
			bool lit = bar.hover_index == i + 1;
			int w = text(cr, icon_font, icon, 0, fg, false);
			text(cr, icon_font, icon, bx + (MEDIA_BUTTON - w) / 2.0,
				lit ? bar.theme.accent : bar.theme.text, true);
			add_hit(o, bx, MEDIA_BUTTON, MOD_MEDIA, i + 1);
		}
	}
	/* How far in: the played part, in the accent, along the bottom */
	double frac = media_progress();
	if (frac >= 0) {
		int inner = width - 2 * PAD;
		set_color(cr, bar.theme.accent);
		cairo_rectangle(cr, x + PAD, BAR_HEIGHT - 3, inner * (frac > 1 ? 1 : frac), 2);
		cairo_fill(cr);
	}
	return x;
}

static int draw_network(struct bar_output *o, cairo_t *cr, int right) {
	bool show = hovered(o, MOD_NETWORK, 0);
	if (!bar.net_up)
		return module(o, cr, right, MOD_NETWORK, ICON_OFFLINE, show ? "offline" : NULL,
			bar.theme.muted);
	const char *label = bar.net_show_ip && bar.net_ip[0] ? bar.net_ip :
		bar.net_wifi ? (bar.net_ssid[0] ? bar.net_ssid : "wi-fi") : "wired";
	/* Wired gets the Wi-Fi glyph too: one clean shape for "online" */
	return module(o, cr, right, MOD_NETWORK, ICON_WIFI, show ? label : NULL, bar.theme.text);
}

/* Only while a device is connected: headphones, a controller... */
static int draw_bluetooth(struct bar_output *o, cairo_t *cr, int right) {
	char label[200];
	if (!bt_connected_summary(label, sizeof(label)))
		return right;
	bool show = hovered(o, MOD_BLUETOOTH, 0);
	return module(o, cr, right, MOD_BLUETOOTH, ICON_BT_ON, show ? label : NULL, bar.theme.text);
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

	int left = draw_workspaces(o, cr);

	/* The middle: a recording, the song and the clock, centred as one
	 * group (at rest: the song's hover buttons grow out to the left
	 * without moving the clock) */
	int group = record_width(cr) + media_width(cr) + clock_width(cr);
	int middle = draw_clock(o, cr, (o->width + group) / 2);
	middle = draw_media(o, cr, middle, left + 2 * PAD);
	draw_record(o, cr, middle);

	/* The right: status, icons only until you point at them */
	int right = o->width;
	right = draw_power(o, cr, right);
	right = draw_volume(o, cr, right);
	right = draw_brightness(o, cr, right);
	right = draw_network(o, cr, right);
	right = draw_bluetooth(o, cr, right);
	right = draw_bell(o, cr, right);
	/* The tray's cells are wider than their icons: line the last icon up
	 * so the gap to the next module is the same 2 * PAD as everywhere
	 * (tray icons fill their square, near enough) */
	draw_tray(o, cr, right - PAD + (BAR_HEIGHT - TRAY_ICON_SIZE) / 2);
}

/* ---- pointer actions ---- */

/* Open the module's panel under it */
static void toggle_panel(enum module m) {
	struct bar_output *o = bar.pointer_output;
	if (!o)
		return;
	/* Under the module's main part, once: the song also has hover buttons,
	 * and toggling for each would open and close it again */
	for (int i = 0; i < o->nhits; i++) {
		if (o->hits[i].module == m && o->hits[i].index == 0) {
			/* The other icon of a shared panel moves it, rather than closing it */
			if (panel_open_id() == module_panel(m) && panel_opener != m)
				panel_close();
			panel_opener = m;
			panel_toggle(module_panel(m), o, o->hits[i].x, o->hits[i].width,
				bar.button_serial);
			return;
		}
	}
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
		else if (button == MIDDLE)
			audio_toggle_mute();
		else
			toggle_panel(m);
		break;
	case MOD_NETWORK:
		if (button == RIGHT)
			spawn((const char *const[]){"nm-connection-editor", NULL});
		else if (button == MIDDLE) {
			bar.net_show_ip = !bar.net_show_ip;
			bar_redraw();
		} else
			toggle_panel(m);
		break;
	case MOD_BLUETOOTH:
		toggle_panel(m);
		break;
	case MOD_BRIGHTNESS:
		brightness_refresh();
		break;
	case MOD_LAYOUT:
		bliss_command("keyboard_layout next");
		break;
	case MOD_MEDIA:
		if (index > 0)
			media_control(index - 1); /* the hover buttons */
		else if (button == LEFT)
			toggle_panel(m);
		else
			media_click(button);
		break;
	case MOD_RECORD:
		spawn((const char *const[]){"blissshot", "record", NULL});
		break;
	case MOD_REC_MIC:
		spawn((const char *const[]){"blissshot", "mic", NULL});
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
	case MOD_RECORD:
	case MOD_REC_MIC:
	case MOD_BLUETOOTH:
		break;
	case MOD_MEDIA:
		media_scroll_volume(steps); /* that app's volume only */
		break;
	case MOD_TRAY:
		if (index < tray_count)
			tray_scroll(&tray_items[index], steps);
		break;
	case MOD_NONE:
		break;
	}
}
