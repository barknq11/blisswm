#include <stdlib.h>
#include <time.h>

#include "blisswm.h"

/* Animations. Layout decides where a window goes (geom) and tells the
 * client its new size at once; what's drawn (shown) eases there over
 * animation_ms. Only the drawing moves, so nothing waits on clients, and
 * once everything has arrived no frames are drawn at all.
 *
 * Fullscreen windows and windows under the pointer don't animate: games
 * want the screen now, and a drag should stick to the cursor. */

/* Snapshots of closed windows, fading out */
struct ghost {
	struct wl_list link;
	struct wlr_scene_tree *tree;
	uint32_t start;
};

static struct wl_list ghosts = {&ghosts, &ghosts};

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void schedule_frames(void) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		wlr_output_schedule_frame(o->wlr_output);
}

/* Quick start, gentle landing */
static float ease_out(float p) {
	float q = 1 - p;
	return 1 - q * q * q;
}

static int lerp(int a, int b, float e) {
	return a + (int)((b - a) * e + (b > a ? 0.5f : -0.5f));
}

static struct wlr_box lerp_box(struct wlr_box a, struct wlr_box b, float e) {
	return (struct wlr_box){
		lerp(a.x, b.x, e), lerp(a.y, b.y, e),
		lerp(a.width, b.width, e), lerp(a.height, b.height, e),
	};
}

/* ---- drawing a window at a box ---- */

static void apply_alpha(struct bliss_toplevel *t, float alpha) {
	t->alpha = alpha;
	/* Times the window's own opacity. X11 windows get their surface only
	 * once they're associated. */
	toplevel_update_opacity(t);
	/* The shadow fades with it */
	effects_toplevel_update(t);
}

/* Borders, surface clip, blur and shadow, all at `box` */
void toplevel_place(struct bliss_toplevel *t, struct wlr_box box) {
	int bw = toplevel_border(t);
	if (box.width < 2 * bw + 1)
		box.width = 2 * bw + 1;
	if (box.height < 2 * bw + 1)
		box.height = 2 * bw + 1;
	t->shown = box;

	wlr_scene_node_set_position(&t->scene->node, box.x, box.y);
	wlr_scene_rect_set_size(t->border[0], box.width, bw);
	wlr_scene_rect_set_size(t->border[1], box.width, bw);
	wlr_scene_rect_set_size(t->border[2], bw, box.height - 2 * bw);
	wlr_scene_rect_set_size(t->border[3], bw, box.height - 2 * bw);
	wlr_scene_node_set_position(&t->border[0]->node, 0, 0);
	wlr_scene_node_set_position(&t->border[1]->node, 0, box.height - bw);
	wlr_scene_node_set_position(&t->border[2]->node, 0, bw);
	wlr_scene_node_set_position(&t->border[3]->node, box.width - bw, bw);

	toplevel_update_surface(t);
	effects_toplevel_update(t);
	toplevel_update_dim(t);
}

/* ---- starting animations ---- */

static bool animates(struct bliss_toplevel *t) {
	return config.animations && config.animation_ms > 0 && t->mapped &&
		!t->fullscreen && !t->unmanaged && server.grabbed != t;
}

static void start(struct bliss_toplevel *t, struct wlr_box from, struct wlr_box to,
		float alpha_from, float alpha_to) {
	t->anim.active = true;
	t->anim.from = from;
	t->anim.to = to;
	t->anim.alpha_from = alpha_from;
	t->anim.alpha_to = alpha_to;
	t->anim.start = now_ms();
	t->anim.hide_when_done = false;
	toplevel_place(t, from);
	apply_alpha(t, alpha_from);
	schedule_frames();
}

/* Layout moved it: glide from wherever it's drawn now */
void anim_move(struct bliss_toplevel *t, struct wlr_box to) {
	bool placed = t->shown.width > 0 && t->shown.height > 0;
	if (!animates(t) || !placed) {
		t->anim.active = false;
		toplevel_place(t, to);
		if (t->alpha != 1)
			apply_alpha(t, 1);
		return;
	}
	if (t->anim.active && wlr_box_equal(&t->anim.to, &to))
		return; /* already on its way there */
	if (!t->anim.active && wlr_box_equal(&t->shown, &to)) {
		toplevel_place(t, to); /* nothing moves; still refresh the clip */
		return;
	}
	start(t, t->shown, to, t->alpha, 1);
}

