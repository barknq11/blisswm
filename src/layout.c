#include "blisswm.h"

bool toplevel_visible(struct bliss_toplevel *t) {
	return t->mapped && t->output && t->workspace == t->output->workspace;
}

int toplevel_border(struct bliss_toplevel *t) {
	return t->fullscreen || t->lone ? 0 : config.border;
}

/* The gap around the tiled area: none when one window has it to itself */
int outer_gap(struct bliss_output *o) {
	return o->tiled_alone ? 0 : config.gaps_outer;
}

/* A window alone on its workspace fills it, edge to edge: gaps and borders
 * only come back when there's a second one to separate it from */
static void mark_lone(struct bliss_output *o) {
	int n = 0;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (toplevel_visible(t) && t->output == o && !t->floating && !t->fullscreen)
			n++;
	o->tiled_alone = n == 1;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t->output != o || !toplevel_visible(t))
			continue;
		bool lone = n == 1 && !t->floating && !t->fullscreen;
		if (lone == t->lone)
			continue;
		t->lone = lone;
		for (int i = 0; i < 4; i++)
			wlr_scene_node_set_enabled(&t->border[i]->node, !lone && !t->fullscreen);
	}
}

/* Place the client surface inside the borders and crop anything it draws
 * outside its window geometry (CSD shadows) */
void toplevel_update_surface(struct bliss_toplevel *t) {
	if (!t->surface)
		return;
	int bw = toplevel_border(t);
	struct wlr_box g = toplevel_geometry(t);
	/* The xdg scene tree already offsets its surface by -g.x, -g.y, so
	 * the window geometry's corner lands on the node's position */
	wlr_scene_node_set_position(&t->surface->node, bw, bw);
	/* Crop to what's drawn, which lags geom while it animates */
	struct wlr_box clip = {
		.x = g.x,
		.y = g.y,
		.width = t->shown.width - 2 * bw,
		.height = t->shown.height - 2 * bw,
	};
	wlr_scene_subsurface_tree_set_clip(&t->surface->node, &clip);
}

/* Give it a new box: the client hears now, the drawing follows (anim.c) */
void toplevel_resize(struct bliss_toplevel *t, struct wlr_box box) {
	int bw = toplevel_border(t);
	if (box.width < 2 * bw + 1)
		box.width = 2 * bw + 1;
	if (box.height < 2 * bw + 1)
		box.height = 2 * bw + 1;
	t->geom = box;
	anim_move(t, box);
	toplevel_configure(t, box.x + bw, box.y + bw, box.width - 2 * bw, box.height - 2 * bw);
}

static void toplevel_reparent(struct bliss_toplevel *t) {
	enum layer layer = t->fullscreen ? LAYER_FULLSCREEN :
		t->floating ? LAYER_FLOAT : LAYER_TILE;
	wlr_scene_node_reparent(&t->scene->node, server.layers[layer]);
}

void toplevel_set_floating(struct bliss_toplevel *t, bool floating) {
	if (t->fullscreen)
		return;
	t->floating = floating;
	toplevel_reparent(t);
	arrange(t->output);
}

void toplevel_set_fullscreen(struct bliss_toplevel *t, bool fullscreen) {
	t->fullscreen = fullscreen;
	toplevel_send_fullscreen(t, fullscreen);
	foreign_toplevel_update(t);
	for (int i = 0; i < 4; i++)
		wlr_scene_node_set_enabled(&t->border[i]->node, !fullscreen && !t->lone);
	toplevel_reparent(t);
	arrange(t->output);
	/* So the notifier can hold back while a game has the screen */
	ipc_event_window("window_fullscreen", t);
}

/* dwm's master/stack: nmaster windows share the left column, the rest
 * stack on the right */
