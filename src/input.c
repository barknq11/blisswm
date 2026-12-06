#include <stdlib.h>
#include <time.h>
#include <libinput.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

#include "blisswm.h"

static uint32_t now_msec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- keyboard ---- */

static xkb_layout_index_t last_layout;

static void keyboard_modifiers(struct wl_listener *listener, void *data) {
	struct bliss_keyboard *kb = wl_container_of(listener, kb, modifiers);
	wlr_seat_set_keyboard(server.seat, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(server.seat, &kb->wlr_keyboard->modifiers);
	/* Alt let go: the switcher picks */
	switcher_modifiers(wlr_keyboard_get_modifiers(kb->wlr_keyboard));
	/* Alt+Shift (or whatever the options say) switched layouts: tell the bar */
	if (kb->wlr_keyboard->modifiers.group != last_layout) {
		last_layout = kb->wlr_keyboard->modifiers.group;
		ipc_event_keyboard();
	}
}

static bool handle_vt_switch(xkb_keysym_t sym) {
	if (sym < XKB_KEY_XF86Switch_VT_1 || sym > XKB_KEY_XF86Switch_VT_12)
		return false;
	if (server.session)
		wlr_session_change_vt(server.session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
	return true;
}

static void keyboard_key(struct wl_listener *listener, void *data) {
	struct bliss_keyboard *kb = wl_container_of(listener, kb, key);
	struct wlr_keyboard_key_event *event = data;
	uint32_t keycode = event->keycode + 8;
	bool handled = false;
	idle_activity();

	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		uint32_t mods = wlr_keyboard_get_modifiers(kb->wlr_keyboard);
		struct xkb_state *state = kb->wlr_keyboard->xkb_state;
		const xkb_keysym_t *syms;

		/* Translated syms catch VT switching (Ctrl+Alt+Fn) */
		int nsyms = xkb_state_key_get_syms(state, keycode, &syms);
		for (int i = 0; i < nsyms && !handled; i++)
			handled = handle_vt_switch(syms[i]);

		/* Binds match the unshifted key, so "Mod+Shift+1" means 1, not '!'.
		 * Try the active layout, then the first one: with "us,ara" active
		 * in Arabic, Mod+q still means q. */
		xkb_layout_index_t layout = xkb_state_key_get_layout(state, keycode);
		for (xkb_layout_index_t l = layout;; l = 0) {
			nsyms = xkb_keymap_key_get_syms_by_level(kb->wlr_keyboard->keymap,
				keycode, l, 0, &syms);
			/* While locked, nothing but the locker sees keys; while the
			 * overview is up, it takes them before the binds */
			for (int i = 0; i < nsyms && !handled && !server.locked; i++) {
				if (overview_active())
					handled = overview_key(mods, syms[i]);
				if (!handled && switcher_active())
					handled = switcher_key(syms[i]);
				if (!handled)
					handled = handle_keybinding(mods, syms[i]);
			}
			if (handled || l == 0)
				break;
		}
	}

	if (!handled) {
		wlr_seat_set_keyboard(server.seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_key(server.seat, event->time_msec,
			event->keycode, event->state);
	}
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
	struct bliss_keyboard *kb = wl_container_of(listener, kb, destroy);
	/* Grouped keyboards leave the group by themselves; only strays listen */
	if (!kb->grouped) {
		wl_list_remove(&kb->modifiers.link);
		wl_list_remove(&kb->key.link);
	}
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
}

static void keyboard_apply_config(struct bliss_keyboard *kb) {
	struct xkb_rule_names names = {
		.layout = config.keyboard.layout,
		.variant = config.keyboard.variant,
		.options = config.keyboard.options,
		.model = config.keyboard.model,
	};
	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, &names,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!keymap) {
		/* A typo in the layout shouldn't leave you without a keyboard */
		wlr_log(WLR_ERROR, "bad keyboard layout '%s', using the default",
			config.keyboard.layout ? config.keyboard.layout : "");
		keymap = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	}
	if (keymap) {
		wlr_keyboard_set_keymap(kb->wlr_keyboard, keymap);
		xkb_keymap_unref(keymap);
	}
	xkb_context_unref(ctx);
	wlr_keyboard_set_repeat_info(kb->wlr_keyboard, config.keyboard.repeat_rate,
		config.keyboard.repeat_delay);
}

static void new_keyboard(struct wlr_input_device *device) {
	struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);
	struct bliss_keyboard *kb = calloc(1, sizeof(*kb));
	if (!kb)
		return;
	kb->wlr_keyboard = wlr_keyboard;
	keyboard_apply_config(kb);
	kb->destroy.notify = keyboard_destroy;
	wl_signal_add(&device->events.destroy, &kb->destroy);
	wl_list_insert(&server.keyboards, &kb->link);

	/* Every keyboard joins one group: many keyboards (gaming ones with
	 * NKRO, wireless receivers) are several devices, and Super held on one
	 * has to count for a key pressed on another */
	if (wlr_keyboard_group_add_keyboard(server.kb_group, wlr_keyboard)) {
		kb->grouped = true;
		return;
	}
	/* Couldn't join (a keymap of its own): it works on its own */
	wlr_log(WLR_ERROR, "keyboard %s couldn't join the group; using it alone",
		device->name ? device->name : "?");
	kb->modifiers.notify = keyboard_modifiers;
	wl_signal_add(&wlr_keyboard->events.modifiers, &kb->modifiers);
	kb->key.notify = keyboard_key;
	wl_signal_add(&wlr_keyboard->events.key, &kb->key);
	wlr_seat_set_keyboard(server.seat, wlr_keyboard);
}

