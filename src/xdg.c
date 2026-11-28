#include <stdlib.h>
#include <wlr/util/log.h>

#include "blisswm.h"

static bool is_layer(struct wlr_scene_tree *tree) {
	for (int i = 0; i < LAYER_COUNT; i++)
		if (tree == server.layers[i])
			return true;
	return false;
}

/* Walk up from any node to whatever owns it: a toplevel or a layer surface.
 * The tree sitting directly in a scene layer carries the pointer, and its
 * first member says which kind it is. */
void *owner_from_node(struct wlr_scene_node *node, enum node_kind *kind) {
	struct wlr_scene_tree *tree = node->type == WLR_SCENE_NODE_TREE ?
		wlr_scene_tree_from_node(node) : node->parent;
	while (tree && tree->node.parent && !is_layer(tree->node.parent))
		tree = tree->node.parent;
	if (!tree || !tree->node.parent || !tree->node.data)
		return NULL;
	*kind = *(enum node_kind *)tree->node.data;
	return tree->node.data;
}

struct bliss_toplevel *toplevel_from_node(struct wlr_scene_node *node) {
	enum node_kind kind;
	void *owner = owner_from_node(node, &kind);
	return owner && kind == KIND_TOPLEVEL ? owner : NULL;
}

static bool wants_floating(struct bliss_toplevel *t) {
	struct wlr_xdg_toplevel_state *s = &t->xdg->current;
	if (t->xdg->parent)
		return true;
	/* Fixed-size windows (dialogs, splash screens) don't tile well */
	return s->min_width > 0 && s->min_height > 0 &&
		s->min_width == s->max_width && s->min_height == s->max_height;
}

static void set_decoration_mode(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, set_decoration_mode);
	if (t->xdg->base->initialized)
		wlr_xdg_toplevel_decoration_v1_set_mode(t->decoration,
			WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void destroy_decoration(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, destroy_decoration);
	wl_list_remove(&t->set_decoration_mode.link);
	wl_list_remove(&t->destroy_decoration.link);
	t->decoration = NULL;
}

void xdg_new_decoration(struct wl_listener *listener, void *data) {
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct wlr_scene_tree *surface_tree = deco->toplevel->base->data;
	struct bliss_toplevel *t = toplevel_from_node(&surface_tree->node);
	if (!t)
		return;
	t->decoration = deco;
	t->set_decoration_mode.notify = set_decoration_mode;
	wl_signal_add(&deco->events.request_mode, &t->set_decoration_mode);
	t->destroy_decoration.notify = destroy_decoration;
	wl_signal_add(&deco->events.destroy, &t->destroy_decoration);
	set_decoration_mode(&t->set_decoration_mode, deco);
}

static void toplevel_commit(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, commit);

	if (t->xdg->base->initial_commit) {
		wlr_xdg_toplevel_set_wm_capabilities(t->xdg,
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
		if (t->decoration)
			set_decoration_mode(&t->set_decoration_mode, t->decoration);
		/* Tiled edges tell CSD clients to drop rounded corners and shadows,
		 * which is exactly the square look we want everywhere */
		wlr_xdg_toplevel_set_tiled(t->xdg, WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
			WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
		wlr_xdg_toplevel_set_size(t->xdg, 0, 0);
	} else if (t->mapped) {
		/* Window geometry can move with every commit (CSD shadows) */
		toplevel_update_surface(t);
	}
}

static void toplevel_map(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, map);
	struct bliss_output *o = output_focused();

	t->mapped = true;
	t->output = o;
	t->workspace = o ? o->workspace : 0;
	/* New windows take the master slot, like dwm */
	wl_list_insert(&server.toplevels, &t->link);
	wl_list_insert(&server.focus_stack, &t->focus_link);
	wlr_scene_node_set_enabled(&t->scene->node, true);

	/* Floating windows open centred at the size they asked for */
	struct wlr_box *g = &t->xdg->base->geometry;
	int bw = config.border;
	t->float_geom = (struct wlr_box){
		.width = g->width + 2 * bw,
		.height = g->height + 2 * bw,
	};
	if (o) {
		t->float_geom.x = o->usable.x + (o->usable.width - t->float_geom.width) / 2;
		t->float_geom.y = o->usable.y + (o->usable.height - t->float_geom.height) / 2;
	}

	/* Rules get the last word over what the client asked for */
	bool floating = wants_floating(t);
	bool fullscreen = t->xdg->requested.fullscreen;
	t->floating = floating;
	t->fullscreen = fullscreen;
	apply_rules(t);
	floating = t->floating;
	fullscreen = t->fullscreen;
	t->floating = t->fullscreen = false;
	if (floating)
		toplevel_set_floating(t, true);
	if (fullscreen)
		toplevel_set_fullscreen(t, true);

	arrange(o);
	ipc_event_window("window_open", t);
	/* A rule may have sent it to a workspace that isn't showing */
	if (toplevel_visible(t))
		focus(t);
}