static void tile(struct bliss_output *o) {
	mark_lone(o);
	if (config.layout == LAYOUT_DWINDLE) {
		dwindle_tile(o);
		return;
	}
	int n = 0;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (toplevel_visible(t) && t->output == o && !t->floating && !t->fullscreen)
			n++;
	if (n == 0)
		return;
	int nmaster = o->nmaster < n ? o->nmaster : n;

	/* Each column shares its height by the windows' weights (cfact) */
	float mweight = 0, sweight = 0;
	int i = 0;
	wl_list_for_each(t, &server.toplevels, link) {
		if (!toplevel_visible(t) || t->output != o || t->floating || t->fullscreen)
			continue;
		if (i++ < nmaster)
			mweight += t->cfact;
		else
			sweight += t->cfact;
	}

	int go = outer_gap(o), gi = config.gaps_inner;
	struct wlr_box area = {
		.x = o->usable.x + go,
		.y = o->usable.y + go,
		.width = o->usable.width - 2 * go,
		.height = o->usable.height - 2 * go,
	};

	int mw = area.width;
	if (n > nmaster)
		mw = nmaster > 0 ? (int)((area.width - gi) * o->mfact) : 0;
	int sx = mw > 0 ? area.x + mw + gi : area.x;
	int sw = mw > 0 ? area.width - mw - gi : area.width;

	/* Each window takes its share of what's left, so rounding never
	 * leaves a gap at the bottom */
	int my = area.y, ty = area.y;
	i = 0;
	wl_list_for_each(t, &server.toplevels, link) {
		if (!toplevel_visible(t) || t->output != o || t->floating || t->fullscreen)
			continue;
		if (i < nmaster) {
			int left = nmaster - i;
			int room = area.height - (my - area.y) - gi * (left - 1);
			int h = left == 1 ? room : (int)(room * t->cfact / mweight);
			mweight -= t->cfact;
			toplevel_resize(t, (struct wlr_box){area.x, my, mw, h});
			my += h + gi;
		} else {
			int left = n - i;
			int room = area.height - (ty - area.y) - gi * (left - 1);
			int h = left == 1 ? room : (int)(room * t->cfact / sweight);
			sweight -= t->cfact;
			toplevel_resize(t, (struct wlr_box){sx, ty, sw, h});
			ty += h + gi;
		}
		i++;
	}
}

void arrange(struct bliss_output *o) {
	if (!o)
		return;
	/* You're looking at it now */
	o->urgent &= ~(1u << o->workspace);
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t->output != o)
			continue;
		bool visible = toplevel_visible(t);
		/* One sliding off with its workspace stays until it's gone */
		bool leaving = t->anim.active && t->anim.hide_when_done;
		wlr_scene_node_set_enabled(&t->scene->node, visible || leaving);
		if (!visible)
			continue;
		if (t->fullscreen)
			toplevel_resize(t, o->box);
		else if (t->floating)
			toplevel_resize(t, t->float_geom);
	}
	tile(o);
	pointer_refocus();
	idle_update_inhibit();
}

void arrange_all(void) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		arrange(o);
}

struct bliss_toplevel *focused_toplevel(void) {
	struct wlr_surface *surface = server.seat->keyboard_state.focused_surface;
	if (!surface)
		return NULL;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (toplevel_surface(t) == surface)
			return t;
	return NULL;
}

/* Most recently focused visible window on an output */
struct bliss_toplevel *focus_top(struct bliss_output *o) {
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.focus_stack, focus_link)
		if (toplevel_visible(t) && t->output == o)
			return t;
	return NULL;
}

