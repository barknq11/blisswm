#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>

#include "bar.h"

/* Notification history, from the bell: what blissnotify closed, newest
 * first, as cards. Click one to show it again (its buttons with it), its
 * cross or a right-click to forget it. The header turns do-not-disturb on
 * and off and clears the lot. blissnotify says when the list changes. */

#define NAME "org.freedesktop.Notifications"
#define PATH "/org/freedesktop/Notifications"
#define IFACE "org.blisswm.Notify"

#define WIDTH 380
#define PAD 12
#define HEADER 46
#define BUTTON 30
#define CARD_PAD 10
#define ICON_PX 16
#define BODY_LINES 3
#define MAX_HEIGHT 520
#define EMPTY_HEIGHT 150
#define MAX_ENTRIES 30

#define ICON_CLEAR "\xee\x85\xac"    /* delete_sweep */
#define ICON_CLOSE "\xee\x97\x8d"    /* close */
#define ICON_BELL "\xee\x9f\xb4"     /* notifications */
#define ICON_BELL_OFF "\xee\x9f\xb6" /* notifications_off */

struct entry {
	uint32_t id;
	char *app, *summary, *body; /* body is Pango markup */
	time_t when;
	cairo_surface_t *icon;
	int y, height; /* in the list, before scrolling */
};

enum hover { H_NONE, H_DND, H_CLEAR, H_CARD, H_FORGET };

static struct {
	bool open;
	struct entry entries[MAX_ENTRIES];
	int count;
	int content_height; /* of all the cards */
	int height;         /* the panel's, fixed while open */
	int scroll;
	enum hover hover;
	int hover_card;
} hs;

static void clear_entries(void) {
	for (int i = 0; i < hs.count; i++) {
		free(hs.entries[i].app);
		free(hs.entries[i].summary);
		free(hs.entries[i].body);
		if (hs.entries[i].icon)
			cairo_surface_destroy(hs.entries[i].icon);
	}
	hs.count = 0;
}

static int body_width(void) {
	return WIDTH - PAD * 2 - CARD_PAD * 2;
}

/* Card heights, measured with a scratch surface */
static void layout(void) {
	cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(scratch);
	int y = 0, h;
	for (int i = 0; i < hs.count; i++) {
		struct entry *e = &hs.entries[i];
		e->y = y;
		int height = CARD_PAD;
		panel_text_size(cr, PF_SMALL, "Ag", 0, 0, false, NULL, &h);
		height += h + 4;
		panel_text_size(cr, PF_BOLD, e->summary, body_width(), 1, false, NULL, &h);
		height += h;
		if (*e->body) {
			panel_text_size(cr, PF_TEXT, e->body, body_width(), BODY_LINES, true, NULL, &h);
			height += 2 + h;
		}
		e->height = height + CARD_PAD;
		y += e->height + 1; /* a hairline between cards */
	}
	hs.content_height = y;
	cairo_destroy(cr);
	cairo_surface_destroy(scratch);
}

