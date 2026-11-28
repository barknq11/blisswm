#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/types/wlr_layer_shell_v1.h>

#include "blisswm.h"

/* The overview: every workspace with windows on it (and the current one,
 * and a free one to drag windows into) as a grid of scaled-down pictures.
 *
 * Pictures are snapshots of each window's last frame, since the scene
 * can't scale live surfaces; they're taken again every REFRESH_MS, which
 * keeps videos moving. Clicking a workspace or a window goes there,
 * dragging a window onto another workspace moves it. Keys: arrows and
 * Enter pick, 1-9 and 0 jump, Escape closes. */

#define REFRESH_MS 100
#define FADE_MS 140
#define PAD 48          /* around the grid */
#define GAP 24          /* between cells */
#define DRAG_START 6    /* pixels before a press becomes a drag */

struct cell {
	int ws;
	struct wlr_box box;
};

struct thumb {
	struct bliss_toplevel *t;
	struct wlr_box box;
	struct wlr_scene_tree *tree;
};

static struct {
	bool open;
	struct bliss_output *output;
	struct wlr_scene_tree *tree;
	struct wl_event_source *timer;
	uint32_t opened; /* ms */
	float alpha;

	struct cell cells[NUM_WORKSPACES];
	int ncells, cols;
	int selected; /* cell index */

	struct thumb thumbs[128];
	int nthumbs;

	/* A press on a window, and whether it has become a drag */
	struct bliss_toplevel *pressed;
	double press_x, press_y, grab_dx, grab_dy;
	bool dragging;
	struct wlr_scene_tree *drag_tree;
} ov;

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool overview_active(void) {
	return ov.open;
}

static bool has_windows(struct bliss_output *o, int ws) {
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->mapped && !t->unmanaged && t->output == o && t->workspace == ws)
			return true;
	return false;
}

/* Which workspaces get a cell, and where the cells go */
static void place_cells(void) {
	struct bliss_output *o = ov.output;
	ov.ncells = 0;
	bool free_added = false;
	for (int ws = 0; ws < NUM_WORKSPACES; ws++) {
		bool used = has_windows(o, ws) || ws == o->workspace;
		/* One free workspace, to drag windows into */
		if (!used && !free_added) {
			free_added = true;
			used = true;
		}
		if (used)
			ov.cells[ov.ncells++].ws = ws;
	}

	int n = ov.ncells;
	int cols = (int)ceil(sqrt(n));
	int rows = (n + cols - 1) / cols;
	ov.cols = cols;
	struct wlr_box a = o->box;
	double aspect = (double)a.height / a.width;
	double w = (a.width - 2 * PAD - (cols - 1) * GAP) / (double)cols;
	double h = w * aspect;
	double max_h = (a.height - 2 * PAD - (rows - 1) * GAP) / (double)rows;
	if (h > max_h) {
		h = max_h;
		w = h / aspect;
	}
	double grid_w = cols * w + (cols - 1) * GAP, grid_h = rows * h + (rows - 1) * GAP;
	double x0 = a.x + (a.width - grid_w) / 2, y0 = a.y + (a.height - grid_h) / 2;
	for (int i = 0; i < n; i++) {
		int r = i / cols, c = i % cols;
		/* Centre a short last row */
		int in_row = r == rows - 1 ? n - r * cols : cols;
		double row_x = x0 + (cols - in_row) * (w + GAP) / 2;
		ov.cells[i].box = (struct wlr_box){
			(int)(row_x + c * (w + GAP)), (int)(y0 + r * (h + GAP)), (int)w, (int)h,
		};
	}
	if (ov.selected >= n)
		ov.selected = n - 1;
}

/* Premultiplied, faded */
static void color(float out[4], const float in[4], float alpha) {
	for (int i = 0; i < 4; i++)
		out[i] = in[i] * in[3] * alpha;
	out[3] = in[3] * alpha;
}

static void rect(struct wlr_scene_tree *parent, int x, int y, int w, int h, const float c[4]) {
	float col[4];
	color(col, c, ov.alpha);
	struct wlr_scene_rect *r = wlr_scene_rect_create(parent, w > 0 ? w : 1, h > 0 ? h : 1, col);
	wlr_scene_node_set_position(&r->node, x, y);
}

