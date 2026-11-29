#include "blisswm.h"

/* Everything the rest of blisswm asks of a window, for both kinds. X11
 * windows live in layout coordinates and have no CSD geometry offset. */

struct wlr_surface *toplevel_surface(struct bliss_toplevel *t) {
	return t->x11 ? t->xwayland->surface : t->xdg->base->surface;
}

const char *toplevel_app_id(struct bliss_toplevel *t) {
	return t->x11 ? t->xwayland->class : t->xdg->app_id;
}

const char *toplevel_title(struct bliss_toplevel *t) {
	return t->x11 ? t->xwayland->title : t->xdg->title;
}

struct wlr_box toplevel_geometry(struct bliss_toplevel *t) {
	if (t->x11)
		return (struct wlr_box){0, 0, t->xwayland->width, t->xwayland->height};
	return t->xdg->base->geometry;
}

/* Inner box (inside the borders), layout coordinates */
void toplevel_configure(struct bliss_toplevel *t, int x, int y, int width, int height) {
	if (t->x11)
		wlr_xwayland_surface_configure(t->xwayland, x, y, width, height);
	else
		wlr_xdg_toplevel_set_size(t->xdg, width, height);
}

void toplevel_set_activated(struct bliss_toplevel *t, bool activated) {
	if (t->x11) {
		wlr_xwayland_surface_activate(t->xwayland, activated);
		if (activated)
			wlr_xwayland_surface_restack(t->xwayland, NULL, XCB_STACK_MODE_ABOVE);
	} else {
		wlr_xdg_toplevel_set_activated(t->xdg, activated);
	}
}

void toplevel_send_fullscreen(struct bliss_toplevel *t, bool fullscreen) {
	if (t->x11)
		wlr_xwayland_surface_set_fullscreen(t->xwayland, fullscreen);
	else
		wlr_xdg_toplevel_set_fullscreen(t->xdg, fullscreen);
}

void toplevel_close(struct bliss_toplevel *t) {
	if (t->x11)
		wlr_xwayland_surface_close(t->xwayland);
	else
		wlr_xdg_toplevel_send_close(t->xdg);
}

bool toplevel_wants_fullscreen(struct bliss_toplevel *t) {
	return t->x11 ? t->xwayland->fullscreen : t->xdg->requested.fullscreen;
}

/* A dialog or other window that belongs to another */
bool toplevel_is_transient(struct bliss_toplevel *t) {
	if (!t->x11)
		return t->xdg->parent != NULL;
	return t->xwayland->parent || t->xwayland->modal;
}

bool toplevel_wants_floating(struct bliss_toplevel *t) {
	if (!t->x11) {
		struct wlr_xdg_toplevel_state *s = &t->xdg->current;
		if (t->xdg->parent)
			return true;
		/* Fixed-size windows (dialogs, splash screens) don't tile well */
		return s->min_width > 0 && s->min_height > 0 &&
			s->min_width == s->max_width && s->min_height == s->max_height;
	}

	struct wlr_xwayland_surface *x = t->xwayland;
	if (x->modal || x->parent)
		return true;
	static const enum wlr_xwayland_net_wm_window_type floating_types[] = {
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR,
		WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH,
	};
	for (size_t i = 0; i < LENGTH(floating_types); i++)
		if (wlr_xwayland_surface_has_window_type(x, floating_types[i]))
			return true;
	xcb_size_hints_t *h = x->size_hints;
	return h && h->min_width > 0 && h->min_height > 0 &&
		h->min_width == h->max_width && h->min_height == h->max_height;
}