static void fetch(void) {
	clear_entries();
	sd_bus *bus = tray_bus();
	sd_bus_message *reply = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	if (bus && sd_bus_call_method(bus, NAME, PATH, IFACE, "History", &err, &reply, "") >= 0 &&
			sd_bus_message_enter_container(reply, 'a', "(usssst)") > 0) {
		uint32_t id;
		const char *app, *icon, *summary, *body;
		uint64_t when;
		while (hs.count < MAX_ENTRIES && sd_bus_message_read(reply, "(usssst)",
				&id, &app, &icon, &summary, &body, &when) > 0) {
			struct entry *e = &hs.entries[hs.count++];
			*e = (struct entry){.id = id, .app = strdup(app), .summary = strdup(summary),
				.body = strdup(body), .when = (time_t)when};
			/* Drawn at half size, sharp on scaled outputs too */
			e->icon = *icon ? icon_load_name(icon, NULL, ICON_PX * 2) : NULL;
		}
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
	layout();
}

static void clamp_scroll(void) {
	int room = hs.height - HEADER;
	int max = hs.content_height > room ? hs.content_height - room : 0;
	if (hs.scroll > max)
		hs.scroll = max;
	if (hs.scroll < 0)
		hs.scroll = 0;
}

static void history_open(void) {
	hs.open = true;
	hs.scroll = 0;
	hs.hover = H_NONE;
	fetch();
}

static void history_close(void) {
	hs.open = false;
	clear_entries();
}

static void history_size(int *width, int *height) {
	int h = HEADER + (hs.count ? hs.content_height : EMPTY_HEIGHT);
	hs.height = h > MAX_HEIGHT ? MAX_HEIGHT : h;
	*width = WIDTH;
	*height = hs.height;
}

void history_changed(void) {
	if (!hs.open)
		return;
	fetch();
	if (hs.hover_card >= hs.count)
		hs.hover = H_NONE;
	clamp_scroll();
	panel_redraw();
}

static void ago(time_t when, char *out, size_t len) {
	time_t now = time(NULL);
	long s = (long)(now - when);
	if (s < 60)
		snprintf(out, len, "now");
	else if (s < 3600)
		snprintf(out, len, "%ldm", s / 60);
	else if (s < 86400)
		snprintf(out, len, "%ldh", s / 3600);
	else {
		struct tm tm;
		localtime_r(&when, &tm);
		strftime(out, len, "%d %b", &tm);
	}
}

/* The header's two buttons, from the right */
static int clear_x(void) {
	return WIDTH - PAD - BUTTON;
}

static int dnd_x(void) {
	return clear_x() - BUTTON - 4;
}

static int header_button_y(void) {
	return (HEADER - BUTTON) / 2;
}

static void forget_box(struct entry *e, double *x, double *y) {
	*x = WIDTH - PAD - 4 - 22;
	*y = HEADER + e->y - hs.scroll + 4;
}

static void history_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	int h;
	panel_text_size(cr, PF_BOLD, "Notifications", 0, 0, false, NULL, &h);
	panel_text(cr, PF_BOLD, "Notifications", PAD + 4, (HEADER - h) / 2.0, th->text, 0, 0, false);

	int by = header_button_y();
	bool dnd_lit = hs.hover == H_DND, clear_lit = hs.hover == H_CLEAR;
	if (bar.dnd_known) {
		if (dnd_lit)
			panel_fill(cr, dnd_x(), by, BUTTON, BUTTON, th->surface);
		panel_text_centred(cr, PF_ICON, bar.dnd ? ICON_BELL_OFF : ICON_BELL, dnd_x(), by,
			BUTTON, BUTTON, dnd_lit ? th->accent : bar.dnd ? th->urgent : th->text);
	}
	if (clear_lit)
		panel_fill(cr, clear_x(), by, BUTTON, BUTTON, th->surface);
	panel_text_centred(cr, PF_ICON, ICON_CLEAR, clear_x(), by, BUTTON, BUTTON,
		clear_lit ? th->accent : hs.count ? th->text : th->muted);
	panel_fill(cr, 1, HEADER - 1, width - 2, 1, th->border);

	if (!hs.count) {
		int room = height - HEADER;
		panel_text_centred(cr, PF_ICON_BIG, bar.dnd ? ICON_BELL_OFF : ICON_BELL,
			0, HEADER + room / 2.0 - 34, width, 40, th->muted);
		panel_text_centred(cr, PF_TEXT, bar.dnd ? "Do not disturb is on" : "No notifications",
			0, HEADER + room / 2.0 + 14, width, 20, th->muted);
		return;
	}

	cairo_rectangle(cr, 1, HEADER, width - 2, height - HEADER - 1);
	cairo_clip(cr);
	for (int i = 0; i < hs.count; i++) {
		struct entry *e = &hs.entries[i];
		double top = HEADER + e->y - hs.scroll;
		if (top + e->height < HEADER || top > height)
			continue;
		bool lit = (hs.hover == H_CARD || hs.hover == H_FORGET) && hs.hover_card == i;
		if (lit)
			panel_fill(cr, PAD - 6, top, width - (PAD - 6) * 2, e->height, th->surface);
		double x = PAD + CARD_PAD - 6, y = top + CARD_PAD;

		/* App line: icon, name, how long ago */
		int lh;
		panel_text_size(cr, PF_SMALL, "Ag", 0, 0, false, NULL, &lh);
		double tx = x;
		if (e->icon) {
			cairo_save(cr);
			cairo_translate(cr, x, y + (lh - ICON_PX) / 2.0);
			cairo_scale(cr, 0.5, 0.5);
			cairo_set_source_surface(cr, e->icon, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
			tx += ICON_PX + 6;
		}
		char when[16];
		ago(e->when, when, sizeof(when));
		int ww;
		panel_text_size(cr, PF_SMALL, when, 0, 0, false, &ww, NULL);
		int right = width - PAD - CARD_PAD + 6 - (lit ? 24 : 0);
		panel_text(cr, PF_SMALL, e->app[0] ? e->app : "notification", tx, y, th->accent,
			right - ww - 8 - (int)tx, 1, false);
		panel_text(cr, PF_SMALL, when, right - ww, y, th->muted, 0, 0, false);
		y += lh + 4;

		y += panel_text(cr, PF_BOLD, e->summary, x, y, th->text, body_width(), 1, false);
		if (*e->body)
			panel_text(cr, PF_TEXT, e->body, x, y + 2, th->muted, body_width(), BODY_LINES, true);

		if (lit) {
			double fx, fy;
			forget_box(e, &fx, &fy);
			if (hs.hover == H_FORGET)
				panel_fill(cr, fx, fy, 22, 22, th->bg);
			panel_text_centred(cr, PF_ICON, ICON_CLOSE, fx, fy, 22, 22,
				hs.hover == H_FORGET ? th->urgent : th->muted);
		}
		if (i + 1 < hs.count)
			panel_fill(cr, PAD, top + e->height, width - PAD * 2, 1, th->border);
	}
}

static enum hover hover_at(double x, double y, int *card) {
	int by = header_button_y();
	if (bar.dnd_known && panel_inside(x, y, dnd_x(), by, BUTTON, BUTTON))
		return H_DND;
	if (panel_inside(x, y, clear_x(), by, BUTTON, BUTTON))
		return H_CLEAR;
	if (y < HEADER || x < 0)
		return H_NONE;
	for (int i = 0; i < hs.count; i++) {
		struct entry *e = &hs.entries[i];
		double top = HEADER + e->y - hs.scroll;
		if (y >= top && y < top + e->height) {
			*card = i;
			double fx, fy;
			forget_box(e, &fx, &fy);
			return panel_inside(x, y, fx, fy, 22, 22) ? H_FORGET : H_CARD;
		}
	}
	return H_NONE;
}

static bool history_motion(double x, double y) {
	int card = -1;
	enum hover h = hover_at(x, y, &card);
	if (h == hs.hover && card == hs.hover_card)
		return false;
	hs.hover = h;
	hs.hover_card = card;
	return true;
}

static void call(const char *method, uint32_t id) {
	sd_bus *bus = tray_bus();
	if (!bus)
		return;
	sd_bus_call_method_async(bus, NULL, NAME, PATH, IFACE, method, NULL, NULL, "u", id);
	sd_bus_flush(bus);
}

/* Drop a card here at once; blissnotify's signal confirms it */
static void drop(int i) {
	struct entry *e = &hs.entries[i];
	free(e->app);
	free(e->summary);
	free(e->body);
	if (e->icon)
		cairo_surface_destroy(e->icon);
	memmove(e, e + 1, (hs.count - i - 1) * sizeof(*e));
	hs.count--;
	layout();
	clamp_scroll();
	hs.hover = H_NONE;
}

static void history_press(double x, double y, uint32_t button) {
	enum { RIGHT = 0x111 };
	int card = -1;
	switch (hover_at(x, y, &card)) {
	case H_DND:
		dnd_toggle();
		break;
	case H_CLEAR:
		if (hs.count) {
			call("Forget", 0);
			clear_entries();
			layout();
			hs.scroll = 0;
		}
		break;
	case H_FORGET:
		call("Forget", hs.entries[card].id);
		drop(card);
		break;
	case H_CARD:
		if (button == RIGHT) {
			call("Forget", hs.entries[card].id);
			drop(card);
		} else {
			call("RestoreId", hs.entries[card].id);
			panel_close();
		}
		break;
	case H_NONE:
		break;
	}
}

static void history_scroll(int steps) {
	hs.scroll += steps * 40;
	clamp_scroll();
}

const struct panel_kind history_panel = {
	.open = history_open,
	.close = history_close,
	.size = history_size,
	.draw = history_draw,
	.motion = history_motion,
	.press = history_press,
	.scroll = history_scroll,
};