static void toplevel_unmap(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, unmap);
	bool was_focused = focused_toplevel() == t;

	if (server.grabbed == t) {
		server.cursor_mode = CURSOR_PASSTHROUGH;
		server.grabbed = NULL;
	}
	t->mapped = false;
	wl_list_remove(&t->link);
	wl_list_remove(&t->focus_link);
	wlr_scene_node_set_enabled(&t->scene->node, false);

	ipc_event_window("window_close", t);
	arrange(t->output);
	if (was_focused)
		focus(focus_top(t->output));
	pointer_refocus();
}

static void toplevel_set_title(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, set_title);
	if (t->mapped)
		ipc_event_window("window_title", t);
}

static void toplevel_set_app_id(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, set_app_id);
	if (t->mapped)
		ipc_event_window("window_app_id", t);
}

static void toplevel_destroy(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, destroy);

	wl_list_remove(&t->map.link);
	wl_list_remove(&t->unmap.link);
	wl_list_remove(&t->commit.link);
	wl_list_remove(&t->destroy.link);
	wl_list_remove(&t->request_move.link);
	wl_list_remove(&t->request_resize.link);
	wl_list_remove(&t->request_maximize.link);
	wl_list_remove(&t->request_fullscreen.link);
	wl_list_remove(&t->set_title.link);
	wl_list_remove(&t->set_app_id.link);
	if (t->decoration)
		destroy_decoration(&t->destroy_decoration, NULL);
	wlr_scene_node_destroy(&t->scene->node);
	free(t);
}

static void toplevel_request_move(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_move);
	if (t->floating && !t->fullscreen)
		begin_interactive(t, CURSOR_MOVE, 0);
}

static void toplevel_request_resize(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_resize);
	struct wlr_xdg_toplevel_resize_event *event = data;
	if (t->floating && !t->fullscreen)
		begin_interactive(t, CURSOR_RESIZE, event->edges);
}

static void toplevel_request_maximize(struct wl_listener *listener, void *data) {
	/* Tiling decides sizes; still a configure must be sent in reply */
	struct bliss_toplevel *t = wl_container_of(listener, t, request_maximize);
	if (t->xdg->base->initialized)
		wlr_xdg_surface_schedule_configure(t->xdg->base);
}

static void toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_fullscreen);
	if (t->mapped)
		toplevel_set_fullscreen(t, t->xdg->requested.fullscreen);
	else if (t->xdg->base->initialized)
		wlr_xdg_surface_schedule_configure(t->xdg->base);
}

