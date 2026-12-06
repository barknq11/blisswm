#include <stdlib.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>

#include "blisswm.h"

/* The smaller protocols a daily desktop needs, in one place. Each section
 * is independent; the rest of blisswm only calls the hooks at the bottom
 * of each. */

static struct wlr_pointer_constraints_v1 *constraints;
static struct wlr_pointer_constraint_v1 *active_constraint;
static struct wlr_relative_pointer_manager_v1 *relative_pointer;
static struct wlr_idle_notifier_v1 *idle_notifier;
static struct wlr_idle_inhibit_manager_v1 *idle_inhibit;
static struct wlr_xdg_activation_v1 *activation;
static struct wlr_foreign_toplevel_manager_v1 *foreign_mgr;
static struct wlr_ext_foreign_toplevel_list_v1 *ext_foreign_list;
static struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1 *window_capture;
static struct wlr_session_lock_manager_v1 *lock_mgr;
static struct wlr_tearing_control_manager_v1 *tearing_mgr;

static struct wl_listener new_constraint, new_inhibitor, request_activate, new_lock;
static struct wl_listener window_capture_request;
static struct wl_listener lock_new_surface, lock_unlock, lock_destroy;

/* Show a window wherever it is: switch its output to its workspace first */
static void activate_toplevel(struct bliss_toplevel *t) {
	if (!t->mapped || t->unmanaged || !t->output)
		return;
	struct bliss_output *o = t->output;
	if (t->workspace == SCRATCH_HIDDEN) {
		scratchpad_show(t);
		return;
	}
	if (o->workspace != t->workspace) {
		o->workspace = t->workspace;
		arrange(o);
		ipc_event_workspace(o);
	}
	focus(t);
}

static struct bliss_toplevel *toplevel_for_surface(struct wlr_surface *surface) {
	if (!surface)
		return NULL;
	surface = wlr_surface_get_root_surface(surface);
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (toplevel_surface(t) == surface)
			return t;
	return NULL;
}

/* ---- pointer constraints and relative motion (mouse-look in games) ---- */

struct constraint {
	struct wlr_pointer_constraint_v1 *constraint;
	struct wl_listener destroy;
};

/* A locked pointer can say where the cursor should reappear */
static void warp_to_hint(struct wlr_pointer_constraint_v1 *c) {
	if (c->type != WLR_POINTER_CONSTRAINT_V1_LOCKED || !c->current.cursor_hint.enabled ||
			server.seat->pointer_state.focused_surface != c->surface)
		return;
	/* Surface origin in layout coordinates, from the last position we sent */
	double ox = server.cursor->x - server.seat->pointer_state.sx;
	double oy = server.cursor->y - server.seat->pointer_state.sy;
	wlr_cursor_warp(server.cursor, NULL, ox + c->current.cursor_hint.x,
		oy + c->current.cursor_hint.y);
	wlr_seat_pointer_warp(server.seat, c->current.cursor_hint.x, c->current.cursor_hint.y);
}

static void constraint_set_active(struct wlr_pointer_constraint_v1 *c) {
	struct wlr_pointer_constraint_v1 *old = active_constraint;
	if (old == c)
		return;
	/* Set first: deactivating a oneshot constraint destroys it */
	active_constraint = c;
	if (old)
		wlr_pointer_constraint_v1_send_deactivated(old);
	if (c)
		wlr_pointer_constraint_v1_send_activated(c);
}

static void constraint_destroy(struct wl_listener *listener, void *data) {
	struct constraint *c = wl_container_of(listener, c, destroy);
	if (active_constraint == c->constraint) {
		warp_to_hint(c->constraint);
		active_constraint = NULL;
	}
	wl_list_remove(&c->destroy.link);
	free(c);
}

static void handle_new_constraint(struct wl_listener *listener, void *data) {
	struct wlr_pointer_constraint_v1 *wc = data;
	struct constraint *c = calloc(1, sizeof(*c));
	if (!c)
		return;
	c->constraint = wc;
	c->destroy.notify = constraint_destroy;
	wl_signal_add(&wc->events.destroy, &c->destroy);
	if (wc->surface == server.seat->pointer_state.focused_surface)
		constraint_set_active(wc);
}

