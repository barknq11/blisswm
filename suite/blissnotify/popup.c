#define _POSIX_C_SOURCE 200809L
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "notify.h"

/* Popups, newest at the top: square, in the theme's colours, the app's
 * picture on the left, then its name, the summary and the body, and a row
 * of buttons for its actions. They slide in from the screen edge, fade
 * out, and the rest glide up into the gap. */

#define PAD 12
#define ICON_GAP 12
#define BUTTON_HEIGHT 26
#define BUTTON_GAP 6
#define SUMMARY_LINES 2
#define BODY_LINES 5
#define APPEAR_MS 220
#define CLOSE_MS 150
#define GLIDE_MS 180

#define APP_FONT "JetBrainsMono Nerd Font 8"
#define SUMMARY_FONT "JetBrainsMono Nerd Font Bold 10"
#define BODY_FONT "JetBrainsMono Nerd Font 10"

static PangoFontDescription *app_font, *summary_font, *body_font;

static void fonts(void) {
	if (app_font)
		return;
	app_font = pango_font_description_from_string(APP_FONT);
	summary_font = pango_font_description_from_string(SUMMARY_FONT);
	body_font = pango_font_description_from_string(BODY_FONT);
}

static float ease_out(float p) {
	float q = 1 - p;
	return 1 - q * q * q;
}

/* ---- the list ---- */

struct notification *notification_find(uint32_t id) {
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link)
		if (n->id == id && !n->closing)
			return n;
	return NULL;
}

void notification_free(struct notification *n) {
	free(n->app);
	free(n->summary);
	free(n->body);
	free(n->desktop_entry);
	free(n->icon_name);
	for (int i = 0; i < n->nactions; i++) {
		free(n->actions[i].key);
		free(n->actions[i].label);
	}
	if (n->icon)
		cairo_surface_destroy(n->icon);
	free(n);
}

static void history_add(struct notification *n) {
	if (n->transient) {
		notification_free(n);
		return;
	}
	wl_list_insert(&notify.history, &n->link);
	if (++notify.history_len > MAX_HISTORY) {
		struct notification *oldest = wl_container_of(notify.history.prev, oldest, link);
		wl_list_remove(&oldest->link);
		notification_free(oldest);
		notify.history_len--;
	}
	dbus_history_changed();
}

bool notify_quiet(void) {
	return notify.dnd || notify.dnd_fullscreen;
}

static int count_shown(void) {
	int n = 0;
	struct notification *it;
	wl_list_for_each(it, &notify.shown, link)
		if (!it->closing)
			n++;
	return n;
}

void notification_show(struct notification *n) {
	/* Quiet: straight to history, unless it's critical */
	if (notify_quiet() && n->urgency < 2) {
		/* Kept back by a game, not by you: say so when it's over */
		if (notify.dnd_fullscreen && !notify.dnd && !n->transient &&
				notify.nmissed < MAX_MISSED)
			notify.missed[notify.nmissed++] = n->id;
		dbus_closed(n->id, CLOSE_EXPIRED);
		history_add(n);
		return;
	}
	n->appeared = now_ms();
	n->expires = n->timeout ? n->appeared + n->timeout : 0;
	n->y = n->y_from = n->y_to = -1; /* placed by the next layout */
	wl_list_insert(&notify.shown, &n->link);

	/* Too many: the oldest makes room */
	if (count_shown() > MAX_SHOWN) {
		struct notification *it;
		wl_list_for_each_reverse(it, &notify.shown, link) {
			if (!it->closing && it->urgency < 2) {
				notification_close(it, CLOSE_EXPIRED);
				break;
			}
		}
	}
	timers_update();
	notify_redraw();
}

void notification_close(struct notification *n, enum close_reason reason) {
	if (n->closing)
		return;
	n->closing = true;
	n->close_start = now_ms();
	n->close_reason = reason;
	n->expires = 0;
	if (notify.hovered == n)
		notify.hovered = NULL;
	timers_update();
	notify_redraw();
}

/* The fade is over: tell the app, and keep it for restore */
static void finish_close(struct notification *n) {
	wl_list_remove(&n->link);
	dbus_closed(n->id, n->close_reason);
	history_add(n);
}

static struct notification *history_find(uint32_t id) {
	struct notification *n;
	wl_list_for_each(n, &notify.history, link)
		if (!id || n->id == id)
			return n;
	return NULL;
}

