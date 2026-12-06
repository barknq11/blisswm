/*
 * Alt+Tab: hold Alt and press Tab to step through every window on every
 * workspace, most recently used first; let go of Alt and the picked one gets
 * focus, its workspace coming along if it's on another.
 * Shift+Tab (`switcher prev`) or ` steps back, Escape cancels, arrows and
 * Return work too, and so do the mouse wheel and a click on a picture.
 *
 * A quick Alt+Tab, released before the panel would appear, just swaps to the
 * previous window with nothing drawn. Held longer, a row of live pictures
 * shows up in the middle of the screen, the picked one framed in the accent.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "blisswm.h"

#define SHOW_DELAY_MS 120 /* a quick tap never draws anything */
#define REFRESH_MS 100    /* pictures follow videos */
#define MAX_WINDOWS 32
#define THUMB_H 150       /* picture height, shrunk if the row won't fit */
#define THUMB_MAX_W 260
#define GAP 14
#define PAD 18

static struct {
	bool open;
	struct bliss_output *output;
	uint32_t hold_mods; /* let go of these to switch */
	struct bliss_toplevel *windows[MAX_WINDOWS];
	int count, selected;
	bool shown; /* the panel is drawn */
	struct wlr_box slots[MAX_WINDOWS]; /* where each picture is, for clicks */
	double scroll; /* wheel travel not yet turned into steps */
	struct wlr_scene_tree *tree;
	struct wl_event_source *timer;
} sw;

static void color(float out[4], const float in[4]) {
	for (int i = 0; i < 3; i++)
		out[i] = in[i] * in[3];
	out[3] = in[3];
}

static void rect(struct wlr_scene_tree *parent, int x, int y, int w, int h, const float c[4]) {
	float col[4];
	color(col, c);
	struct wlr_scene_rect *r = wlr_scene_rect_create(parent, w > 0 ? w : 1, h > 0 ? h : 1, col);
	wlr_scene_node_set_position(&r->node, x, y);
}

static void frame(struct wlr_scene_tree *parent, struct wlr_box b, int width, const float c[4]) {
	rect(parent, b.x - width, b.y - width, b.width + 2 * width, width, c);
	rect(parent, b.x - width, b.y + b.height, b.width + 2 * width, width, c);
	rect(parent, b.x - width, b.y, width, b.height, c);
	rect(parent, b.x + b.width, b.y, width, b.height, c);
}

static struct wlr_box window_box(struct bliss_toplevel *t) {
	return t->fullscreen && t->output ? t->output->box : t->geom;
}

static void draw(void) {
	if (sw.tree)
		wlr_scene_node_destroy(&sw.tree->node);
	sw.tree = NULL;
	if (!sw.shown || !sw.open)
		return;
	struct bliss_output *o = sw.output;

	/* Rows of pictures, each as wide as its window's shape at height h,
	 * wrapped to fit the screen; smaller pictures if they still don't */
	int max_row = o->box.width * 85 / 100 - 2 * PAD;
	int max_h = o->box.height * 85 / 100 - 2 * PAD;
	int widths[MAX_WINDOWS], row_of[MAX_WINDOWS], row_w[MAX_WINDOWS];
	int h = THUMB_H, rows = 0, panel_w = 0;
	for (;;) {
		rows = 1;
		row_w[0] = 0;
		for (int i = 0; i < sw.count; i++) {
			struct wlr_box g = window_box(sw.windows[i]);
			int w = g.height > 0 ? g.width * h / g.height : h;
			int lo = h / 2, hi = THUMB_MAX_W * h / THUMB_H;
			widths[i] = w < lo ? lo : w > hi ? hi : w;
			int need = (row_w[rows - 1] ? GAP : 0) + widths[i];
			if (row_w[rows - 1] && row_w[rows - 1] + need > max_row)
				row_w[rows++] = 0, need = widths[i];
			row_w[rows - 1] += need;
			row_of[i] = rows - 1;
		}
		if (rows * h + (rows - 1) * GAP <= max_h || h <= 40)
			break;
		h = h * 85 / 100;
	}
	for (int r = 0; r < rows; r++)
		if (row_w[r] > panel_w)
			panel_w = row_w[r];

	struct wlr_box panel = {
		.width = panel_w + 2 * PAD,
		.height = rows * h + (rows - 1) * GAP + 2 * PAD,
	};
	panel.x = o->box.x + (o->box.width - panel.width) / 2;
	panel.y = o->box.y + (o->box.height - panel.height) / 2;

	sw.tree = wlr_scene_tree_create(server.layers[LAYER_OVERVIEW]);
	rect(sw.tree, panel.x, panel.y, panel.width, panel.height, config.theme.bg);
	frame(sw.tree, (struct wlr_box){panel.x + 1, panel.y + 1, panel.width - 2, panel.height - 2},
		1, config.theme.border);

	int x = 0;
	for (int i = 0; i < sw.count; i++) {
		struct bliss_toplevel *t = sw.windows[i];
		struct wlr_box g = window_box(t);
		int r = row_of[i], w = widths[i];
		if (i == 0 || row_of[i - 1] != r)
			x = panel.x + PAD + (panel_w - row_w[r]) / 2; /* each row centred */
		/* Fit the window's picture inside its slot, centred */
		double scale = g.width > 0 && g.height > 0 ?
			(w / (double)g.width < h / (double)g.height ? w / (double)g.width : h / (double)g.height) : 1;
		int pw = g.width * scale, ph = g.height * scale;
		struct wlr_box slot = {x, panel.y + PAD + r * (h + GAP), w, h};
		sw.slots[i] = slot;
		rect(sw.tree, slot.x, slot.y, slot.width, slot.height, config.theme.surface);
		struct wlr_scene_tree *pic = wlr_scene_tree_create(sw.tree);
		wlr_scene_node_set_position(&pic->node, slot.x + (w - pw) / 2, slot.y + (h - ph) / 2);
		anim_snapshot(t, scale, pic);
		if (i == sw.selected)
			frame(sw.tree, slot, 3, config.theme.accent);
		x += w + GAP;
	}
	wlr_output_schedule_frame(o->wlr_output);
}