/* A new window grows out of the middle of its slot and fades in */
void anim_open(struct bliss_toplevel *t) {
	if (!animates(t))
		return;
	struct wlr_box to = t->geom, from = to;
	from.width = to.width * 9 / 10;
	from.height = to.height * 9 / 10;
	from.x = to.x + (to.width - from.width) / 2;
	from.y = to.y + (to.height - from.height) / 2;
	start(t, from, to, 0, 1);
}

/* A drop-down slides down from the top of its output, and back up out of
 * sight; it's on no workspace by then, so it's hidden once it's gone */
void anim_drop(struct bliss_toplevel *t, bool in) {
	if (!animates(t) || !t->output) {
		if (!in && !toplevel_visible(t))
			wlr_scene_node_set_enabled(&t->scene->node, false);
		return;
	}
	struct wlr_box above = t->geom;
	above.y = t->output->box.y - t->geom.height;
	if (in) {
		start(t, above, t->geom, 1, 1);
	} else {
		wlr_scene_node_set_enabled(&t->scene->node, true);
		start(t, t->shown, above, t->alpha, t->alpha);
		t->anim.hide_when_done = true;
	}
}

/* Workspaces slide: the old one out one side, the new one in the other */
void anim_workspace(struct bliss_output *o, int from, int to) {
	if (!config.animations || config.animation_ms <= 0 || from == to)
		return;
	int dx = (to > from ? 1 : -1) * o->box.width;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t->output != o || !t->mapped || t->unmanaged)
			continue;
		if (t->workspace == from) {
			/* Keep it on screen until it has slid off */
			struct wlr_box away = t->shown;
			away.x -= dx;
			wlr_scene_node_set_enabled(&t->scene->node, true);
			start(t, t->shown, away, t->alpha, t->alpha);
			t->anim.hide_when_done = true;
		} else if (t->workspace == to) {
			struct wlr_box in = t->geom;
			in.x += dx;
			start(t, in, t->geom, 1, 1);
		}
	}
}

/* ---- snapshots: a window's last frame as buffers of our own ---- */

static void copy_buffer(struct wlr_scene_buffer *b, int sx, int sy, float scale,
		struct wlr_scene_tree *tree) {
	if (!b->buffer)
		return;
	struct wlr_scene_buffer *copy = wlr_scene_buffer_create(tree, b->buffer);
	if (!copy)
		return;
	/* A zero destination size means the buffer's own */
	int w = b->dst_width ? b->dst_width : b->buffer->width;
	int h = b->dst_height ? b->dst_height : b->buffer->height;
	wlr_scene_node_set_position(&copy->node, sx * scale, sy * scale);
	wlr_scene_buffer_set_source_box(copy, &b->src_box);
	wlr_scene_buffer_set_dest_size(copy, w * scale > 1 ? w * scale : 1,
		h * scale > 1 ? h * scale : 1);
	wlr_scene_buffer_set_transform(copy, b->transform);
	wlr_scene_buffer_set_opacity(copy, b->opacity);
	if (scale < 1)
		wlr_scene_buffer_set_filter_mode(copy, WLR_SCALE_FILTER_BILINEAR);
}

/* Walk the tree ourselves rather than wlr_scene_node_for_each_buffer: a
 * closing window's tree is already hidden by the time we hear of it, and so
 * is any window's on another workspace. Go past that hidden top, but leave
 * out what's hidden further in (unmapped subsurfaces, popups). */
static void copy_tree(struct wlr_scene_node *node, int x, int y, int depth,
		float scale, struct wlr_scene_tree *into) {
	if (!node->enabled && depth > 1)
		return;
	x += node->x;
	y += node->y;
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		copy_buffer(wlr_scene_buffer_from_node(node), x, y, scale, into);
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_node *child;
		wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link)
			copy_tree(child, x, y, depth + 1, scale, into);
	}
}

/* The window's pixels, scaled, into `into`; its corner at into's origin */
void anim_snapshot(struct bliss_toplevel *t, float scale, struct wlr_scene_tree *into) {
	if (t->surface)
		copy_tree(&t->surface->node, 0, 0, 0, scale, into);
}