void notification_restore(uint32_t id) {
	struct notification *n = history_find(id);
	if (!n)
		return;
	wl_list_remove(&n->link);
	notify.history_len--;
	dbus_history_changed();
	n->closing = false;
	/* Shown even in do-not-disturb: you asked for it */
	n->appeared = now_ms();
	n->expires = n->timeout ? n->appeared + n->timeout : 0;
	n->y = n->y_from = n->y_to = -1;
	wl_list_insert(&notify.shown, &n->link);
	timers_update();
	notify_redraw();
}

bool notification_forget(uint32_t id) {
	struct notification *n, *tmp;
	bool any = false;
	wl_list_for_each_safe(n, tmp, &notify.history, link) {
		if (id && n->id != id)
			continue;
		wl_list_remove(&n->link);
		notification_free(n);
		notify.history_len--;
		any = true;
	}
	if (any)
		dbus_history_changed();
	return any;
}

void notifications_dismiss_all(void) {
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link)
		notification_close(n, CLOSE_DISMISSED);
}

void notifications_expire(void) {
	uint64_t now = now_ms();
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link)
		if (!n->closing && n->expires && now >= n->expires)
			notification_close(n, CLOSE_EXPIRED);
}

void notify_set_dnd(bool dnd) {
	if (notify.dnd == dnd)
		return;
	notify.dnd = dnd;
	/* Going quiet clears the screen of all but critical ones */
	if (notify_quiet()) {
		struct notification *n;
		wl_list_for_each(n, &notify.shown, link)
			if (n->urgency < 2)
				notification_close(n, CLOSE_EXPIRED);
	}
	dbus_dnd_changed();
}

/* ---- layout ---- */

static PangoLayout *text_layout(cairo_t *cr, PangoFontDescription *font, const char *text,
		bool markup, int width, int lines) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, font);
	pango_layout_set_width(l, width * PANGO_SCALE);
	pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
	pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	pango_layout_set_height(l, -lines);
	if (markup)
		pango_layout_set_markup(l, text, -1);
	else
		pango_layout_set_text(l, text, -1);
	return l;
}

static int layout_height(PangoLayout *l) {
	int h;
	pango_layout_get_pixel_size(l, NULL, &h);
	return h;
}