void xdg_new_toplevel(struct wl_listener *listener, void *data) {
	struct wlr_xdg_toplevel *xdg = data;
	struct bliss_toplevel *t = calloc(1, sizeof(*t));
	if (!t)
		return;
	static uint32_t next_id = 1;
	t->kind = KIND_TOPLEVEL;
	t->xdg = xdg;
	t->id = next_id++;

	t->scene = wlr_scene_tree_create(server.layers[LAYER_TILE]);
	t->scene->node.data = t;
	wlr_scene_node_set_enabled(&t->scene->node, false);
	for (int i = 0; i < 4; i++)
		t->border[i] = wlr_scene_rect_create(t->scene, 0, 0, config.border_inactive);
	t->surface = wlr_scene_xdg_surface_create(t->scene, xdg->base);
	xdg->base->data = t->surface;

	t->map.notify = toplevel_map;
	wl_signal_add(&xdg->base->surface->events.map, &t->map);
	t->unmap.notify = toplevel_unmap;
	wl_signal_add(&xdg->base->surface->events.unmap, &t->unmap);
	t->commit.notify = toplevel_commit;
	wl_signal_add(&xdg->base->surface->events.commit, &t->commit);
	t->destroy.notify = toplevel_destroy;
	wl_signal_add(&xdg->events.destroy, &t->destroy);
	t->request_move.notify = toplevel_request_move;
	wl_signal_add(&xdg->events.request_move, &t->request_move);
	t->request_resize.notify = toplevel_request_resize;
	wl_signal_add(&xdg->events.request_resize, &t->request_resize);
	t->request_maximize.notify = toplevel_request_maximize;
	wl_signal_add(&xdg->events.request_maximize, &t->request_maximize);
	t->request_fullscreen.notify = toplevel_request_fullscreen;
	wl_signal_add(&xdg->events.request_fullscreen, &t->request_fullscreen);
	t->set_title.notify = toplevel_set_title;
	wl_signal_add(&xdg->events.set_title, &t->set_title);
	t->set_app_id.notify = toplevel_set_app_id;
	wl_signal_add(&xdg->events.set_app_id, &t->set_app_id);
}

static void popup_commit(struct wl_listener *listener, void *data) {
	struct bliss_popup *p = wl_container_of(listener, p, commit);
	if (!p->xdg->base->initial_commit)
		return;

	/* Keep menus on screen: constrain to the output, in the root surface's
	 * local coordinates */
	struct wlr_scene_tree *tree = p->xdg->base->data;
	enum node_kind kind;
	void *owner = owner_from_node(&tree->node, &kind);
	struct bliss_output *o = NULL;
	struct wlr_scene_node *origin = NULL;
	if (owner && kind == KIND_TOPLEVEL) {
		struct bliss_toplevel *t = owner;
		o = t->output;
		origin = &t->surface->node;
	} else if (owner && kind == KIND_LAYER) {
		struct bliss_layer *l = owner;
		o = l->output;
		origin = &l->popups->node;
	}
	if (o) {
		struct wlr_box box = o->box;
		int lx, ly;
		wlr_scene_node_coords(origin, &lx, &ly);
		box.x -= lx;
		box.y -= ly;
		wlr_xdg_popup_unconstrain_from_box(p->xdg, &box);
	}
	wlr_xdg_surface_schedule_configure(p->xdg->base);
}

static void popup_destroy(struct wl_listener *listener, void *data) {
	struct bliss_popup *p = wl_container_of(listener, p, destroy);
	wl_list_remove(&p->commit.link);
	wl_list_remove(&p->destroy.link);
	free(p);
}

void popup_create(struct wlr_xdg_popup *xdg_popup, struct wlr_scene_tree *parent) {
	struct bliss_popup *p = calloc(1, sizeof(*p));
	if (!p)
		return;
	p->xdg = xdg_popup;
	xdg_popup->base->data = wlr_scene_xdg_surface_create(parent, xdg_popup->base);

	p->commit.notify = popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &p->commit);
	p->destroy.notify = popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &p->destroy);
}

void xdg_new_popup(struct wl_listener *listener, void *data) {
	struct wlr_xdg_popup *xdg_popup = data;
	/* Layer-shell popups arrive parentless here; layer.c picks them up
	 * once the layer surface claims them */
	struct wlr_xdg_surface *parent = xdg_popup->parent ?
		wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent) : NULL;
	if (!parent || !parent->data)
		return;
	popup_create(xdg_popup, parent->data);
}