static void pointer_apply_config(struct bliss_pointer *p) {
	if (!wlr_input_device_is_libinput(p->device))
		return; /* nested or virtual: nothing to configure */
	struct libinput_device *dev = wlr_libinput_get_device_handle(p->device);

	if (libinput_device_config_accel_is_available(dev)) {
		enum libinput_config_accel_profile profile =
			config.pointer.accel_profile == ACCEL_FLAT ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT :
			config.pointer.accel_profile == ACCEL_ADAPTIVE ? LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE :
			libinput_device_config_accel_get_default_profile(dev);
		libinput_device_config_accel_set_profile(dev, profile);
		libinput_device_config_accel_set_speed(dev, config.pointer.speed);
	}
	if (libinput_device_config_scroll_has_natural_scroll(dev))
		libinput_device_config_scroll_set_natural_scroll_enabled(dev,
			config.pointer.natural_scroll);
	if (libinput_device_config_tap_get_finger_count(dev) > 0)
		libinput_device_config_tap_set_enabled(dev, config.pointer.tap ?
			LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
}

static void pointer_destroy(struct wl_listener *listener, void *data) {
	struct bliss_pointer *p = wl_container_of(listener, p, destroy);
	wl_list_remove(&p->destroy.link);
	wl_list_remove(&p->link);
	free(p);
}

static void new_pointer(struct wlr_input_device *device) {
	struct bliss_pointer *p = calloc(1, sizeof(*p));
	if (!p)
		return;
	p->device = device;
	p->destroy.notify = pointer_destroy;
	wl_signal_add(&device->events.destroy, &p->destroy);
	wl_list_insert(&server.pointers, &p->link);
	pointer_apply_config(p);
	wlr_cursor_attach_input_device(server.cursor, device);
}

void input_apply_config(void) {
	/* A group needs one keymap: take everyone out, change it, put them back */
	struct bliss_keyboard *kb;
	wl_list_for_each(kb, &server.keyboards, link)
		if (kb->grouped)
			wlr_keyboard_group_remove_keyboard(server.kb_group, kb->wlr_keyboard);
	keyboard_apply_config(&server.group_kb);
	wl_list_for_each(kb, &server.keyboards, link) {
		keyboard_apply_config(kb);
		if (kb->grouped)
			kb->grouped = wlr_keyboard_group_add_keyboard(server.kb_group, kb->wlr_keyboard);
	}
	struct bliss_pointer *p;
	wl_list_for_each(p, &server.pointers, link)
		pointer_apply_config(p);
}

void input_new(struct wl_listener *listener, void *data) {
	struct wlr_input_device *device = data;
	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		new_keyboard(device);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		new_pointer(device);
		break;
	default:
		break;
	}
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server.keyboards))
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	wlr_seat_set_capabilities(server.seat, caps);
}

/* ---- pointer ---- */