static void frame(struct wlr_scene_tree *parent, struct wlr_box b, int width, const float c[4]) {
	rect(parent, b.x - width, b.y - width, b.width + 2 * width, width, c);
	rect(parent, b.x - width, b.y + b.height, b.width + 2 * width, width, c);
	rect(parent, b.x - width, b.y, width, b.height, c);
	rect(parent, b.x + b.width, b.y, width, b.height, c);
}

static void set_alpha(struct wlr_scene_buffer *b, int sx, int sy, void *data) {
	wlr_scene_buffer_set_opacity(b, *(float *)data);
}

/* The wallpaper, scaled into a cell */
static void draw_background(struct wlr_scene_tree *cell, double scale) {
	struct bliss_layer *l;
	wl_list_for_each(l, &ov.output->layers, link) {
		if (!l->mapped || l->surface->current.layer != ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND)
			continue;
		struct wlr_scene_tree *t = wlr_scene_tree_create(cell);
		wlr_scene_node_set_position(&t->node,
			(l->scene->tree->node.x - ov.output->box.x) * scale,
			(l->scene->tree->node.y - ov.output->box.y) * scale);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &l->scene->tree->children, link)
			if (child->type == WLR_SCENE_NODE_TREE || child->type == WLR_SCENE_NODE_BUFFER)
				anim_snapshot_node(child, scale, t);
	}
}

/* A window's picture at (x, y) in parent */
static struct wlr_scene_tree *draw_picture(struct wlr_scene_tree *parent,
		struct bliss_toplevel *t, int x, int y, int w, int h, double scale) {
	struct wlr_scene_tree *tree = wlr_scene_tree_create(parent);
	wlr_scene_node_set_position(&tree->node, x, y);
	rect(tree, 0, 0, w, h, config.background);
	anim_snapshot(t, scale, tree);
	wlr_scene_node_for_each_buffer(&tree->node, set_alpha, &ov.alpha);
	frame(tree, (struct wlr_box){0, 0, w, h}, 1, config.border_inactive);
	return tree;
}

static void draw_window(struct wlr_scene_tree *parent, struct bliss_toplevel *t,
		struct cell *c, double scale) {
	struct bliss_output *o = ov.output;
	struct wlr_box g = t->fullscreen ? o->box : t->geom;
	if (g.width <= 0 || g.height <= 0 || ov.nthumbs == (int)(sizeof(ov.thumbs) / sizeof(ov.thumbs[0])))
		return;
	struct wlr_box b = {
		c->box.x + (int)((g.x - o->box.x) * scale),
		c->box.y + (int)((g.y - o->box.y) * scale),
		(int)(g.width * scale), (int)(g.height * scale),
	};
	struct wlr_scene_tree *tree = draw_picture(parent, t, b.x, b.y, b.width, b.height, scale);
	ov.thumbs[ov.nthumbs++] = (struct thumb){t, b, tree};
}

/* Draw it all again from scratch: cheap, since the snapshots share the
 * windows' buffers and textures */
static void rebuild(void) {
	if (ov.tree)
		wlr_scene_node_destroy(&ov.tree->node);
	ov.nthumbs = 0;
	place_cells();

	struct bliss_output *o = ov.output;
	ov.tree = wlr_scene_tree_create(server.layers[LAYER_OVERVIEW]);
	rect(ov.tree, o->box.x, o->box.y, o->box.width, o->box.height, config.theme.bg);

	for (int i = 0; i < ov.ncells; i++) {
		struct cell *c = &ov.cells[i];
		double scale = (double)c->box.width / o->box.width;
		/* Selected: accent; the one you're on: a quieter mark */
		const float *edge = i == ov.selected ? config.theme.accent :
			c->ws == o->workspace ? config.theme.muted : config.theme.border;
		frame(ov.tree, c->box, 2, edge);
		rect(ov.tree, c->box.x, c->box.y, c->box.width, c->box.height, config.background);
		struct wlr_scene_tree *bg = wlr_scene_tree_create(ov.tree);
		wlr_scene_node_set_position(&bg->node, c->box.x, c->box.y);
		draw_background(bg, scale);
		wlr_scene_node_for_each_buffer(&bg->node, set_alpha, &ov.alpha);

		/* Bottom to top, as they're stacked on screen */
		enum layer order[] = {LAYER_TILE, LAYER_FLOAT, LAYER_FULLSCREEN};
		for (size_t l = 0; l < LENGTH(order); l++) {
			struct wlr_scene_node *node;
			wl_list_for_each(node, &server.layers[order[l]]->children, link) {
				struct bliss_toplevel *t = node->data;
				if (!t || t->kind != KIND_TOPLEVEL || !t->mapped || t->unmanaged ||
						t->output != o || t->workspace != c->ws)
					continue;
				if (ov.dragging && t == ov.pressed)
					continue; /* drawn under the pointer instead */
				draw_window(ov.tree, t, c, scale);
			}
		}
	}
	/* The picture being dragged stays on top of the redrawn grid */
	if (ov.drag_tree)
		wlr_scene_node_raise_to_top(&ov.drag_tree->node);
}

