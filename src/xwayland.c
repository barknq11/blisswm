#include <stdlib.h>
#include <wlr/util/log.h>
#include <wlr/xcursor.h>

#include "blisswm.h"

/* X11 apps (Steam, many games) through Xwayland. Managed windows tile like
 * any other; override-redirect ones (menus, tooltips) go where X asks. */

static void unmanaged_place(struct bliss_toplevel *t) {
	wlr_scene_node_set_position(&t->scene->node, t->xwayland->x, t->xwayland->y);
}

static void x11_map(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, map);
	struct wlr_xwayland_surface *x = t->xwayland;

	t->surface = wlr_scene_subsurface_tree_create(t->scene, x->surface);

	if (t->unmanaged) {
		t->mapped = true;
		unmanaged_place(t);
		wlr_scene_node_set_enabled(&t->scene->node, true);
		if (wlr_xwayland_surface_override_redirect_wants_focus(x)) {
			struct wlr_keyboard *kb = wlr_seat_get_keyboard(server.seat);
			wlr_seat_keyboard_notify_enter(server.seat, x->surface,
				kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0,
				kb ? &kb->modifiers : NULL);
		}
		return;
	}
	toplevel_mapped(t);
}

static void x11_unmap(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, unmap);

	if (t->unmanaged) {
		t->mapped = false;
		wlr_scene_node_set_enabled(&t->scene->node, false);
		if (server.seat->keyboard_state.focused_surface == t->xwayland->surface)
			focus(focus_top(output_focused()));
	} else {
		toplevel_unmapped(t);
	}
	/* The surface can be swapped before the next map, so rebuild it then */
	wlr_scene_node_destroy(&t->surface->node);
	t->surface = NULL;
}

static void x11_associate(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, associate);
	struct wlr_surface *surface = t->xwayland->surface;
	t->map.notify = x11_map;
	wl_signal_add(&surface->events.map, &t->map);
	t->unmap.notify = x11_unmap;
	wl_signal_add(&surface->events.unmap, &t->unmap);
}

static void x11_dissociate(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, dissociate);
	wl_list_remove(&t->map.link);
	wl_list_remove(&t->unmap.link);
}

static void x11_request_configure(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;

	/* Before mapping, and for menus and floating windows, the client
	 * decides. Tiled windows get told their tile again. */
	if (!t->mapped || t->unmanaged) {
		wlr_xwayland_surface_configure(t->xwayland, ev->x, ev->y, ev->width, ev->height);
		if (t->unmanaged)
			wlr_scene_node_set_position(&t->scene->node, ev->x, ev->y);
		return;
	}
	if (!t->fullscreen && toplevel_covers_output(t, ev->width, ev->height)) {
		/* Went borderless after it opened */
		t->fullscreen_by_size = true;
		toplevel_set_fullscreen(t, true);
		return;
	}
	if (t->fullscreen && t->fullscreen_by_size &&
			!toplevel_covers_output(t, ev->width, ev->height)) {
		/* And back to a window: float it at the size it asked for */
		t->fullscreen_by_size = false;
		int bw = config.border;
		t->float_geom = (struct wlr_box){ev->x - bw, ev->y - bw,
			ev->width + 2 * bw, ev->height + 2 * bw};
		toplevel_set_fullscreen(t, false);
		if (!t->floating)
			toplevel_set_floating(t, true);
		toplevel_resize(t, t->float_geom);
		return;
	}
	if (t->floating && !t->fullscreen) {
		int bw = config.border;
		t->float_geom = (struct wlr_box){ev->x - bw, ev->y - bw,
			ev->width + 2 * bw, ev->height + 2 * bw};
		toplevel_resize(t, t->float_geom);
		return;
	}
	toplevel_resize(t, t->geom);
}

static void x11_request_activate(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_activate);
	if (t->mapped && !t->unmanaged)
		focus(t);
}

static void x11_request_fullscreen(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_fullscreen);
	if (t->mapped && !t->unmanaged) {
		t->fullscreen_by_size = false;
		toplevel_set_fullscreen(t, t->xwayland->fullscreen);
	}
}

static void x11_request_move(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_move);
	if (t->mapped && !t->unmanaged && t->floating && !t->fullscreen)
		begin_interactive(t, CURSOR_MOVE, 0);
}

static void x11_request_resize(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, request_resize);
	struct wlr_xwayland_resize_event *ev = data;
	if (t->mapped && !t->unmanaged && t->floating && !t->fullscreen)
		begin_interactive(t, CURSOR_RESIZE, ev->edges);
}

static void x11_set_title(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, set_title);
	if (t->mapped && !t->unmanaged) {
		foreign_toplevel_update(t);
		ipc_event_window("window_title", t);
	}
}

static void x11_set_class(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, set_app_id);
	if (t->mapped && !t->unmanaged) {
		foreign_toplevel_update(t);
		ipc_event_window("window_app_id", t);
	}
}