struct bliss_toplevel *toplevel_at(double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy) {
	*surface = NULL;
	struct wlr_scene_node *node = wlr_scene_node_at(&server.scene->tree.node,
		lx, ly, sx, sy);
	if (!node)
		return NULL;
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_surface *ss =
			wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
		if (ss)
			*surface = ss->surface;
	}
	/* Borders and surfaces both resolve to their window */
	return toplevel_from_node(node);
}

/* Clicking a bar or panel that takes keyboard input focuses it */
static void focus_layer_at(double lx, double ly) {
	double sx, sy;
	struct wlr_scene_node *node = wlr_scene_node_at(&server.scene->tree.node,
		lx, ly, &sx, &sy);
	enum node_kind kind;
	struct bliss_layer *l = node ? owner_from_node(node, &kind) : NULL;
	if (!l || kind != KIND_LAYER || server.exclusive_layer)
		return;
	if (l->surface->current.keyboard_interactive !=
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE)
		layer_focus(l);
}

static void set_default_cursor(void) {
	cursor_set_named("default");
}

/* Give pointer focus to whatever is under the cursor, without moving
 * keyboard focus. Used after layouts change under a still cursor. */
void pointer_refocus(void) {
	if (server.cursor_mode != CURSOR_PASSTHROUGH)
		return;
	double sx, sy;
	struct wlr_surface *surface;
	toplevel_at(server.cursor->x, server.cursor->y, &surface, &sx, &sy);
	if (surface) {
		wlr_seat_pointer_notify_enter(server.seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(server.seat, now_msec(), sx, sy);
	} else {
		wlr_seat_pointer_clear_focus(server.seat);
		set_default_cursor();
	}
}

/* The tiled windows directly above and below t in its column */
static void tile_column_neighbours(struct bliss_toplevel *t,
		struct bliss_toplevel **prev, struct bliss_toplevel **next) {
	*prev = *next = NULL;
	struct bliss_output *o = t->output;
	if (!o)
		return;
	int ti = -1, i = 0;
	struct bliss_toplevel *it, *last = NULL;
	wl_list_for_each(it, &server.toplevels, link) {
		if (it->output != o || it->floating || it->fullscreen || !toplevel_visible(it))
			continue;
		if (it == t) {
			ti = i;
			/* Same column only: master rows and stack rows don't share edges */
			if (last && (i - 1 < o->nmaster) == (i < o->nmaster))
				*prev = last;
		} else if (ti >= 0 && i == ti + 1) {
			if ((i < o->nmaster) == (ti < o->nmaster))
				*next = it;
			return;
		}
		last = it;
		i++;
	}
}

void begin_interactive(struct bliss_toplevel *t, enum cursor_mode mode, uint32_t edges) {
	if (t->fullscreen)
		return;
	focus(t);
	server.grabbed = t;

	/* Tiled windows stay tiled: a move drags them to another slot, a
	 * resize drags the master/stack split */
	if (!t->floating) {
		server.grab_x = server.cursor->x - t->geom.x;
		server.grab_y = server.cursor->y - t->geom.y;
		if (mode == CURSOR_MOVE) {
			server.cursor_mode = CURSOR_TILE_MOVE;
			/* Above the other tiles while it follows the cursor */
			wlr_scene_node_reparent(&t->scene->node, server.layers[LAYER_FLOAT]);
			cursor_set_named("grabbing");
		} else {
			server.cursor_mode = CURSOR_TILE_RESIZE;
			server.grab_x = server.cursor->x;
			server.grab_y = server.cursor->y;
			server.grab_mfact = t->output ? t->output->mfact : config.mfact;
			dwindle_drag_begin(t);
			/* Vertically, move the row edge nearest the cursor: the one
			 * below if grabbed in the lower half, else the one above */
			bool lower = server.cursor->y > t->geom.y + t->geom.height / 2.0;
			struct bliss_toplevel *prev, *next;
			tile_column_neighbours(t, &prev, &next);
			server.grab_above = lower ? t : prev;
			server.grab_below = lower ? next : t;
			if (!server.grab_above || !server.grab_below) {
				/* Edge of the column: use the other side instead */
				server.grab_above = lower ? prev : t;
				server.grab_below = lower ? t : next;
			}
			if (server.grab_above && server.grab_below) {
				server.grab_above_height = server.grab_above->geom.height;
				server.grab_pair_height = server.grab_above->geom.height +
					server.grab_below->geom.height;
			} else {
				server.grab_above = server.grab_below = NULL; /* alone */
			}
			cursor_set_named("all-scroll");
		}
		wlr_seat_pointer_clear_focus(server.seat);
		return;
	}
	server.cursor_mode = mode;
	server.grab_box = t->geom;

	if (mode == CURSOR_MOVE) {
		server.grab_x = server.cursor->x - t->geom.x;
		server.grab_y = server.cursor->y - t->geom.y;
		cursor_set_named("grabbing");
	} else {
		double ex = t->geom.x + ((edges & WLR_EDGE_RIGHT) ? t->geom.width : 0);
		double ey = t->geom.y + ((edges & WLR_EDGE_BOTTOM) ? t->geom.height : 0);
		server.grab_x = server.cursor->x - ex;
		server.grab_y = server.cursor->y - ey;
		server.resize_edges = edges;
		cursor_set_named(wlr_xcursor_get_resize_name(edges));
	}
	wlr_seat_pointer_clear_focus(server.seat);
}

static void end_interactive(void) {
	struct bliss_toplevel *t = server.grabbed;
	bool drop = server.cursor_mode == CURSOR_TILE_MOVE && t && !t->floating;
	/* A floating window you moved or resized: its app keeps that */
	if (t && t->floating &&
			(server.cursor_mode == CURSOR_MOVE || server.cursor_mode == CURSOR_RESIZE))
		float_remember(t);
	server.cursor_mode = CURSOR_PASSTHROUGH;
	server.grabbed = NULL;
	if (drop) {
		/* Drop it into the slot it was dragged to, gliding from where the
		 * cursor left it */
		wlr_scene_node_reparent(&t->scene->node, server.layers[LAYER_TILE]);
		t->shown.x = t->scene->node.x;
		t->shown.y = t->scene->node.y;
		arrange(t->output);
	}
	set_default_cursor();
	pointer_refocus();
}

static void process_move(void) {
	struct bliss_toplevel *t = server.grabbed;
	t->geom.x = t->float_geom.x = server.cursor->x - server.grab_x;
	t->geom.y = t->float_geom.y = server.cursor->y - server.grab_y;
	t->shown.x = t->geom.x;
	t->shown.y = t->geom.y;
	/* Only the position changes, so skip the configure round trip... */
	wlr_scene_node_set_position(&t->scene->node, t->geom.x, t->geom.y);
	/* ...except X11, which places its menus from where it thinks it is */
	if (t->x11) {
		int bw = config.border;
		toplevel_configure(t, t->geom.x + bw, t->geom.y + bw,
			t->geom.width - 2 * bw, t->geom.height - 2 * bw);
	}

	struct bliss_output *o = output_at(server.cursor->x, server.cursor->y);
	if (o && o != t->output) {
		t->output = o;
		t->workspace = o->workspace;
	}
}

static void process_resize(void) {
	struct bliss_toplevel *t = server.grabbed;
	struct wlr_box *g = &server.grab_box;
	double bx = server.cursor->x - server.grab_x;
	double by = server.cursor->y - server.grab_y;
	int left = g->x, right = g->x + g->width;
	int top = g->y, bottom = g->y + g->height;
	int min = 2 * config.border + 20;

	if (server.resize_edges & WLR_EDGE_TOP)
		top = by < bottom - min ? by : bottom - min;
	else if (server.resize_edges & WLR_EDGE_BOTTOM)
		bottom = by > top + min ? by : top + min;
	if (server.resize_edges & WLR_EDGE_LEFT)
		left = bx < right - min ? bx : right - min;
	else if (server.resize_edges & WLR_EDGE_RIGHT)
		right = bx > left + min ? bx : left + min;

	t->float_geom = (struct wlr_box){left, top, right - left, bottom - top};
	toplevel_resize(t, t->float_geom);
}

/* The tiled window whose slot is under the cursor, other than the one being
 * dragged (which is drawn under the cursor itself) */
static struct bliss_toplevel *tile_at(struct bliss_output *o, double x, double y,
		struct bliss_toplevel *skip) {
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t == skip || t->output != o || t->floating || t->fullscreen ||
				!toplevel_visible(t))
			continue;
		if (wlr_box_contains_point(&t->geom, x, y))
			return t;
	}
	return NULL;
}