static int tick(void *data) {
	if (!sw.open)
		return 0;
	sw.shown = true;
	draw();
	wl_event_source_timer_update(sw.timer, REFRESH_MS);
	return 0;
}

bool switcher_active(void) {
	return sw.open;
}

/* Focus a window, going to its workspace first if it's on another one */
static void go_to(struct bliss_toplevel *t) {
	struct bliss_output *o = t->output;
	if (!t->mapped || !o || t->workspace < 0)
		return;
	if (o->workspace != t->workspace) {
		int from = o->workspace;
		o->prev_workspace = from;
		o->workspace = t->workspace;
		arrange(o);
		anim_workspace(o, from, t->workspace);
		ipc_event_workspace(o);
	}
	focus(t);
}

static void close_switcher(bool commit) {
	if (!sw.open)
		return;
	struct bliss_toplevel *pick = commit && sw.count ? sw.windows[sw.selected] : NULL;
	sw.open = false;
	draw();
	if (sw.timer)
		wl_event_source_remove(sw.timer);
	if (sw.output)
		wlr_output_schedule_frame(sw.output->wlr_output);
	memset(&sw, 0, sizeof(sw));
	if (pick)
		go_to(pick);
}

static uint32_t held_mods(void) {
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server.seat);
	return kb ? wlr_keyboard_get_modifiers(kb) : 0;
}

/* Every window on every workspace, most recently used first; not a
 * drop-down that's slid away */
static void collect(void) {
	sw.count = 0;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.focus_stack, focus_link) {
		if (sw.count == MAX_WINDOWS)
			break;
		if (t->mapped && !t->unmanaged && t->output && t->workspace >= 0)
			sw.windows[sw.count++] = t;
	}
}

/* `switcher next|prev`: open, or step */
void switcher_step(int dir) {
	if (server.locked || overview_active())
		return;
	if (!sw.open) {
		struct bliss_output *o = output_focused();
		if (!o)
			return;
		memset(&sw, 0, sizeof(sw));
		sw.output = o;
		collect();
		if (sw.count < 2)
			return;
		/* The most recent is the one you're in: start on the one before */
		sw.selected = dir > 0 ? 1 : sw.count - 1;
		sw.hold_mods = held_mods() & ~WLR_MODIFIER_SHIFT;
		if (!sw.hold_mods) {
			/* Run from a script, nothing held: just switch */
			go_to(sw.windows[sw.selected]);
			return;
		}
		sw.open = true;
		sw.timer = wl_event_loop_add_timer(server.event_loop, tick, NULL);
		wl_event_source_timer_update(sw.timer, SHOW_DELAY_MS);
		return;
	}
	sw.selected = (sw.selected + dir + sw.count) % sw.count;
	draw();
}

/* Letting go of what was held when it opened picks the window */
void switcher_modifiers(uint32_t mods) {
	if (sw.open && !(mods & sw.hold_mods))
		close_switcher(true);
}

/* While it's open: Escape cancels, arrows step, Return picks */
bool switcher_key(xkb_keysym_t sym) {
	if (!sw.open)
		return false;
	switch (sym) {
	case XKB_KEY_Escape:
		close_switcher(false);
		return true;
	case XKB_KEY_Left:
	case XKB_KEY_Up:
	case XKB_KEY_grave: /* back, for keymaps where Alt+Shift switches layout */
		switcher_step(-1);
		return true;
	case XKB_KEY_Right:
	case XKB_KEY_Down:
		switcher_step(1);
		return true;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		close_switcher(true);
		return true;
	default:
		return false;
	}
}

/* A window closed mid-switch: drop it from the row */
void switcher_window_gone(struct bliss_toplevel *t) {
	if (!sw.open)
		return;
	for (int i = 0; i < sw.count; i++) {
		if (sw.windows[i] != t)
			continue;
		memmove(&sw.windows[i], &sw.windows[i + 1], (sw.count - i - 1) * sizeof(sw.windows[0]));
		sw.count--;
		if (sw.selected > i || sw.selected >= sw.count)
			sw.selected = sw.selected > 0 ? sw.selected - 1 : 0;
		break;
	}
	if (sw.count == 0)
		close_switcher(false);
	else
		draw();
}

/* The wheel steps too: down for the next window, up for the one before */
void switcher_scroll(double delta) {
	if (!sw.open)
		return;
	/* A wheel notch is 15; touchpads send many small steps */
	if ((delta > 0) != (sw.scroll > 0))
		sw.scroll = 0;
	sw.scroll += delta;
	while (sw.open && (sw.scroll >= 15 || sw.scroll <= -15)) {
		int dir = sw.scroll > 0 ? 1 : -1;
		sw.scroll -= dir * 15;
		switcher_step(dir);
	}
}

/* A click on a picture picks that window; anywhere else, nothing */
void switcher_click(double x, double y) {
	if (!sw.open || !sw.shown)
		return;
	for (int i = 0; i < sw.count; i++) {
		if (wlr_box_contains_point(&sw.slots[i], x, y)) {
			sw.selected = i;
			close_switcher(true);
			return;
		}
	}
}

void switcher_finish(void) {
	close_switcher(false);
}