/* Where everything inside a popup goes; draws it too if `draw` */
static int popup_content(cairo_t *cr, struct notification *n, bool draw) {
	fonts();
	int text_x = PAD + (n->icon ? ICON_SIZE + ICON_GAP : 0);
	int text_w = POPUP_WIDTH - text_x - PAD;
	struct theme *th = &notify.theme;

	PangoLayout *app = text_layout(cr, app_font, n->app && *n->app ? n->app : "", false, text_w, 1);
	PangoLayout *summary = text_layout(cr, summary_font, n->summary ? n->summary : "", false,
		text_w, SUMMARY_LINES);
	PangoLayout *body = n->body && *n->body ?
		text_layout(cr, body_font, n->body, true, text_w, BODY_LINES) : NULL;

	int y = PAD;
	int app_h = n->app && *n->app ? layout_height(app) : 0;
	if (draw && app_h) {
		theme_set_color(cr, th->muted);
		cairo_move_to(cr, text_x, y);
		pango_cairo_show_layout(cr, app);
	}
	y += app_h;
	if (draw) {
		theme_set_color(cr, th->text);
		cairo_move_to(cr, text_x, y);
		pango_cairo_show_layout(cr, summary);
	}
	y += layout_height(summary);
	if (body) {
		y += 2;
		if (draw) {
			theme_set_color(cr, th->text);
			cairo_move_to(cr, text_x, y);
			pango_cairo_show_layout(cr, body);
		}
		y += layout_height(body);
	}
	int content_bottom = PAD + (n->icon && ICON_SIZE > y - PAD ? ICON_SIZE : y - PAD);

	if (draw && n->icon) {
		int size = cairo_image_surface_get_width(n->icon);
		cairo_save(cr);
		cairo_translate(cr, PAD, PAD);
		cairo_scale(cr, (double)ICON_SIZE / size, (double)ICON_SIZE / size);
		cairo_set_source_surface(cr, n->icon, 0, 0);
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
		cairo_paint(cr);
		cairo_restore(cr);
	}

	/* Buttons share the row by their labels' width */
	int bottom = content_bottom;
	if (n->nactions) {
		int by = content_bottom + 10, bx = text_x;
		int room = POPUP_WIDTH - text_x - PAD - BUTTON_GAP * (n->nactions - 1);
		int want[MAX_ACTIONS], total = 0;
		PangoLayout *labels[MAX_ACTIONS];
		for (int i = 0; i < n->nactions; i++) {
			labels[i] = text_layout(cr, body_font, n->actions[i].label, false, room, 1);
			int w;
			pango_layout_get_pixel_size(labels[i], &w, NULL);
			want[i] = w + 20;
			total += want[i];
		}
		for (int i = 0; i < n->nactions; i++) {
			struct action *a = &n->actions[i];
			a->width = total > room ? want[i] * room / total : want[i];
			a->x = bx;
			a->y = by;
			a->height = BUTTON_HEIGHT;
			bx += a->width + BUTTON_GAP;
			if (draw) {
				bool hover = notify.hovered == n && notify.pointer_inside &&
					notify.pointer_x >= a->x && notify.pointer_x < a->x + a->width &&
					notify.pointer_y - n->y >= a->y && notify.pointer_y - n->y < a->y + a->height;
				theme_set_color(cr, hover ? th->accent : th->surface);
				cairo_rectangle(cr, a->x, a->y, a->width, a->height);
				cairo_fill(cr);
				int lw, lh;
				pango_layout_set_width(labels[i], (a->width - 12) * PANGO_SCALE);
				pango_layout_get_pixel_size(labels[i], &lw, &lh);
				theme_set_color(cr, hover ? th->bg : th->text);
				cairo_move_to(cr, a->x + (a->width - lw) / 2.0, a->y + (a->height - lh) / 2.0);
				pango_cairo_show_layout(cr, labels[i]);
			}
			g_object_unref(labels[i]);
		}
		bottom = by + BUTTON_HEIGHT;
	}

	g_object_unref(app);
	g_object_unref(summary);
	if (body)
		g_object_unref(body);
	return bottom + PAD;
}

static cairo_t *scratch(void) {
	static cairo_t *cr;
	if (!cr) {
		cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
		cr = cairo_create(s);
		cairo_surface_destroy(s);
	}
	return cr;
}

/* Heights, glides and finished fades; returns how tall the surface must be */
void popups_layout(int *total_height) {
	uint64_t now = now_ms();
	int y = 0, total = 0;
	struct notification *n, *tmp;
	wl_list_for_each_safe(n, tmp, &notify.shown, link) {
		if (n->closing && now - n->close_start >= CLOSE_MS) {
			finish_close(n);
			continue;
		}
		n->height = popup_content(scratch(), n, false);
		/* A closing one keeps its place while it fades */
		int target = y;
		if (n->y_to != target) {
			if (n->y < 0) {
				n->y = n->y_from = target; /* new: no glide, it slides in */
			} else {
				n->y_from = n->y;
				n->y_start = now;
			}
			n->y_to = target;
		}
		float p = n->y_start ? (now - n->y_start) / (float)GLIDE_MS : 1;
		n->y = p >= 1 ? n->y_to : n->y_from + (n->y_to - n->y_from) * ease_out(p);
		if (!n->closing)
			y += n->height + SPACING;
		int bottom = (int)n->y + n->height;
		if (bottom > total)
			total = bottom;
	}
	*total_height = total;
}

bool popups_animating(void) {
	uint64_t now = now_ms();
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link) {
		if (n->closing || now - n->appeared < APPEAR_MS ||
				(n->y_start && now - n->y_start < GLIDE_MS))
			return true;
	}
	return false;
}