static void process_tile_move(void) {
	struct bliss_toplevel *t = server.grabbed;
	double cx = server.cursor->x, cy = server.cursor->y;
	struct bliss_output *o = output_at(cx, cy);

	if (o && o != t->output) {
		/* Carried to another monitor: tile it there */
		struct bliss_output *old = t->output;
		t->output = o;
		t->workspace = o->workspace;
		arrange(old);
		arrange(o);
	} else if (o) {
		/* Over another window's slot: trade places, so the layout shows
		 * where it will land as you drag */
		struct bliss_toplevel *target = tile_at(o, cx, cy, t);
		if (target) {
			list_swap(&t->link, &target->link);
			dwindle_swap(t, target);
			arrange(o);
		}
	}
	/* arrange() put it back in its slot; keep it under the cursor */
	wlr_scene_node_set_position(&t->scene->node,
		cx - server.grab_x, cy - server.grab_y);
}

static void process_tile_resize(void) {
	struct bliss_output *o = server.grabbed->output;
	if (!o)
		return;
	if (config.layout == LAYOUT_DWINDLE) {
		/* The nearest split each way follows the pointer */
		if (dwindle_drag(server.cursor->x - server.grab_x, server.cursor->y - server.grab_y))
			arrange(o);
		return;
	}
	int area = o->usable.width - 2 * config.gaps_outer - config.gaps_inner;
	if (area <= 0)
		return;
	bool changed = false;

	/* Sideways: the master/stack split */
	float mfact = server.grab_mfact + (server.cursor->x - server.grab_x) / area;
	mfact = mfact < 0.1f ? 0.1f : mfact > 0.9f ? 0.9f : mfact;
	if (mfact != o->mfact) {
		o->mfact = mfact;
		changed = true;
	}

	/* Up and down: the row edge between two windows of a column. Their
	 * heights follow their weights, so trade weight between the pair. */
	struct bliss_toplevel *a = server.grab_above, *b = server.grab_below;
	if (a && b && server.grab_pair_height > 0) {
		int min = 2 * config.border + 40;
		int pair = server.grab_pair_height;
		int h = server.grab_above_height + (int)(server.cursor->y - server.grab_y);
		h = h < min ? min : h > pair - min ? pair - min : h;
		float sum = a->cfact + b->cfact;
		float fa = sum * h / pair;
		if (fa != a->cfact) {
			a->cfact = fa;
			b->cfact = sum - fa;
			changed = true;
		}
	}
	if (changed)
		arrange(o);
}