static void x11_destroy(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, destroy);
	if (t->xwayland->surface) {
		/* Destroyed while still associated */
		wl_list_remove(&t->map.link);
		wl_list_remove(&t->unmap.link);
	}
	wl_list_remove(&t->destroy.link);
	wl_list_remove(&t->associate.link);
	wl_list_remove(&t->dissociate.link);
	wl_list_remove(&t->request_configure.link);
	wl_list_remove(&t->request_activate.link);
	wl_list_remove(&t->request_fullscreen.link);
	wl_list_remove(&t->request_move.link);
	wl_list_remove(&t->request_resize.link);
	wl_list_remove(&t->set_title.link);
	wl_list_remove(&t->set_app_id.link);
	wlr_scene_node_destroy(&t->scene->node);
	free(t);
}

static void new_x11_surface(struct wl_listener *listener, void *data) {
	struct wlr_xwayland_surface *x = data;
	struct bliss_toplevel *t = calloc(1, sizeof(*t));
	if (!t)
		return;
	static uint32_t next_id = 1u << 31; /* apart from xdg ids */
	t->kind = KIND_TOPLEVEL;
	t->cfact = 1.0f;
	t->alpha = 1.0f;
	t->x11 = true;
	t->xwayland = x;
	t->id = next_id++;
	t->unmanaged = x->override_redirect;

	/* Menus and tooltips float above everything, without borders */
	t->scene = wlr_scene_tree_create(server.layers[t->unmanaged ? LAYER_POPUP : LAYER_TILE]);
	t->scene->node.data = t;
	wlr_scene_node_set_enabled(&t->scene->node, false);
	for (int i = 0; i < 4; i++) {
		t->border[i] = wlr_scene_rect_create(t->scene, 0, 0, config.border_inactive);
		if (t->unmanaged)
			wlr_scene_node_set_enabled(&t->border[i]->node, false);
	}
	effects_toplevel_create(t);

	t->destroy.notify = x11_destroy;
	wl_signal_add(&x->events.destroy, &t->destroy);
	t->associate.notify = x11_associate;
	wl_signal_add(&x->events.associate, &t->associate);
	t->dissociate.notify = x11_dissociate;
	wl_signal_add(&x->events.dissociate, &t->dissociate);
	t->request_configure.notify = x11_request_configure;
	wl_signal_add(&x->events.request_configure, &t->request_configure);
	t->request_activate.notify = x11_request_activate;
	wl_signal_add(&x->events.request_activate, &t->request_activate);
	t->request_fullscreen.notify = x11_request_fullscreen;
	wl_signal_add(&x->events.request_fullscreen, &t->request_fullscreen);
	t->request_move.notify = x11_request_move;
	wl_signal_add(&x->events.request_move, &t->request_move);
	t->request_resize.notify = x11_request_resize;
	wl_signal_add(&x->events.request_resize, &t->request_resize);
	t->set_title.notify = x11_set_title;
	wl_signal_add(&x->events.set_title, &t->set_title);
	t->set_app_id.notify = x11_set_class;
	wl_signal_add(&x->events.set_class, &t->set_app_id);
}

/* X clients draw this cursor over their windows until they set one */
void xwayland_update_cursor(void) {
	if (!server.xwayland || !server.xwayland->server || !server.xwayland_up)
		return;
	struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(server.cursor_mgr, "default", 1);
	if (xc)
		wlr_xwayland_set_cursor(server.xwayland, wlr_xcursor_image_get_buffer(xc->images[0]),
			xc->images[0]->hotspot_x, xc->images[0]->hotspot_y);
}

static void xwayland_ready(struct wl_listener *listener, void *data) {
	wlr_xwayland_set_seat(server.xwayland, server.seat);
	server.xwayland_up = true;
	xwayland_update_cursor();
	wlr_log(WLR_INFO, "xwayland ready on DISPLAY=%s", server.xwayland->display_name);
}

void xwayland_init(void) {
	/* Lazy: Xwayland only starts when the first X client connects */
	server.xwayland = wlr_xwayland_create(server.display, server.compositor, true);
	if (!server.xwayland) {
		wlr_log(WLR_ERROR, "xwayland failed to start; X11 apps won't run");
		unsetenv("DISPLAY");
		return;
	}
	server.xwayland_ready.notify = xwayland_ready;
	wl_signal_add(&server.xwayland->events.ready, &server.xwayland_ready);
	server.new_xwayland_surface.notify = new_x11_surface;
	wl_signal_add(&server.xwayland->events.new_surface, &server.new_xwayland_surface);
	setenv("DISPLAY", server.xwayland->display_name, true);
}

void xwayland_finish(void) {
	if (!server.xwayland)
		return;
	wl_list_remove(&server.xwayland_ready.link);
	wl_list_remove(&server.new_xwayland_surface.link);
	wlr_xwayland_destroy(server.xwayland);
	server.xwayland = NULL;
}
