#include <stdlib.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/util/log.h>

#include "blisswm.h"

/* Layer-shell: bars, wallpapers, launchers, notifications */

static enum layer scene_layer(enum zwlr_layer_shell_v1_layer layer) {
	switch (layer) {
	case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
		return LAYER_SHELL_BACKGROUND;
	case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
		return LAYER_SHELL_BOTTOM;
	case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
		return LAYER_SHELL_TOP;
	case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
	default:
		return LAYER_SHELL_OVERLAY;
	}
}

static bool layer_showing(struct bliss_layer *l) {
	return l->surface->surface->mapped || l->surface->initial_commit;
}

void layer_focus(struct bliss_layer *l) {
	if (server.locked)
		return;
	/* Drop the window's focus (and its border colour) first */
	focus(NULL);
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server.seat);
	wlr_seat_keyboard_notify_enter(server.seat, l->surface->surface,
		kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

/* The topmost mapped top/overlay surface asking for exclusive keyboard
 * (a launcher, a lock screen) gets it until it goes away */
static void update_exclusive(void) {
	struct bliss_layer *want = NULL, *l;
	enum zwlr_layer_shell_v1_layer order[] = {
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
	};
	struct bliss_output *o;
	for (size_t i = 0; i < LENGTH(order) && !want; i++) {
		wl_list_for_each(o, &server.outputs, link) {
			wl_list_for_each(l, &o->layers, link) {
				struct wlr_layer_surface_v1_state *s = &l->surface->current;
				if (l->mapped && s->layer == order[i] &&
						s->keyboard_interactive ==
						ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
					want = l;
					break;
				}
			}
			if (want)
				break;
		}
	}

	if (want == server.exclusive_layer)
		return;
	server.exclusive_layer = NULL;
	if (want) {
		layer_focus(want);
		server.exclusive_layer = want;
	} else {
		focus(focus_top(output_focused()));
	}
}

void arrange_layers(struct bliss_output *o) {
	if (!o)
		return;
	struct wlr_box full = o->box, usable = o->box;
	enum zwlr_layer_shell_v1_layer order[] = {
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
		ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
	};

	/* Surfaces that reserve space go first, so the rest fit around them */
	for (int exclusive = 1; exclusive >= 0; exclusive--) {
		for (size_t i = 0; i < LENGTH(order); i++) {
			struct bliss_layer *l;
			wl_list_for_each(l, &o->layers, link) {
				struct wlr_layer_surface_v1_state *s = &l->surface->current;
				if (!l->surface->initialized || !layer_showing(l) || s->layer != order[i])
					continue;
				if ((s->exclusive_zone > 0) != exclusive)
					continue;
				wlr_scene_layer_surface_v1_configure(l->scene, &full, &usable);
				wlr_scene_node_set_position(&l->popups->node,
					l->scene->tree->node.x, l->scene->tree->node.y);
			}
		}
	}

	if (!wlr_box_equal(&usable, &o->usable)) {
		o->usable = usable;
		arrange(o);
	}
	update_exclusive();
}

static void layer_map(struct wl_listener *listener, void *data) {
	struct bliss_layer *l = wl_container_of(listener, l, map);
	l->mapped = true;
	arrange_layers(l->output);
	pointer_refocus();
}

static void layer_unmap(struct wl_listener *listener, void *data) {
	struct bliss_layer *l = wl_container_of(listener, l, unmap);
	l->mapped = false;
	/* The launcher closing: whatever opens next, you asked for */
	if (l->surface->namespace && !strcmp(l->surface->namespace, "blisslaunch"))
		habits_launched();
	if (server.exclusive_layer == l)
		server.exclusive_layer = NULL;
	if (server.seat->keyboard_state.focused_surface == l->surface->surface)
		focus(focus_top(l->output ? l->output : output_focused()));
	arrange_layers(l->output);
	pointer_refocus();
}

static void layer_commit(struct wl_listener *listener, void *data) {
	struct bliss_layer *l = wl_container_of(listener, l, commit);
	struct wlr_layer_surface_v1 *ls = l->surface;
	if (!l->output)
		return;

	if (ls->initial_commit) {
		/* Arrange with the state it's asking for, so the first configure
		 * already has the right size */
		struct wlr_layer_surface_v1_state old = ls->current;
		ls->current = ls->pending;
		arrange_layers(l->output);
		ls->current = old;
		return;
	}

	if (ls->current.committed & WLR_LAYER_SURFACE_V1_STATE_LAYER)
		wlr_scene_node_reparent(&l->scene->tree->node,
			server.layers[scene_layer(ls->current.layer)]);
	if (ls->current.committed)
		arrange_layers(l->output);
	if (l->mapped)
		effects_layer_update(l);
}

static void layer_new_popup(struct wl_listener *listener, void *data) {
	struct bliss_layer *l = wl_container_of(listener, l, new_popup);
	popup_create(data, l->popups);
}

static void layer_destroy(struct wl_listener *listener, void *data) {
	struct bliss_layer *l = wl_container_of(listener, l, destroy);
	wl_list_remove(&l->map.link);
	wl_list_remove(&l->unmap.link);
	wl_list_remove(&l->commit.link);
	wl_list_remove(&l->destroy.link);
	wl_list_remove(&l->new_popup.link);
	wl_list_remove(&l->link);
	if (server.exclusive_layer == l)
		server.exclusive_layer = NULL;
	wlr_scene_node_destroy(&l->popups->node);
	struct bliss_output *o = l->output;
	free(l);
	arrange_layers(o);
}

void layer_new_surface(struct wl_listener *listener, void *data) {
	struct wlr_layer_surface_v1 *ls = data;

	/* Clients may leave the output to us */
	if (!ls->output) {
		struct bliss_output *o = output_focused();
		if (!o) {
			wlr_layer_surface_v1_destroy(ls);
			return;
		}
		ls->output = o->wlr_output;
	}
	struct bliss_output *o = ls->output->data;
	struct bliss_layer *l = o ? calloc(1, sizeof(*l)) : NULL;
	if (!l) {
		wlr_layer_surface_v1_destroy(ls);
		return;
	}
	l->kind = KIND_LAYER;
	l->surface = ls;
	l->output = o;
	ls->data = l;

	l->scene = wlr_scene_layer_surface_v1_create(server.layers[scene_layer(ls->pending.layer)], ls);
	l->scene->tree->node.data = l;
	effects_layer_create(l);
	l->popups = wlr_scene_tree_create(server.layers[LAYER_POPUP]);
	l->popups->node.data = l;

	l->map.notify = layer_map;
	wl_signal_add(&ls->surface->events.map, &l->map);
	l->unmap.notify = layer_unmap;
	wl_signal_add(&ls->surface->events.unmap, &l->unmap);
	l->commit.notify = layer_commit;
	wl_signal_add(&ls->surface->events.commit, &l->commit);
	l->destroy.notify = layer_destroy;
	wl_signal_add(&ls->events.destroy, &l->destroy);
	l->new_popup.notify = layer_new_popup;
	wl_signal_add(&ls->events.new_popup, &l->new_popup);

	wl_list_insert(&o->layers, &l->link);
	wlr_log(WLR_DEBUG, "layer surface '%s' on %s", ls->namespace, o->wlr_output->name);
}

/* The output is going away: so are the bars and wallpapers on it */
void layers_destroy_output(struct bliss_output *o) {
	struct bliss_layer *l, *tmp;
	wl_list_for_each_safe(l, tmp, &o->layers, link) {
		l->output = NULL;
		wlr_layer_surface_v1_destroy(l->surface);
	}
}