static void process_motion(uint32_t time, bool real_motion) {
	if (overview_active()) {
		overview_motion(server.cursor->x, server.cursor->y);
		return;
	}
	switch (server.cursor_mode) {
	case CURSOR_MOVE:
		process_move();
		return;
	case CURSOR_RESIZE:
		process_resize();
		return;
	case CURSOR_TILE_MOVE:
		process_tile_move();
		return;
	case CURSOR_TILE_RESIZE:
		process_tile_resize();
		return;
	case CURSOR_PASSTHROUGH:
		break;
	}

	double sx, sy;
	struct wlr_surface *surface;
	struct bliss_toplevel *t = toplevel_at(server.cursor->x, server.cursor->y,
		&surface, &sx, &sy);

	if (real_motion && config.focus_follows_mouse && t && t != focused_toplevel())
		focus(t);

	if (surface) {
		wlr_seat_pointer_notify_enter(server.seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(server.seat, time, sx, sy);
	} else {
		wlr_seat_pointer_clear_focus(server.seat);
		set_default_cursor();
	}
}

static void cursor_motion(struct wl_listener *listener, void *data) {
	struct wlr_pointer_motion_event *event = data;
	idle_activity();
	pointer_motion(event->pointer, event->time_msec, event->delta_x, event->delta_y,
		event->unaccel_dx, event->unaccel_dy);
	process_motion(event->time_msec, true);
}

static void cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct wlr_pointer_motion_absolute_event *event = data;
	idle_activity();
	wlr_cursor_warp_absolute(server.cursor, &event->pointer->base, event->x, event->y);
	process_motion(event->time_msec, true);
}