static void drop_drag_tree(void) {
	if (ov.drag_tree)
		wlr_scene_node_destroy(&ov.drag_tree->node);
	ov.drag_tree = NULL;
}

static int refresh(void *data) {
	if (!ov.open)
		return 0;
	rebuild();
	wl_event_source_timer_update(ov.timer, REFRESH_MS);
	return 0;
}

static void open_overview(void) {
	struct bliss_output *o = output_focused();
	if (!o || server.locked)
		return;
	memset(&ov, 0, sizeof(ov));
	ov.open = true;
	ov.output = o;
	ov.opened = now_ms();
	/* Start on the workspace you're on */
	place_cells();
	for (int i = 0; i < ov.ncells; i++)
		if (ov.cells[i].ws == o->workspace)
			ov.selected = i;
	rebuild();
	ov.timer = wl_event_loop_add_timer(wl_display_get_event_loop(server.display), refresh, NULL);
	wl_event_source_timer_update(ov.timer, REFRESH_MS);
	/* Nobody else gets the pointer while it's up */
	wlr_seat_pointer_clear_focus(server.seat);
	wlr_cursor_set_xcursor(server.cursor, server.cursor_mgr, "default");
	wlr_output_schedule_frame(o->wlr_output);
}

void overview_close(void) {
	if (!ov.open)
		return;
	drop_drag_tree();
	if (ov.tree)
		wlr_scene_node_destroy(&ov.tree->node);
	if (ov.timer)
		wl_event_source_remove(ov.timer);
	memset(&ov, 0, sizeof(ov));
	pointer_refocus();
}

void overview_toggle(void) {
	if (ov.open)
		overview_close();
	else
		open_overview();
}

/* Fade in, a frame at a time */
void overview_tick(void) {
	if (!ov.open || ov.alpha >= 1)
		return;
	float p = (now_ms() - ov.opened) / (float)FADE_MS;
	ov.alpha = !config.animations || p >= 1 ? 1 : p;
	rebuild();
	wlr_output_schedule_frame(ov.output->wlr_output);
}

/* Close, then go to a workspace (and a window on it) */
static void go(int ws, struct bliss_toplevel *t) {
	overview_close();
	char cmd[32];
	snprintf(cmd, sizeof(cmd), "workspace %d", ws + 1);
	command_run(cmd, NULL);
	if (t && toplevel_visible(t))
		focus(t);
}

static int cell_at(double x, double y) {
	for (int i = 0; i < ov.ncells; i++) {
		struct wlr_box b = ov.cells[i].box;
		/* The frame and the gap around it count, so near misses land */
		b.x -= GAP / 2;
		b.y -= GAP / 2;
		b.width += GAP;
		b.height += GAP;
		if (wlr_box_contains_point(&b, x, y))
			return i;
	}
	return -1;
}

static struct thumb *thumb_at(double x, double y) {
	for (int i = ov.nthumbs - 1; i >= 0; i--)
		if (wlr_box_contains_point(&ov.thumbs[i].box, x, y))
			return &ov.thumbs[i];
	return NULL;
}