/* Pointer focus moved: the new surface's constraint (if any) takes over */
void pointer_constraint_focus(struct wlr_surface *surface) {
	constraint_set_active(surface ?
		wlr_pointer_constraints_v1_constraint_for_surface(constraints, surface, server.seat) :
		NULL);
}

/* Relative motion goes out raw first, so games get every count; then the
 * cursor moves, unless a constraint confines or locks it */
void pointer_motion(struct wlr_pointer *pointer, uint32_t time_msec,
		double dx, double dy, double unaccel_dx, double unaccel_dy) {
	wlr_relative_pointer_manager_v1_send_relative_motion(relative_pointer, server.seat,
		(uint64_t)time_msec * 1000, dx, dy, unaccel_dx, unaccel_dy);

	struct wlr_pointer_constraint_v1 *c = active_constraint;
	if (c && server.cursor_mode == CURSOR_PASSTHROUGH &&
			c->surface == server.seat->pointer_state.focused_surface) {
		if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED)
			return;
		double sx = server.seat->pointer_state.sx, sy = server.seat->pointer_state.sy;
		double cx, cy;
		if (wlr_region_confine(&c->region, sx, sy, sx + dx, sy + dy, &cx, &cy)) {
			dx = cx - sx;
			dy = cy - sy;
		}
	}
	wlr_cursor_move(server.cursor, pointer ? &pointer->base : NULL, dx, dy);
}

/* ---- idle: let swayidle know about activity, and videos hold it off ---- */

struct inhibitor {
	struct wlr_idle_inhibitor_v1 *inhibitor;
	struct wl_listener destroy;
	struct wl_list link;
};

static struct wl_list inhibitors = {&inhibitors, &inhibitors};

void idle_activity(void) {
	if (idle_notifier)
		wlr_idle_notifier_v1_notify_activity(idle_notifier, server.seat);
	outputs_wake();
}

/* ---- output power (wlr-output-power-management): idle daemons turn the
 * monitor off and on with it ---- */

static struct wlr_output_power_manager_v1 *power_mgr;
static struct wl_listener power_set_mode;

static void handle_power_set_mode(struct wl_listener *listener, void *data) {
	struct wlr_output_power_v1_set_mode_event *event = data;
	struct bliss_output *o = event->output->data;
	if (o)
		output_set_power(o, event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
}

bool toplevel_inhibits_idle(struct bliss_toplevel *t) {
	struct inhibitor *i;
	wl_list_for_each(i, &inhibitors, link)
		if (toplevel_for_surface(i->inhibitor->surface) == t)
			return true;
	return false;
}

/* An inhibitor only counts while its window is on screen, so a video on a
 * hidden workspace doesn't keep the monitor awake forever. A fullscreen
 * window on screen holds it too, asked or not: a game shouldn't dim or lock
 * because you play it with a controller. */
void idle_update_inhibit(void) {
	/* The same moments decide which games are fullscreen */
	gamemode_update();
	if (!idle_notifier)
		return;
	bool inhibited = false;
	struct inhibitor *i;
	wl_list_for_each(i, &inhibitors, link) {
		struct bliss_toplevel *t = toplevel_for_surface(i->inhibitor->surface);
		if (!t || toplevel_visible(t)) {
			inhibited = true;
			break;
		}
	}
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->fullscreen && toplevel_visible(t))
			inhibited = true;
	wlr_idle_notifier_v1_set_inhibited(idle_notifier, inhibited);
	/* Whoever holds it now stays bright */
	dim_update_all();
}

static void inhibitor_destroy(struct wl_listener *listener, void *data) {
	struct inhibitor *i = wl_container_of(listener, i, destroy);
	wl_list_remove(&i->destroy.link);
	wl_list_remove(&i->link);
	free(i);
	idle_update_inhibit();
}