static void cursor_button(struct wl_listener *listener, void *data) {
	struct wlr_pointer_button_event *event = data;
	idle_activity();

	if (overview_active()) {
		overview_button(event->button, event->state == WL_POINTER_BUTTON_STATE_PRESSED);
		return;
	}
	/* Alt+Tab is up: a click picks a picture, and no window sees it */
	if (switcher_active()) {
		if (event->state == WL_POINTER_BUTTON_STATE_PRESSED)
			switcher_click(server.cursor->x, server.cursor->y);
		return;
	}

	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		if (server.cursor_mode != CURSOR_PASSTHROUGH) {
			end_interactive();
			return;
		}
		wlr_seat_pointer_notify_button(server.seat, event->time_msec,
			event->button, event->state);
		return;
	}

	double sx, sy;
	struct wlr_surface *surface;
	struct bliss_toplevel *t = toplevel_at(server.cursor->x, server.cursor->y,
		&surface, &sx, &sy);
	if (t)
		focus(t);
	else
		focus_layer_at(server.cursor->x, server.cursor->y);

	/* Mod + left drag moves, Mod + right drag resizes */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server.seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
	if (t && (mods & server.modkey)) {
		if (event->button == 0x110) { /* BTN_LEFT */
			begin_interactive(t, CURSOR_MOVE, 0);
			return;
		} else if (event->button == 0x111) { /* BTN_RIGHT */
			begin_interactive(t, CURSOR_RESIZE, WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT);
			return;
		}
	}

	wlr_seat_pointer_notify_button(server.seat, event->time_msec,
		event->button, event->state);
}

static void cursor_axis(struct wl_listener *listener, void *data) {
	struct wlr_pointer_axis_event *event = data;
	idle_activity();
	if (overview_active())
		return;
	/* Alt+Tab is up: the wheel picks a window */
	if (switcher_active()) {
		if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL)
			switcher_scroll(event->delta);
		return;
	}

	/* Mod + wheel walks the workspaces, a notch at a time; the window
	 * under the pointer doesn't see it */
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server.seat);
	uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
	if ((mods & server.modkey) && !server.locked &&
			event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
		static double acc;
		/* A wheel notch is 15; touchpads send many small steps */
		if ((event->delta > 0) != (acc > 0))
			acc = 0;
		acc += event->delta;
		while (acc >= 15 || acc <= -15) {
			command_run(acc > 0 ? "workspace next" : "workspace prev", NULL);
			acc -= acc > 0 ? 15 : -15;
		}
		return;
	}

	wlr_seat_pointer_notify_axis(server.seat, event->time_msec, event->orientation,
		event->delta, event->delta_discrete, event->source, event->relative_direction);
}

static void cursor_frame(struct wl_listener *listener, void *data) {
	wlr_seat_pointer_notify_frame(server.seat);
}

/* Show one of the theme's cursors by name, remembering which */
void cursor_set_named(const char *name) {
	snprintf(server.cursor_name, sizeof(server.cursor_name), "%s", name);
	wlr_cursor_set_xcursor(server.cursor, server.cursor_mgr, name);
}

/* XCURSOR_THEME and XCURSOR_SIZE as blisswm found them, for a config
 * without a cursor line */
static char env_theme[128];
static int env_size = 24;

/* The config's cursor theme, now: our own pointer, Xwayland's, and what new
 * apps are told. Cursors drawn by name (cursor-shape clients, most of
 * them today) change at once. */
void cursor_theme_apply(void) {
	const char *theme = config.cursor_theme ? config.cursor_theme :
		env_theme[0] ? env_theme : NULL;
	int size = config.cursor_size > 0 ? config.cursor_size : env_size;
	struct wlr_xcursor_manager *old = server.cursor_mgr;
	bool same_theme = old && ((!theme && !old->name) ||
		(theme && old->name && !strcmp(theme, old->name)));
	if (same_theme && old->size == (uint32_t)size)
		return;

	struct wlr_xcursor_manager *mgr = wlr_xcursor_manager_create(theme, size);
	if (!mgr)
		return;
	server.cursor_mgr = mgr;
	if (theme)
		setenv("XCURSOR_THEME", theme, true);
	char num[16];
	snprintf(num, sizeof(num), "%d", size);
	setenv("XCURSOR_SIZE", num, true);
	/* The pointer as it was, in the new theme; then the old one can go */
	if (server.cursor_name[0])
		wlr_cursor_set_xcursor(server.cursor, mgr, server.cursor_name);
	xwayland_update_cursor();
	if (old)
		wlr_xcursor_manager_destroy(old);
	/* D-Bus started apps (and portals) hear about it too, in a real session */
	if (old && server.session)
		spawn("dbus-update-activation-environment --systemd XCURSOR_THEME XCURSOR_SIZE");
	wlr_log(WLR_INFO, "cursor theme %s, size %d", theme ? theme : "(default)", size);
}