void focus(struct bliss_toplevel *t) {
	struct wlr_seat *seat = server.seat;
	struct bliss_toplevel *prev = focused_toplevel();

	if (t && (t->unmanaged || !toplevel_visible(t)))
		return;
	/* The lock screen owns the keyboard until it unlocks */
	if (server.locked)
		return;
	/* A launcher or lock screen keeps the keyboard until it closes */
	if (server.exclusive_layer)
		return;

	if (prev && prev != t) {
		toplevel_set_activated(prev, false);
		foreign_toplevel_activated(prev, false);
		for (int i = 0; i < 4; i++)
			wlr_scene_rect_set_color(prev->border[i], config.border_inactive);
	}
	if (!t) {
		wlr_seat_keyboard_notify_clear_focus(seat);
		dim_update_all();
		if (prev)
			ipc_event_window("focus", NULL);
		return;
	}

	wl_list_remove(&t->focus_link);
	wl_list_insert(&server.focus_stack, &t->focus_link);
	wlr_scene_node_raise_to_top(&t->scene->node);
	for (int i = 0; i < 4; i++)
		wlr_scene_rect_set_color(t->border[i], config.border_active);

	if (prev == t)
		return;
	toplevel_set_activated(t, true);
	foreign_toplevel_activated(t, true);
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(seat);
	if (kb)
		wlr_seat_keyboard_notify_enter(seat, toplevel_surface(t),
			kb->keycodes, kb->num_keycodes, &kb->modifiers);
	else
		wlr_seat_keyboard_notify_enter(seat, toplevel_surface(t), NULL, 0, NULL);
	dim_update_all();
	/* After the enter, so the event reports this window as focused */
	ipc_event_window("focus", t);
}

/* Unfocused windows darken a little, so focus shows at a glance. Not
 * fullscreen ones, and not one playing a video or in a call (it's keeping
 * the screen awake): you're watching it even when focus is elsewhere. */
static bool dims(struct bliss_toplevel *t) {
	return config.dim_inactive > 0 && t->mapped && !t->unmanaged && !t->fullscreen &&
		t != focused_toplevel() && !toplevel_inhibits_idle(t);
}

/* Focused windows stay solid for reading; the rest let the blurred wallpaper
 * through a little. Never fullscreen ones, or one playing a video. */
float toplevel_opacity(struct bliss_toplevel *t) {
	if (t->fullscreen || t->unmanaged || toplevel_inhibits_idle(t))
		return 1;
	return t == focused_toplevel() ? config.opacity : config.inactive_opacity;
}

static void set_buffer_opacity(struct wlr_scene_buffer *buffer, int sx, int sy, void *data) {
	wlr_scene_buffer_set_opacity(buffer, *(float *)data);
}

/* Also after commits: a new subsurface starts out solid */
void toplevel_update_opacity(struct bliss_toplevel *t) {
	if (!t->surface)
		return;
	float a = t->alpha * toplevel_opacity(t);
	wlr_scene_node_for_each_buffer(&t->surface->node, set_buffer_opacity, &a);
}

void toplevel_update_dim(struct bliss_toplevel *t) {
	if (!t->scene)
		return;
	toplevel_update_opacity(t);
	bool on = dims(t);
	if (!on && !t->dim)
		return;
	if (!t->dim)
		t->dim = wlr_scene_rect_create(t->scene, 0, 0, (float[4]){0, 0, 0, 0});
	/* Over the content, inside the borders */
	int bw = toplevel_border(t);
	float a = config.dim_inactive;
	wlr_scene_rect_set_color(t->dim, (float[4]){0, 0, 0, a});
	/* Not drawn yet (it opened on a workspace that isn't showing): no size */
	int w = t->shown.width - 2 * bw, h = t->shown.height - 2 * bw;
	wlr_scene_rect_set_size(t->dim, w > 0 ? w : 0, h > 0 ? h : 0);
	wlr_scene_node_set_position(&t->dim->node, bw, bw);
	wlr_scene_node_raise_to_top(&t->dim->node);
	wlr_scene_node_set_enabled(&t->dim->node, on);
}

void dim_update_all(void) {
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		toplevel_update_dim(t);
}

/* Push the current colours onto everything already on screen */
void apply_colors(void) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link) {
		wlr_scene_rect_set_color(o->background, config.background);
		effects_background_changed(o);
	}
	struct bliss_toplevel *focused = focused_toplevel(), *t;
	wl_list_for_each(t, &server.toplevels, link)
		for (int i = 0; i < 4; i++)
			wlr_scene_rect_set_color(t->border[i],
				t == focused ? config.border_active : config.border_inactive);
}