static void handle_new_inhibitor(struct wl_listener *listener, void *data) {
	struct wlr_idle_inhibitor_v1 *wi = data;
	struct inhibitor *i = calloc(1, sizeof(*i));
	if (!i)
		return;
	i->inhibitor = wi;
	i->destroy.notify = inhibitor_destroy;
	wl_signal_add(&wi->events.destroy, &i->destroy);
	wl_list_insert(&inhibitors, &i->link);
	idle_update_inhibit();
}

/* ---- xdg-activation: a link click raises the browser ---- */

static void handle_request_activate(struct wl_listener *listener, void *data) {
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	struct bliss_toplevel *t = toplevel_for_surface(ev->surface);
	/* wlroots has already checked the token against recent input */
	if (t)
		activate_toplevel(t);
}

/* ---- foreign-toplevel: taskbars and window switchers (rofi -show window) ---- */

static void foreign_handle_activate(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, foreign_activate);
	activate_toplevel(t);
}

static void foreign_handle_close(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, foreign_close);
	toplevel_close(t);
}

static void foreign_handle_fullscreen(struct wl_listener *listener, void *data) {
	struct bliss_toplevel *t = wl_container_of(listener, t, foreign_fullscreen);
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *ev = data;
	if (t->mapped)
		toplevel_set_fullscreen(t, ev->fullscreen);
}

void foreign_toplevel_map(struct bliss_toplevel *t) {
	struct wlr_ext_foreign_toplevel_handle_v1_state state = {
		.title = toplevel_title(t), .app_id = toplevel_app_id(t),
	};
	t->ext_foreign = wlr_ext_foreign_toplevel_handle_v1_create(ext_foreign_list, &state);
	if (t->ext_foreign)
		t->ext_foreign->data = t;

	t->foreign = wlr_foreign_toplevel_handle_v1_create(foreign_mgr);
	if (!t->foreign)
		return;
	t->foreign_activate.notify = foreign_handle_activate;
	wl_signal_add(&t->foreign->events.request_activate, &t->foreign_activate);
	t->foreign_close.notify = foreign_handle_close;
	wl_signal_add(&t->foreign->events.request_close, &t->foreign_close);
	t->foreign_fullscreen.notify = foreign_handle_fullscreen;
	wl_signal_add(&t->foreign->events.request_fullscreen, &t->foreign_fullscreen);
	foreign_toplevel_update(t);
	if (t->output)
		wlr_foreign_toplevel_handle_v1_output_enter(t->foreign, t->output->wlr_output);
}

void foreign_toplevel_unmap(struct bliss_toplevel *t) {
	if (t->ext_foreign) {
		wlr_ext_foreign_toplevel_handle_v1_destroy(t->ext_foreign);
		t->ext_foreign = NULL;
	}
	if (t->foreign) {
		wl_list_remove(&t->foreign_activate.link);
		wl_list_remove(&t->foreign_close.link);
		wl_list_remove(&t->foreign_fullscreen.link);
		wlr_foreign_toplevel_handle_v1_destroy(t->foreign);
		t->foreign = NULL;
	}
}

/* Title, app id or fullscreen changed */
void foreign_toplevel_update(struct bliss_toplevel *t) {
	const char *title = toplevel_title(t) ? toplevel_title(t) : "";
	const char *app_id = toplevel_app_id(t) ? toplevel_app_id(t) : "";
	if (t->ext_foreign) {
		struct wlr_ext_foreign_toplevel_handle_v1_state state = {
			.title = title, .app_id = app_id,
		};
		wlr_ext_foreign_toplevel_handle_v1_update_state(t->ext_foreign, &state);
	}
	if (t->foreign) {
		wlr_foreign_toplevel_handle_v1_set_title(t->foreign, title);
		wlr_foreign_toplevel_handle_v1_set_app_id(t->foreign, app_id);
		wlr_foreign_toplevel_handle_v1_set_fullscreen(t->foreign, t->fullscreen);
	}
}

void foreign_toplevel_activated(struct bliss_toplevel *t, bool activated) {
	if (t->foreign)
		wlr_foreign_toplevel_handle_v1_set_activated(t->foreign, activated);
}

