#include "blisswm.h"

/* Bind table; the config file replaces this in phase 2. MOD is Super, or
 * Alt when running nested inside another compositor. */
#define MOD   (1u << 31)
#define SHIFT WLR_MODIFIER_SHIFT
#define CTRL  WLR_MODIFIER_CTRL

union arg {
	int i;
	float f;
	const char *s;
};

struct bind {
	uint32_t mods;
	xkb_keysym_t sym;
	void (*fn)(const union arg *arg);
	union arg arg;
};

static void a_spawn(const union arg *a) { spawn(a->s); }
static void a_quit(const union arg *a) { quit(); }
static void a_kill(const union arg *a) { kill_focused(); }
static void a_focus(const union arg *a) { focus_stack(a->i); }
static void a_swap(const union arg *a) { swap_stack(a->i); }
static void a_zoom(const union arg *a) { zoom(); }
static void a_mfact(const union arg *a) { set_mfact(a->f); }
static void a_nmaster(const union arg *a) { inc_nmaster(a->i); }
static void a_float(const union arg *a) { toggle_floating(); }
static void a_fullscreen(const union arg *a) { toggle_fullscreen(); }
static void a_view(const union arg *a) { view_workspace(a->i); }
static void a_move(const union arg *a) { move_to_workspace(a->i); }

#define WORKSPACE(key, n) \
	{MOD, key, a_view, {.i = n}}, \
	{MOD | SHIFT, key, a_move, {.i = n}}

static const struct bind binds[] = {
	{MOD, XKB_KEY_Return, a_spawn, {.s = "foot"}},
	{MOD, XKB_KEY_d, a_spawn, {.s = "rofi -show drun"}},
	{MOD, XKB_KEY_q, a_kill, {0}},
	{MOD, XKB_KEY_j, a_focus, {.i = +1}},
	{MOD, XKB_KEY_k, a_focus, {.i = -1}},
	{MOD | SHIFT, XKB_KEY_j, a_swap, {.i = +1}},
	{MOD | SHIFT, XKB_KEY_k, a_swap, {.i = -1}},
	{MOD, XKB_KEY_h, a_mfact, {.f = -0.05f}},
	{MOD, XKB_KEY_l, a_mfact, {.f = +0.05f}},
	{MOD, XKB_KEY_i, a_nmaster, {.i = +1}},
	{MOD, XKB_KEY_o, a_nmaster, {.i = -1}},
	{MOD | SHIFT, XKB_KEY_Return, a_zoom, {0}},
	{MOD | SHIFT, XKB_KEY_space, a_float, {0}},
	{MOD, XKB_KEY_f, a_fullscreen, {0}},
	{MOD | SHIFT, XKB_KEY_e, a_quit, {0}},
	WORKSPACE(XKB_KEY_1, 0), WORKSPACE(XKB_KEY_2, 1), WORKSPACE(XKB_KEY_3, 2),
	WORKSPACE(XKB_KEY_4, 3), WORKSPACE(XKB_KEY_5, 4), WORKSPACE(XKB_KEY_6, 5),
	WORKSPACE(XKB_KEY_7, 6), WORKSPACE(XKB_KEY_8, 7), WORKSPACE(XKB_KEY_9, 8),
};

bool handle_keybinding(uint32_t mods, xkb_keysym_t sym) {
	/* Caps Lock and Num Lock never change what a bind means */
	mods &= ~(WLR_MODIFIER_CAPS | WLR_MODIFIER_MOD2);
	for (size_t i = 0; i < LENGTH(binds); i++) {
		const struct bind *b = &binds[i];
		uint32_t want = (b->mods & ~MOD) | ((b->mods & MOD) ? server.modkey : 0);
		if (b->sym == xkb_keysym_to_lower(sym) && want == mods) {
			b->fn(&b->arg);
			return true;
		}
	}
	return false;
}

/* ---- actions ---- */

static bool on_output(struct bliss_toplevel *t, struct bliss_output *o, bool tiled_only) {
	return toplevel_visible(t) && t->output == o &&
		(!tiled_only || (!t->floating && !t->fullscreen));
}

/* Next window after `from` in tiling order, wrapping around */
static struct bliss_toplevel *neighbour(struct bliss_toplevel *from, int dir, bool tiled_only) {
	struct wl_list *link = &from->link;
	for (;;) {
		link = dir > 0 ? link->next : link->prev;
		if (link == &server.toplevels)
			continue; /* skip the list head */
		struct bliss_toplevel *t = wl_container_of(link, t, link);
		if (t == from)
			return NULL;
		if (on_output(t, from->output, tiled_only))
			return t;
	}
}

static void list_swap(struct wl_list *a, struct wl_list *b) {
	if (a->next == b) {
		wl_list_remove(a);
		wl_list_insert(b, a);
	} else if (b->next == a) {
		wl_list_remove(b);
		wl_list_insert(a, b);
	} else {
		struct wl_list *a_prev = a->prev, *b_prev = b->prev;
		wl_list_remove(a);
		wl_list_remove(b);
		wl_list_insert(b_prev, a);
		wl_list_insert(a_prev, b);
	}
}

void focus_stack(int dir) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->fullscreen)
		return;
	struct bliss_toplevel *n = neighbour(t, dir, false);
	if (n)
		focus(n);
}

void swap_stack(int dir) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->floating || t->fullscreen)
		return;
	struct bliss_toplevel *n = neighbour(t, dir, true);
	if (!n)
		return;
	list_swap(&t->link, &n->link);
	arrange(t->output);
}

void zoom(void) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->floating || t->fullscreen)
		return;
	struct bliss_toplevel *first = NULL, *it;
	wl_list_for_each(it, &server.toplevels, link) {
		if (on_output(it, t->output, true)) {
			first = it;
			break;
		}
	}
	/* Already master: promote the next one instead, like dwm */
	if (first == t) {
		t = neighbour(t, +1, true);
		if (!t)
			return;
	}
	wl_list_remove(&t->link);
	wl_list_insert(&server.toplevels, &t->link);
	arrange(t->output);
	focus(t);
}

void kill_focused(void) {
	struct bliss_toplevel *t = focused_toplevel();
	if (t)
		wlr_xdg_toplevel_send_close(t->xdg);
}

void view_workspace(int ws) {
	struct bliss_output *o = output_focused();
	if (!o || ws < 0 || ws >= NUM_WORKSPACES || o->workspace == ws)
		return;
	o->workspace = ws;
	arrange(o);
	focus(focus_top(o));
}

void move_to_workspace(int ws) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || ws < 0 || ws >= NUM_WORKSPACES || t->workspace == ws)
		return;
	t->workspace = ws;
	arrange(t->output);
	focus(focus_top(t->output));
}

void set_mfact(float delta) {
	struct bliss_output *o = output_focused();
	if (!o)
		return;
	float f = o->mfact + delta;
	if (f < 0.1f || f > 0.9f)
		return;
	o->mfact = f;
	arrange(o);
}

void inc_nmaster(int delta) {
	struct bliss_output *o = output_focused();
	if (!o || o->nmaster + delta < 0)
		return;
	o->nmaster += delta;
	arrange(o);
}

void toggle_floating(void) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->fullscreen)
		return;
	if (!t->floating && wlr_box_empty(&t->float_geom))
		t->float_geom = t->geom;
	toplevel_set_floating(t, !t->floating);
}

void toggle_fullscreen(void) {
	struct bliss_toplevel *t = focused_toplevel();
	if (t)
		toplevel_set_fullscreen(t, !t->fullscreen);
}