void cursor_init(void) {
	server.cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server.cursor, server.output_layout);

	const char *theme = getenv("XCURSOR_THEME");
	const char *size_env = getenv("XCURSOR_SIZE");
	if (theme)
		snprintf(env_theme, sizeof(env_theme), "%s", theme);
	if (size_env && atoi(size_env) > 0)
		env_size = atoi(size_env);
	/* The config, loaded next, may pick another: cursor_theme_apply */
	server.cursor_mgr = wlr_xcursor_manager_create(theme, env_size);

	server.cursor_mode = CURSOR_PASSTHROUGH;
	server.cursor_motion.notify = cursor_motion;
	wl_signal_add(&server.cursor->events.motion, &server.cursor_motion);
	server.cursor_motion_absolute.notify = cursor_motion_absolute;
	wl_signal_add(&server.cursor->events.motion_absolute, &server.cursor_motion_absolute);
	server.cursor_button.notify = cursor_button;
	wl_signal_add(&server.cursor->events.button, &server.cursor_button);
	server.cursor_axis.notify = cursor_axis;
	wl_signal_add(&server.cursor->events.axis, &server.cursor_axis);
	server.cursor_frame.notify = cursor_frame;
	wl_signal_add(&server.cursor->events.frame, &server.cursor_frame);
}

/* ---- seat ---- */

static void request_cursor(struct wl_listener *listener, void *data) {
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	if (server.cursor_mode == CURSOR_PASSTHROUGH &&
			event->seat_client == server.seat->pointer_state.focused_client)
	{
		/* The client draws its own: nothing of ours to redraw on a theme change */
		server.cursor_name[0] = '\0';
		wlr_cursor_set_surface(server.cursor, event->surface,
			event->hotspot_x, event->hotspot_y);
	}
}

static void request_cursor_shape(struct wl_listener *listener, void *data) {
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
	if (server.cursor_mode == CURSOR_PASSTHROUGH &&
			event->seat_client == server.seat->pointer_state.focused_client)
		cursor_set_named(wlr_cursor_shape_v1_name(event->shape));
}

static void pointer_focus_change(struct wl_listener *listener, void *data) {
	struct wlr_seat_pointer_focus_change_event *event = data;
	if (!event->new_surface && server.cursor_mode == CURSOR_PASSTHROUGH)
		set_default_cursor();
	pointer_constraint_focus(event->new_surface);
}

static void request_set_selection(struct wl_listener *listener, void *data) {
	struct wlr_seat_request_set_selection_event *event = data;
	wlr_seat_set_selection(server.seat, event->source, event->serial);
}

static void request_set_primary_selection(struct wl_listener *listener, void *data) {
	struct wlr_seat_request_set_primary_selection_event *event = data;
	wlr_seat_set_primary_selection(server.seat, event->source, event->serial);
}

static void request_start_drag(struct wl_listener *listener, void *data) {
	struct wlr_seat_request_start_drag_event *event = data;
	if (wlr_seat_validate_pointer_grab_serial(server.seat, event->origin, event->serial))
		wlr_seat_start_pointer_drag(server.seat, event->drag, event->serial);
	else
		wlr_data_source_destroy(event->drag->source);
}