/* ---- session lock: swaylock and friends ---- */

struct lock_surface {
	struct wlr_session_lock_surface_v1 *surface;
	struct wlr_scene_tree *tree;
	struct wl_listener map;
	struct wl_listener destroy;
};

static void lock_set_visible(bool visible) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		wlr_scene_node_set_enabled(&o->lock_bg->node, visible);
}

static void lock_focus_surface(struct wlr_surface *surface) {
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server.seat);
	wlr_seat_keyboard_notify_enter(server.seat, surface, kb ? kb->keycodes : NULL,
		kb ? kb->num_keycodes : 0, kb ? &kb->modifiers : NULL);
}

static void lock_surface_map(struct wl_listener *listener, void *data) {
	struct lock_surface *ls = wl_container_of(listener, ls, map);
	/* The first lock surface to show up gets the keyboard */
	struct wlr_surface *focused = server.seat->keyboard_state.focused_surface;
	if (!focused || !wlr_session_lock_surface_v1_try_from_wlr_surface(focused))
		lock_focus_surface(ls->surface->surface);
	pointer_refocus();
}

static void lock_surface_destroy(struct wl_listener *listener, void *data) {
	struct lock_surface *ls = wl_container_of(listener, ls, destroy);
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->destroy.link);
	wlr_scene_node_destroy(&ls->tree->node);
	free(ls);
}

static void handle_lock_new_surface(struct wl_listener *listener, void *data) {
	struct wlr_session_lock_surface_v1 *surface = data;
	struct bliss_output *o = surface->output ? surface->output->data : NULL;
	struct lock_surface *ls = o ? calloc(1, sizeof(*ls)) : NULL;
	if (!ls)
		return;
	ls->surface = surface;
	ls->tree = wlr_scene_subsurface_tree_create(server.layers[LAYER_LOCK], surface->surface);
	wlr_scene_node_set_position(&ls->tree->node, o->box.x, o->box.y);
	wlr_session_lock_surface_v1_configure(surface, o->box.width, o->box.height);
	ls->map.notify = lock_surface_map;
	wl_signal_add(&surface->surface->events.map, &ls->map);
	ls->destroy.notify = lock_surface_destroy;
	wl_signal_add(&surface->events.destroy, &ls->destroy);
}

static void lock_detach(void) {
	wl_list_remove(&lock_new_surface.link);
	wl_list_remove(&lock_unlock.link);
	wl_list_remove(&lock_destroy.link);
	server.lock = NULL;
}

static void handle_lock_unlock(struct wl_listener *listener, void *data) {
	lock_detach();
	server.locked = false;
	lock_set_visible(false);
	wlr_seat_keyboard_notify_clear_focus(server.seat);
	focus(focus_top(output_focused()));
	pointer_refocus();
	wlr_log(WLR_INFO, "session unlocked");
}

static void handle_lock_destroy(struct wl_listener *listener, void *data) {
	/* Gone without unlocking (crashed or killed): stay locked. Starting the
	 * locker again takes over. */
	lock_detach();
	wlr_log(WLR_ERROR, "lock client went away without unlocking; staying locked");
}

static void handle_new_lock(struct wl_listener *listener, void *data) {
	struct wlr_session_lock_v1 *lock = data;
	if (server.lock) {
		wlr_session_lock_v1_destroy(lock);
		return;
	}
	server.lock = lock;
	server.locked = true;
	overview_close();
	lock_set_visible(true);
	/* Nothing underneath keeps the keyboard or the pointer */
	wlr_seat_keyboard_notify_clear_focus(server.seat);
	wlr_seat_pointer_clear_focus(server.seat);
	if (server.grabbed) {
		server.cursor_mode = CURSOR_PASSTHROUGH;
		server.grabbed = NULL;
	}

	lock_new_surface.notify = handle_lock_new_surface;
	wl_signal_add(&lock->events.new_surface, &lock_new_surface);
	lock_unlock.notify = handle_lock_unlock;
	wl_signal_add(&lock->events.unlock, &lock_unlock);
	lock_destroy.notify = handle_lock_destroy;
	wl_signal_add(&lock->events.destroy, &lock_destroy);
	wlr_session_lock_v1_send_locked(lock);
	wlr_log(WLR_INFO, "session locked");
}

