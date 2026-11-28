#include <stdlib.h>

#include "blisswm.h"

/* The dwindle layout, as in Hyprland: each workspace is a binary tree of
 * splits. A new window splits the focused one in two, side by side if
 * that window is wider than tall, else top and bottom, and takes the
 * right or lower half. Closing a window gives its half back to its
 * neighbour. A split's direction follows its shape until togglesplit
 * fixes it.
 *
 * The tree is brought in line with what's tiled every time the layout
 * runs, so floating, fullscreen or moving a window elsewhere needs no
 * bookkeeping; only a closing window is taken out at once. */

struct bsp_node {
	struct bsp_node *parent, *child[2];
	struct bliss_toplevel *t; /* leaves only */
	bool vertical;            /* children stacked top and bottom */
	bool locked;              /* direction fixed by togglesplit */
	float ratio;              /* child[0]'s share */
	struct wlr_box box;       /* as last laid out */
};

/* A mouse resize in progress: the nearest split each way, and their
 * ratios when it started */
static struct {
	struct bsp_node *h, *v;
	float h_ratio, v_ratio;
} drag;

static struct bsp_node *top(struct bsp_node *n) {
	while (n->parent)
		n = n->parent;
	return n;
}

/* Where a tree's root is kept */
static struct bsp_node **root_slot(struct bsp_node *root) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		for (int ws = 0; ws < NUM_WORKSPACES; ws++)
			if (o->bsp[ws] == root)
				return &o->bsp[ws];
	return NULL;
}

static void replace(struct bsp_node *old, struct bsp_node *new, struct bsp_node **slot) {
	new->parent = old->parent;
	if (old->parent)
		old->parent->child[old->parent->child[0] == old ? 0 : 1] = new;
	else if (slot)
		*slot = new;
}

static void forget(struct bsp_node *n) {
	if (drag.h == n)
		drag.h = NULL;
	if (drag.v == n)
		drag.v = NULL;
	free(n);
}

/* Take a window out; its sibling takes over the parent's space */
void dwindle_remove(struct bliss_toplevel *t) {
	struct bsp_node *leaf = t->leaf;
	if (!leaf)
		return;
	t->leaf = NULL;
	struct bsp_node **slot = root_slot(top(leaf));
	struct bsp_node *parent = leaf->parent;
	if (!parent) {
		if (slot)
			*slot = NULL;
	} else {
		struct bsp_node *sibling = parent->child[parent->child[0] == leaf ? 1 : 0];
		replace(parent, sibling, slot);
		forget(parent);
	}
	forget(leaf);
}

static bool tiled_here(struct bliss_toplevel *t, struct bliss_output *o, int ws) {
	return t->mapped && !t->unmanaged && t->output == o && t->workspace == ws &&
		!t->floating && !t->fullscreen;
}

static void insert(struct bliss_toplevel *t, struct bliss_output *o, int ws) {
	struct bsp_node **slot = &o->bsp[ws];
	struct bsp_node *leaf = calloc(1, sizeof(*leaf));
	if (!leaf)
		return;
	leaf->t = t;
	t->leaf = leaf;
	if (!*slot) {
		*slot = leaf;
		return;
	}

	/* Split the window focused last in this tree; failing that, the most
	 * recent one (furthest down the right-hand side) */
	struct bsp_node *target = NULL;
	struct bliss_toplevel *f;
	wl_list_for_each(f, &server.focus_stack, focus_link) {
		if (f != t && f->leaf && top(f->leaf) == *slot) {
			target = f->leaf;
			break;
		}
	}
	if (!target) {
		target = *slot;
		while (!target->t)
			target = target->child[1];
	}

	struct bsp_node *split = calloc(1, sizeof(*split));
	if (!split) {
		free(leaf);
		t->leaf = NULL;
		return;
	}
	split->ratio = 0.5f;
	/* Until it's laid out, the target's last box decides the direction */
	split->vertical = target->box.height > target->box.width;
	replace(target, split, slot);
	split->child[0] = target;
	split->child[1] = leaf;
	target->parent = split;
	leaf->parent = split;
}

static void layout(struct bsp_node *n, struct wlr_box box) {
	n->box = box;
	if (n->t) {
		toplevel_resize(n->t, box);
		return;
	}
	if (!n->locked)
		n->vertical = box.height > box.width;
	int gi = config.gaps_inner;
	struct wlr_box a = box, b = box;
	if (n->vertical) {
		a.height = (int)((box.height - gi) * n->ratio);
		b.y = box.y + a.height + gi;
		b.height = box.height - a.height - gi;
	} else {
		a.width = (int)((box.width - gi) * n->ratio);
		b.x = box.x + a.width + gi;
		b.width = box.width - a.width - gi;
	}
	layout(n->child[0], a);
	layout(n->child[1], b);
}