void seat_init(void) {
	wl_list_init(&server.keyboards);
	wl_list_init(&server.pointers);
	server.new_input.notify = input_new;
	wl_signal_add(&server.backend->events.new_input, &server.new_input);

	server.seat = wlr_seat_create(server.display, "seat0");

	/* The keyboard group every physical keyboard joins; the seat and the
	 * binds see only it */
	server.kb_group = wlr_keyboard_group_create();
	server.group_kb.wlr_keyboard = &server.kb_group->keyboard;
	keyboard_apply_config(&server.group_kb);
	server.group_kb.modifiers.notify = keyboard_modifiers;
	wl_signal_add(&server.kb_group->keyboard.events.modifiers, &server.group_kb.modifiers);
	server.group_kb.key.notify = keyboard_key;
	wl_signal_add(&server.kb_group->keyboard.events.key, &server.group_kb.key);
	wlr_seat_set_keyboard(server.seat, &server.kb_group->keyboard);
	/* There's always a cursor, even before (or without) a mouse */
#ifdef BLISSWM_TEST
	/* Test builds type through test_keycode, so offer a keyboard too */
	wlr_seat_set_capabilities(server.seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
#else
	wlr_seat_set_capabilities(server.seat, WL_SEAT_CAPABILITY_POINTER);
#endif
	server.request_cursor.notify = request_cursor;
	wl_signal_add(&server.seat->events.request_set_cursor, &server.request_cursor);
	server.pointer_focus_change.notify = pointer_focus_change;
	wl_signal_add(&server.seat->pointer_state.events.focus_change,
		&server.pointer_focus_change);
	server.request_set_selection.notify = request_set_selection;
	wl_signal_add(&server.seat->events.request_set_selection, &server.request_set_selection);
	server.request_set_primary_selection.notify = request_set_primary_selection;
	wl_signal_add(&server.seat->events.request_set_primary_selection,
		&server.request_set_primary_selection);
	server.request_start_drag.notify = request_start_drag;
	wl_signal_add(&server.seat->events.request_start_drag, &server.request_start_drag);

	struct wlr_cursor_shape_manager_v1 *shape_mgr =
		wlr_cursor_shape_manager_v1_create(server.display, 1);
	server.request_cursor_shape.notify = request_cursor_shape;
	wl_signal_add(&shape_mgr->events.request_set_shape, &server.request_cursor_shape);
}

#ifdef BLISSWM_TEST
/* Test builds only: pointer input without a pointer, through the same
 * paths a real mouse takes */
void input_test_pointer(double x, double y, int button, bool pressed) {
	idle_activity(); /* as the real handlers do */
	wlr_cursor_warp_closest(server.cursor, NULL, x, y);
	process_motion(now_msec(), true);
	if (!button)
		return;
	struct wlr_pointer_button_event event = {
		.time_msec = now_msec(),
		.button = button,
		.state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED,
	};
	cursor_button(NULL, &event);
}

/* A key on the keyboard group, as a real keyboard would send it */
void input_test_keycode(uint32_t keycode, bool pressed) {
	idle_activity();
	struct wlr_keyboard_key_event event = {
		.time_msec = now_msec(),
		.keycode = keycode,
		.update_state = true,
		.state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
	};
	wlr_keyboard_notify_key(&server.kb_group->keyboard, &event);
}
#endif

/* ---- keyboard layouts, for the bar and keyboard_layout ---- */

int keyboard_layout_count(void) {
	struct xkb_keymap *km = server.kb_group->keyboard.keymap;
	return km ? (int)xkb_keymap_num_layouts(km) : 0;
}

int keyboard_layout_active(void) {
	return server.kb_group->keyboard.modifiers.group;
}

const char *keyboard_layout_name(int i) {
	struct xkb_keymap *km = server.kb_group->keyboard.keymap;
	return km ? xkb_keymap_layout_get_name(km, i) : NULL;
}

/* Every keyboard in the group switches, or a key on one would switch the
 * group back to that keyboard's layout */
void keyboard_layout_set(int i) {
	int n = keyboard_layout_count();
	if (n <= 0)
		return;
	i = ((i % n) + n) % n;
	struct bliss_keyboard *kb;
	wl_list_for_each(kb, &server.keyboards, link) {
		struct wlr_keyboard_modifiers *m = &kb->wlr_keyboard->modifiers;
		wlr_keyboard_notify_modifiers(kb->wlr_keyboard, m->depressed, m->latched, m->locked, i);
	}
	struct wlr_keyboard_modifiers *m = &server.kb_group->keyboard.modifiers;
	wlr_keyboard_notify_modifiers(&server.kb_group->keyboard, m->depressed, m->latched,
		m->locked, i);
}

/* At exit, after the backend has taken the keyboards out of the group */
void input_finish(void) {
	wl_list_remove(&server.group_kb.modifiers.link);
	wl_list_remove(&server.group_kb.key.link);
	wlr_keyboard_group_destroy(server.kb_group);
}