void lock_output_added(struct bliss_output *o) {
	o->lock_bg = wlr_scene_rect_create(server.layers[LAYER_LOCK], 0, 0,
		(float[4]){0.05f, 0.05f, 0.05f, 1.0f});
	wlr_scene_node_lower_to_bottom(&o->lock_bg->node);
	wlr_scene_node_set_enabled(&o->lock_bg->node, server.locked);
}

/* ---- tearing: lowest latency for fullscreen games ---- */

/* Tear only for a fullscreen game that asks for it (or a rule says so),
 * and only if the config allows it at all */
bool output_wants_tearing(struct bliss_output *o) {
	if (!config.allow_tearing || server.locked)
		return false;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t->output != o || !t->fullscreen || !toplevel_visible(t))
			continue;
		if (t->tearing)
			return true;
		struct wlr_surface *s = toplevel_surface(t);
		return s && wlr_tearing_control_manager_v1_surface_hint_from_surface(tearing_mgr, s) ==
			WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC;
	}
	return false;
}

/* ---- window capture ---- */

/* Sharing one window (the portal's "window" tab): record its surface tree,
 * without our border, wherever it is and even when it's covered */
static void handle_window_capture_request(struct wl_listener *listener, void *data) {
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *req = data;
	struct bliss_toplevel *t = req->toplevel_handle->data;
	if (!t || !t->surface)
		return;
	struct wlr_ext_image_capture_source_v1 *source =
		wlr_ext_image_capture_source_v1_create_with_scene_node(&t->surface->node,
			wl_display_get_event_loop(server.display), server.allocator, server.renderer);
	if (source)
		wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(req, source);
}

/* ---- setup ---- */

void protocols_init(void) {
	struct wl_display *d = server.display;

	constraints = wlr_pointer_constraints_v1_create(d);
	new_constraint.notify = handle_new_constraint;
	wl_signal_add(&constraints->events.new_constraint, &new_constraint);
	relative_pointer = wlr_relative_pointer_manager_v1_create(d);

	idle_notifier = wlr_idle_notifier_v1_create(d);
	idle_inhibit = wlr_idle_inhibit_v1_create(d);
	new_inhibitor.notify = handle_new_inhibitor;
	wl_signal_add(&idle_inhibit->events.new_inhibitor, &new_inhibitor);

	activation = wlr_xdg_activation_v1_create(d);
	request_activate.notify = handle_request_activate;
	wl_signal_add(&activation->events.request_activate, &request_activate);

	foreign_mgr = wlr_foreign_toplevel_manager_v1_create(d);
	ext_foreign_list = wlr_ext_foreign_toplevel_list_v1_create(d, 1);
	window_capture = wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(d, 1);
	window_capture_request.notify = handle_window_capture_request;
	wl_signal_add(&window_capture->events.new_request, &window_capture_request);

	lock_mgr = wlr_session_lock_manager_v1_create(d);
	new_lock.notify = handle_new_lock;
	wl_signal_add(&lock_mgr->events.new_lock, &new_lock);

	tearing_mgr = wlr_tearing_control_manager_v1_create(d, 1);

	power_mgr = wlr_output_power_manager_v1_create(d);
	power_set_mode.notify = handle_power_set_mode;
	wl_signal_add(&power_mgr->events.set_mode, &power_set_mode);
}

void protocols_finish(void) {
	wl_list_remove(&new_constraint.link);
	wl_list_remove(&new_inhibitor.link);
	wl_list_remove(&request_activate.link);
	wl_list_remove(&new_lock.link);
	wl_list_remove(&window_capture_request.link);
	wl_list_remove(&power_set_mode.link);
	if (server.lock)
		lock_detach();
}