static int collect(struct bsp_node *n, struct bsp_node **out, int len, int max) {
	if (!n || len >= max)
		return len;
	if (n->t) {
		out[len++] = n;
		return len;
	}
	len = collect(n->child[0], out, len, max);
	return collect(n->child[1], out, len, max);
}

void dwindle_tile(struct bliss_output *o) {
	int ws = o->workspace;

	/* Out with what isn't tiled here any more... */
	struct bsp_node *leaves[256];
	int n = collect(o->bsp[ws], leaves, 0, 256);
	for (int i = 0; i < n; i++)
		if (!tiled_here(leaves[i]->t, o, ws))
			dwindle_remove(leaves[i]->t);

	/* ...in with what is, oldest first so a burst keeps its order */
	struct bliss_toplevel *t;
	wl_list_for_each_reverse(t, &server.toplevels, link) {
		if (!tiled_here(t, o, ws))
			continue;
		if (t->leaf && top(t->leaf) == o->bsp[ws])
			continue;
		dwindle_remove(t); /* still in another workspace's tree */
		insert(t, o, ws);
	}

	if (!o->bsp[ws])
		return;
	int go = config.gaps_outer;
	layout(o->bsp[ws], (struct wlr_box){
		o->usable.x + go, o->usable.y + go,
		o->usable.width - 2 * go, o->usable.height - 2 * go,
	});
}

/* Two windows trade places in their trees */
void dwindle_swap(struct bliss_toplevel *a, struct bliss_toplevel *b) {
	if (!a->leaf || !b->leaf)
		return;
	struct bsp_node *la = a->leaf, *lb = b->leaf;
	la->t = b;
	lb->t = a;
	a->leaf = lb;
	b->leaf = la;
}

/* The first window of its tree: dwindle's idea of the master */
struct bliss_toplevel *dwindle_first(struct bliss_toplevel *t) {
	if (!t->leaf)
		return NULL;
	struct bsp_node *n = top(t->leaf);
	while (!n->t)
		n = n->child[0];
	return n->t;
}

void dwindle_toggle_split(struct bliss_toplevel *t) {
	if (!t->leaf || !t->leaf->parent)
		return;
	struct bsp_node *p = t->leaf->parent;
	p->vertical = !p->vertical;
	p->locked = true;
}

/* The nearest split above n that runs the given way */
static struct bsp_node *nearest(struct bsp_node *n, bool vertical, bool *in_first) {
	for (; n->parent; n = n->parent) {
		if (n->parent->vertical == vertical) {
			if (in_first)
				*in_first = n->parent->child[0] == n;
			return n->parent;
		}
	}
	return NULL;
}

static float clamp_ratio(float r) {
	return r < 0.1f ? 0.1f : r > 0.9f ? 0.9f : r;
}

/* Grow (or with negative values shrink) a window by pixels */
void dwindle_resize(struct bliss_toplevel *t, int dx, int dy) {
	if (!t->leaf)
		return;
	bool first;
	struct bsp_node *h = nearest(t->leaf, false, &first);
	if (h && dx && h->box.width > 0)
		h->ratio = clamp_ratio(h->ratio + (first ? dx : -dx) / (float)h->box.width);
	struct bsp_node *v = nearest(t->leaf, true, &first);
	if (v && dy && v->box.height > 0)
		v->ratio = clamp_ratio(v->ratio + (first ? dy : -dy) / (float)v->box.height);
}

/* Mouse resize: the nearest split each way follows the pointer */
void dwindle_drag_begin(struct bliss_toplevel *t) {
	drag.h = drag.v = NULL;
	if (!t->leaf)
		return;
	drag.h = nearest(t->leaf, false, NULL);
	drag.v = nearest(t->leaf, true, NULL);
	drag.h_ratio = drag.h ? drag.h->ratio : 0;
	drag.v_ratio = drag.v ? drag.v->ratio : 0;
}

bool dwindle_drag(double dx, double dy) {
	bool changed = false;
	if (drag.h && drag.h->box.width > 0) {
		float r = clamp_ratio(drag.h_ratio + dx / drag.h->box.width);
		changed |= r != drag.h->ratio;
		drag.h->ratio = r;
	}
	if (drag.v && drag.v->box.height > 0) {
		float r = clamp_ratio(drag.v_ratio + dy / drag.v->box.height);
		changed |= r != drag.v->ratio;
		drag.v->ratio = r;
	}
	return changed;
}

static void free_tree(struct bsp_node *n) {
	if (!n)
		return;
	if (n->t)
		n->t->leaf = NULL;
	free_tree(n->child[0]);
	free_tree(n->child[1]);
	forget(n);
}

void dwindle_output_destroy(struct bliss_output *o) {
	for (int ws = 0; ws < NUM_WORKSPACES; ws++) {
		free_tree(o->bsp[ws]);
		o->bsp[ws] = NULL;
	}
}