void overview_motion(double x, double y) {
	if (ov.pressed && !ov.dragging &&
			fabs(x - ov.press_x) + fabs(y - ov.press_y) > DRAG_START) {
		/* Lift the window's picture out to follow the pointer, in a tree
		 * of its own so the grid can redraw underneath */
		for (int i = 0; i < ov.nthumbs; i++) {
			struct thumb *th = &ov.thumbs[i];
			if (th->t != ov.pressed)
				continue;
			ov.dragging = true;
			double scale = (double)th->box.width /
				(th->t->fullscreen ? ov.output->box.width : th->t->geom.width);
			ov.drag_tree = draw_picture(server.layers[LAYER_OVERVIEW], th->t,
				th->box.x, th->box.y, th->box.width, th->box.height, scale);
			rebuild(); /* without it in its cell */
			break;
		}
	}
	if (ov.dragging && ov.drag_tree)
		wlr_scene_node_set_position(&ov.drag_tree->node, x - ov.grab_dx, y - ov.grab_dy);

	/* Light up the workspace under the pointer: where a click goes, or
	 * where a dragged window will land */
	int c = cell_at(x, y);
	if (c >= 0 && c != ov.selected) {
		ov.selected = c;
		rebuild();
	}
}

void overview_button(uint32_t button, bool pressed) {
	double x = server.cursor->x, y = server.cursor->y;
	if (button != 0x110) { /* BTN_LEFT */
		if (!pressed && button == 0x111) /* BTN_RIGHT closes */
			overview_close();
		return;
	}
	if (pressed) {
		struct thumb *th = thumb_at(x, y);
		ov.pressed = th ? th->t : NULL;
		ov.press_x = x;
		ov.press_y = y;
		if (th) {
			ov.grab_dx = x - th->box.x;
			ov.grab_dy = y - th->box.y;
		}
		return;
	}

	int c = cell_at(x, y);
	struct bliss_toplevel *t = ov.pressed;
	bool dragged = ov.dragging;
	ov.pressed = NULL;
	ov.dragging = false;
	drop_drag_tree();
	if (dragged) {
		/* Dropped on a workspace: the window moves there, and we stay */
		if (c >= 0 && t && ov.cells[c].ws != t->workspace) {
			struct bliss_output *o = ov.output;
			t->workspace = ov.cells[c].ws;
			ipc_event_window("window_move", t);
			arrange(o);
			if (!toplevel_visible(focused_toplevel()))
				focus(focus_top(o));
		}
		rebuild();
		return;
	}
	if (t)
		go(t->workspace, t);
	else if (c >= 0)
		go(ov.cells[c].ws, NULL);
	else
		overview_close(); /* clicked the empty space around the grid */
}

bool overview_key(uint32_t mods, xkb_keysym_t sym) {
	/* Mod combos stay binds, so Mod+Tab closes and Mod+1 still switches */
	if (mods & server.modkey)
		return false;
	int n = ov.ncells, cols = ov.cols, s = ov.selected;
	switch (sym) {
	case XKB_KEY_Escape:
		overview_close();
		return true;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
	case XKB_KEY_space:
		if (s >= 0 && s < n)
			go(ov.cells[s].ws, NULL);
		return true;
	case XKB_KEY_Left:
		s = s > 0 ? s - 1 : n - 1;
		break;
	case XKB_KEY_Right:
		s = s < n - 1 ? s + 1 : 0;
		break;
	case XKB_KEY_Up:
		if (s - cols >= 0)
			s -= cols;
		break;
	case XKB_KEY_Down:
		if (s + cols < n)
			s += cols;
		break;
	default:
		if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
			go(sym - XKB_KEY_1, NULL);
		} else if (sym == XKB_KEY_0) {
			go(9, NULL);
		}
		return true; /* nothing reaches the windows underneath */
	}
	if (s != ov.selected) {
		ov.selected = s;
		rebuild();
	}
	return true;
}

/* A window closed: drop the pictures that point at it */
void overview_window_gone(struct bliss_toplevel *t) {
	if (!ov.open)
		return;
	if (ov.pressed == t) {
		ov.pressed = NULL;
		ov.dragging = false;
		drop_drag_tree();
	}
	rebuild();
}

void overview_output_gone(struct bliss_output *o) {
	if (ov.open && ov.output == o)
		overview_close();
}