/* Any node's buffers, scaled, e.g. a wallpaper's layer surface */
void anim_snapshot_node(struct wlr_scene_node *node, float scale, struct wlr_scene_tree *into) {
	copy_tree(node, 0, 0, 0, scale, into);
}

/* ---- closing: fade a snapshot of the last frame ---- */

void anim_close(struct bliss_toplevel *t) {
	if (!config.animations || config.animation_ms <= 0 || !toplevel_visible(t) ||
			t->unmanaged || !t->surface || !t->scene->node.enabled)
		return;
	struct ghost *g = calloc(1, sizeof(*g));
	if (!g)
		return;
	g->tree = wlr_scene_tree_create(t->scene->node.parent);
	wlr_scene_node_set_position(&g->tree->node, t->shown.x, t->shown.y);
	/* Borders as they were, then the window's pixels on top */
	int bw = toplevel_border(t);
	if (bw > 0) {
		struct wlr_box b = t->shown;
		const float *c = t->border[0]->color;
		wlr_scene_rect_create(g->tree, b.width, bw, c);
		struct wlr_scene_rect *r;
		r = wlr_scene_rect_create(g->tree, b.width, bw, c);
		wlr_scene_node_set_position(&r->node, 0, b.height - bw);
		r = wlr_scene_rect_create(g->tree, bw, b.height - 2 * bw, c);
		wlr_scene_node_set_position(&r->node, 0, bw);
		r = wlr_scene_rect_create(g->tree, bw, b.height - 2 * bw, c);
		wlr_scene_node_set_position(&r->node, b.width - bw, bw);
	}
	copy_tree(&t->surface->node, 0, 0, 0, 1, g->tree);
	g->start = now_ms();
	wl_list_insert(&ghosts, &g->link);
	schedule_frames();
}

/* Fade a tree of our own buffers and opaque rects to `alpha` */
void anim_fade_tree(struct wlr_scene_node *node, float alpha) {
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		wlr_scene_buffer_set_opacity(wlr_scene_buffer_from_node(node), alpha);
	} else if (node->type == WLR_SCENE_NODE_RECT) {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		/* Border colours are opaque; scale them, premultiplied */
		float c[4] = {r->color[0], r->color[1], r->color[2], r->color[3]};
		float k = alpha / (c[3] > 0 ? c[3] : 1);
		for (int i = 0; i < 4; i++)
			c[i] *= k;
		wlr_scene_rect_set_color(r, c);
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link)
			anim_fade_tree(child, alpha);
	}
}

/* ---- every frame ---- */

void anim_tick(void) {
	uint32_t now = now_ms();
	float dur = config.animation_ms > 0 ? config.animation_ms : 1;

	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (!t->anim.active)
			continue;
		float p = (now - t->anim.start) / dur;
		if (p >= 1) {
			t->anim.active = false;
			toplevel_place(t, t->anim.to);
			apply_alpha(t, t->anim.alpha_to);
			if (t->anim.hide_when_done && !toplevel_visible(t))
				wlr_scene_node_set_enabled(&t->scene->node, false);
			continue;
		}
		float e = ease_out(p);
		toplevel_place(t, lerp_box(t->anim.from, t->anim.to, e));
		if (t->anim.alpha_from != t->anim.alpha_to)
			apply_alpha(t, t->anim.alpha_from + (t->anim.alpha_to - t->anim.alpha_from) * e);
	}

	/* Closing is quicker than opening: it's in the way of what's next */
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		float p = (now - g->start) / (dur * 0.7f);
		if (p >= 1) {
			wlr_scene_node_destroy(&g->tree->node);
			wl_list_remove(&g->link);
			free(g);
			continue;
		}
		/* Linear: easing out would make it vanish in the first few frames */
		anim_fade_tree(&g->tree->node, 1 - p);
	}
}

bool anim_running(void) {
	if (!wl_list_empty(&ghosts))
		return true;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->anim.active)
			return true;
	return false;
}

/* At exit: drop the snapshots, which hold client buffers */
void anim_finish(void) {
	struct ghost *g, *tmp;
	wl_list_for_each_safe(g, tmp, &ghosts, link) {
		wlr_scene_node_destroy(&g->tree->node);
		wl_list_remove(&g->link);
		free(g);
	}
}