void popups_draw(cairo_t *cr) {
	uint64_t now = now_ms();
	struct theme *th = &notify.theme;
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	struct notification *n;
	wl_list_for_each(n, &notify.shown, link) {
		double alpha = 1, dx = 0;
		float pa = (now - n->appeared) / (float)APPEAR_MS;
		if (pa < 1) {
			float e = ease_out(pa);
			dx = (1 - e) * (POPUP_WIDTH + MARGIN);
			alpha = e;
		}
		if (n->closing)
			alpha *= 1 - (now - n->close_start) / (double)CLOSE_MS;
		if (alpha <= 0)
			continue;

		cairo_save(cr);
		cairo_translate(cr, dx, n->y);
		cairo_push_group(cr);
		theme_set_color(cr, th->bg);
		cairo_paint(cr);
		/* Square, with a border: accent under the pointer, urgent if critical */
		struct color edge = notify.hovered == n ? th->accent :
			n->urgency == 2 ? th->urgent : th->border;
		theme_set_color(cr, edge);
		cairo_set_line_width(cr, n->urgency == 2 ? 2 : 1);
		double inset = n->urgency == 2 ? 1 : 0.5;
		cairo_rectangle(cr, inset, inset, POPUP_WIDTH - 2 * inset, n->height - 2 * inset);
		cairo_stroke(cr);
		popup_content(cr, n, true);
		cairo_pop_group_to_source(cr);
		cairo_rectangle(cr, 0, 0, POPUP_WIDTH, n->height);
		cairo_clip(cr);
		cairo_paint_with_alpha(cr, alpha);
		cairo_restore(cr);
	}
}

/* ---- input ---- */

struct notification *popup_at(double x, double y) {
	if (x < 0 || x >= POPUP_WIDTH)
		return NULL;
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link)
		if (!n->closing && y >= n->y && y < n->y + n->height)
			return n;
	return NULL;
}

/* Leaving a fullscreen game: one quiet popup for what came meanwhile,
 * instead of all of them at once. Clicking it brings them back. */
void notify_fullscreen_ended(void) {
	if (!notify.nmissed || notify.dnd)
		return;
	/* The apps they came from, three at most */
	char apps[160] = "";
	int named = 0;
	for (int i = notify.nmissed - 1; i >= 0 && named < 4; i--) {
		struct notification *m = history_find(notify.missed[i]);
		if (!m || !m->app || !*m->app || strstr(apps, m->app))
			continue;
		if (named == 3) {
			strncat(apps, ", and more", sizeof(apps) - strlen(apps) - 1);
			break;
		}
		if (named++)
			strncat(apps, ", ", sizeof(apps) - strlen(apps) - 1);
		strncat(apps, m->app, sizeof(apps) - strlen(apps) - 1);
	}
	struct notification *n = calloc(1, sizeof(*n));
	if (!n)
		return;
	if (++notify.next_id == 0)
		++notify.next_id;
	n->id = notify.next_id;
	n->app = strdup("blissnotify");
	char summary[64];
	snprintf(summary, sizeof(summary), notify.nmissed == 1 ?
		"%d notification while you were away" : "%d notifications while you were away",
		notify.nmissed);
	n->summary = strdup(summary);
	char *body = g_markup_escape_text(apps, -1);
	n->body = strdup(body);
	g_free(body);
	n->received = time(NULL);
	n->urgency = 1;
	n->transient = true;
	n->summary_popup = true;
	n->has_default = true;
	n->timeout = 10000;
	notification_show(n);
}

void popup_click(struct notification *n, double x, double y, uint32_t button) {
	enum { LEFT = 0x110, RIGHT = 0x111, MIDDLE = 0x112 };
	if (button == MIDDLE) {
		notifications_dismiss_all();
		return;
	}
	if (button == RIGHT) {
		notification_close(n, CLOSE_DISMISSED);
		return;
	}
	/* The summary: up come the ones it stood for */
	if (n->summary_popup) {
		notification_close(n, CLOSE_DISMISSED);
		for (int i = 0; i < notify.nmissed; i++)
			notification_restore(notify.missed[i]);
		notify.nmissed = 0;
		return;
	}
	double ry = y - n->y;
	for (int i = 0; i < n->nactions; i++) {
		struct action *a = &n->actions[i];
		if (x >= a->x && x < a->x + a->width && ry >= a->y && ry < a->y + a->height) {
			request_activation(n, a->key);
			if (!n->resident)
				notification_close(n, CLOSE_DISMISSED);
			return;
		}
	}
	/* Anywhere else: the default action if there is one, then it goes */
	if (n->has_default)
		request_activation(n, "default");
	if (!n->has_default || !n->resident)
		notification_close(n, CLOSE_DISMISSED);
}

/* Only the popups take the pointer; the gaps between let clicks through */
void popups_input_region(struct wl_region *region) {
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link)
		if (!n->closing)
			wl_region_add(region, 0, (int)n->y, POPUP_WIDTH, n->height);
}