/* A window appeared: place it, apply rules, tile and focus it */
void toplevel_mapped(struct bliss_toplevel *t) {
	struct bliss_output *o = output_focused();

	t->mapped = true;
	t->output = o;
	t->workspace = o ? o->workspace : 0;
	/* New windows take the master slot, like dwm */
	wl_list_insert(&server.toplevels, &t->link);
	wl_list_insert(&server.focus_stack, &t->focus_link);
	wlr_scene_node_set_enabled(&t->scene->node, true);

	/* Floating windows open centred at the size they asked for */
	struct wlr_box g = toplevel_geometry(t);
	int bw = config.border;
	t->natural_width = g.width + 2 * bw;
	t->natural_height = g.height + 2 * bw;
	t->float_geom = (struct wlr_box){
		.width = t->natural_width,
		.height = t->natural_height,
	};
	if (o) {
		t->float_geom.x = o->usable.x + (o->usable.width - t->float_geom.width) / 2;
		t->float_geom.y = o->usable.y + (o->usable.height - t->float_geom.height) / 2;
	}

	/* Rules get the last word over what the client asked for */
	t->floating = toplevel_wants_floating(t);
	t->fullscreen = toplevel_wants_fullscreen(t);
	bool def_floating = t->floating, def_fullscreen = t->fullscreen;
	/* Coming back from the last session: where it was then */
	bool scratch = scratchpad_claim(t);
	bool restored = !scratch && session_place(t);
	apply_rules(t);
	/* Where you keep this app, unless a rule or the session said */
	habits_open(t, o, def_floating, def_fullscreen, restored);
	/* A drop-down asked for with `scratchpad`: floating, at the top */
	if (scratch) {
		t->floating = true;
		t->fullscreen = false;
		t->workspace = o ? o->workspace : 0;
	}
	bool floating = t->floating, fullscreen = t->fullscreen;
	t->floating = t->fullscreen = false;
	/* Opening floating: where you last left this app, if anywhere */
	if (floating && !restored && !scratch)
		float_place_new(t);
	if (floating)
		toplevel_set_floating(t, true);
	if (fullscreen)
		toplevel_set_fullscreen(t, true);

	arrange(o);
	if (toplevel_visible(t)) {
		if (scratch)
			anim_drop(t, true);
		else
			anim_open(t);
	}
	foreign_toplevel_map(t);
	ipc_event_window("window_open", t);
	/* A rule or a habit may have sent it to a workspace that isn't showing.
	 * Go along if it's fullscreen (a game) or you just launched it;
	 * otherwise light that workspace up in the bar and stay put. */
	if (toplevel_visible(t)) {
		focus(t);
	} else if (o && t->output == o && t->workspace >= 0 && t->workspace != o->workspace) {
		if (t->fullscreen || habits_recent_launch()) {
			int from = o->workspace;
			o->prev_workspace = from;
			o->workspace = t->workspace;
			arrange(o);
			anim_workspace(o, from, t->workspace);
			ipc_event_workspace(o);
			focus(t);
		} else {
			o->urgent |= 1u << t->workspace;
		}
	}
}

void toplevel_unmapped(struct bliss_toplevel *t) {
	bool was_focused = focused_toplevel() == t;
	/* How it ended up is a sample for its app's habits */
	habits_close(t);

	if (server.grabbed == t) {
		server.cursor_mode = CURSOR_PASSTHROUGH;
		server.grabbed = NULL;
	}
	/* A neighbour of a row-edge drag closed: stop moving that edge */
	if (server.grab_above == t || server.grab_below == t)
		server.grab_above = server.grab_below = NULL;
	anim_close(t);
	dwindle_remove(t);
	t->mapped = false;
	wl_list_remove(&t->link);
	wl_list_remove(&t->focus_link);
	wlr_scene_node_set_enabled(&t->scene->node, false);
	/* If it maps again, it opens fresh */
	t->anim.active = false;
	t->shown = (struct wlr_box){0};
	t->alpha = 1;

	ipc_event_window("window_close", t);
	foreign_toplevel_unmap(t);
	arrange(t->output);
	overview_window_gone(t);
	switcher_window_gone(t);
	if (was_focused)
		focus(focus_top(t->output));
	pointer_refocus();
}
