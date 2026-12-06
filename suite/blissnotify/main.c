#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "../common/ipc.h"
#include "cursor-shape-v1-client-protocol.h"
#include "notify.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"

/* blissnotify: the blisswm suite's notification daemon.
 *
 * `blissnotify` runs it; `blissnotify dnd [on|off|toggle]`, `restore`,
 * `dismiss` and `clear` talk to the running one. */

struct notify notify;

static int expiry_fd = -1;

uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Wake at the next expiry */
void timers_update(void) {
	uint64_t next = 0;
	struct notification *n;
	wl_list_for_each(n, &notify.shown, link)
		if (n->expires && (!next || n->expires < next))
			next = n->expires;
	struct itimerspec spec = {0};
	if (next) {
		spec.it_value.tv_sec = next / 1000;
		spec.it_value.tv_nsec = (next % 1000) * 1000000;
	}
	timerfd_settime(expiry_fd, TFD_TIMER_ABSTIME, &spec, NULL);
}

/* ---- the surface ---- */

static void render(void);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	wl_callback_destroy(cb);
	notify.frame = NULL;
	if (notify.dirty || popups_animating())
		render();
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer,
		uint32_t serial, uint32_t width, uint32_t height) {
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	notify.configured = true;
	render();
}

static void destroy_surface(void);

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	destroy_surface();
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static void create_surface(int height) {
	notify.surface = wl_compositor_create_surface(notify.compositor);
	/* Overlay: critical ones show over fullscreen windows too */
	notify.layer = zwlr_layer_shell_v1_get_layer_surface(notify.layer_shell, notify.surface,
		NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "blissnotify");
	zwlr_layer_surface_v1_add_listener(notify.layer, &layer_listener, NULL);
	zwlr_layer_surface_v1_set_anchor(notify.layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	/* The right margin is inside the surface, so popups slide in from the
	 * very edge; below the bar, since it reserves its space */
	zwlr_layer_surface_v1_set_margin(notify.layer, MARGIN, 0, 0, 0);
	notify.width = POPUP_WIDTH + MARGIN;
	notify.height = height;
	zwlr_layer_surface_v1_set_size(notify.layer, notify.width, notify.height);
	notify.configured = false;
	wl_surface_commit(notify.surface);
}

static void destroy_surface(void) {
	if (notify.frame)
		wl_callback_destroy(notify.frame);
	notify.frame = NULL;
	for (int i = 0; i < 2; i++)
		buffer_destroy(&notify.buffers[i]);
	if (notify.layer)
		zwlr_layer_surface_v1_destroy(notify.layer);
	if (notify.surface)
		wl_surface_destroy(notify.surface);
	notify.layer = NULL;
	notify.surface = NULL;
	notify.configured = false;
}

static void render(void) {
	int total;
	popups_layout(&total);
	if (total <= 0 && !popups_animating()) {
		/* Nothing left: the surface goes until the next one */
		destroy_surface();
		notify.dirty = false;
		return;
	}
	if (!notify.surface) {
		create_surface(total);
		notify.dirty = true;
		return; /* drawn once it's configured */
	}
	if (!notify.configured || notify.frame) {
		notify.dirty = true;
		return;
	}
	/* Grow at once; shrink only when everything has settled, so a glide
	 * doesn't resize the surface every frame */
	if (total > notify.height || (total < notify.height && !popups_animating())) {
		notify.height = total;
		zwlr_layer_surface_v1_set_size(notify.layer, notify.width, notify.height);
		wl_surface_commit(notify.surface);
		notify.configured = false;
		notify.dirty = true;
		return;
	}

	struct buffer *b = buffer_pick(notify.shm, notify.buffers, notify.width, notify.height);
	if (!b) {
		notify.dirty = true;
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	popups_draw(cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);

	struct wl_region *region = wl_compositor_create_region(notify.compositor);
	popups_input_region(region);
	wl_surface_set_input_region(notify.surface, region);
	wl_region_destroy(region);

	wl_surface_attach(notify.surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(notify.surface, 0, 0, b->width, b->height);
	notify.frame = wl_surface_frame(notify.surface);
	wl_callback_add_listener(notify.frame, &frame_listener, NULL);
	wl_surface_commit(notify.surface);
	b->busy = true;
	notify.dirty = false;
}

void notify_redraw(void) {
	notify.dirty = true;
	if (!notify.frame)
		render();
}

/* ---- activation tokens: so the app can raise itself on a click ---- */

struct pending_action {
	uint32_t id;
	char *key;
};

static void token_done(void *data, struct xdg_activation_token_v1 *token, const char *value) {
	struct pending_action *p = data;
	dbus_action_invoked(p->id, p->key, value);
	xdg_activation_token_v1_destroy(token);
	free(p->key);
	free(p);
}

static const struct xdg_activation_token_v1_listener token_listener = {.done = token_done};

void request_activation(struct notification *n, const char *action) {
	if (!notify.activation || !notify.surface) {
		dbus_action_invoked(n->id, action, NULL);
		return;
	}
	struct pending_action *p = calloc(1, sizeof(*p));
	if (!p)
		return;
	p->id = n->id;
	p->key = strdup(action);
	struct xdg_activation_token_v1 *token =
		xdg_activation_v1_get_activation_token(notify.activation);
	xdg_activation_token_v1_add_listener(token, &token_listener, p);
	xdg_activation_token_v1_set_serial(token, notify.last_serial, notify.seat);
	xdg_activation_token_v1_set_surface(token, notify.surface);
	if (n->desktop_entry)
		xdg_activation_token_v1_set_app_id(token, n->desktop_entry);
	xdg_activation_token_v1_commit(token);
}

/* ---- pointer ---- */

static void set_hovered(struct notification *n) {
	if (n == notify.hovered)
		return;
	uint64_t now = now_ms();
	/* Time stands still under the pointer */
	struct notification *old = notify.hovered;
	if (old && old->timeout && !old->expires && !old->closing)
		old->expires = now + (old->remaining > 1000 ? old->remaining : 1000);
	if (n && n->expires) {
		n->remaining = n->expires > now ? n->expires - now : 0;
		n->expires = 0;
	}
	notify.hovered = n;
	timers_update();
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
	notify.pointer_inside = true;
	notify.pointer_x = wl_fixed_to_double(x);
	notify.pointer_y = wl_fixed_to_double(y);
	notify.last_serial = serial;
	if (notify.cursor_device)
		wp_cursor_shape_device_v1_set_shape(notify.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
	set_hovered(popup_at(notify.pointer_x, notify.pointer_y));
	notify_redraw();
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface) {
	notify.pointer_inside = false;
	set_hovered(NULL);
	notify_redraw();
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
		wl_fixed_t x, wl_fixed_t y) {
	notify.pointer_x = wl_fixed_to_double(x);
	notify.pointer_y = wl_fixed_to_double(y);
	set_hovered(popup_at(notify.pointer_x, notify.pointer_y));
	notify_redraw(); /* buttons light up under it */
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
		uint32_t time, uint32_t button, uint32_t state) {
	if (state != WL_POINTER_BUTTON_STATE_PRESSED)
		return;
	notify.last_serial = serial;
	struct notification *n = popup_at(notify.pointer_x, notify.pointer_y);
	if (n)
		popup_click(n, notify.pointer_x, notify.pointer_y, button);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
		wl_fixed_t value) {}
static void pointer_frame(void *data, struct wl_pointer *p) {}
static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source) {}
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {}
static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d) {}

static const struct wl_pointer_listener pointer_listener = {
	.enter = pointer_enter,
	.leave = pointer_leave,
	.motion = pointer_motion,
	.button = pointer_button,
	.axis = pointer_axis,
	.frame = pointer_frame,
	.axis_source = pointer_axis_source,
	.axis_stop = pointer_axis_stop,
	.axis_discrete = pointer_axis_discrete,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
	bool has = caps & WL_SEAT_CAPABILITY_POINTER;
	if (has && !notify.pointer) {
		notify.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(notify.pointer, &pointer_listener, NULL);
		if (notify.cursor_shape)
			notify.cursor_device = wp_cursor_shape_manager_v1_get_pointer(
				notify.cursor_shape, notify.pointer);
	} else if (!has && notify.pointer) {
		if (notify.cursor_device)
			wp_cursor_shape_device_v1_destroy(notify.cursor_device);
		notify.cursor_device = NULL;
		wl_pointer_release(notify.pointer);
		notify.pointer = NULL;
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	if (!strcmp(interface, wl_compositor_interface.name))
		notify.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	else if (!strcmp(interface, wl_shm_interface.name))
		notify.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name))
		notify.layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
			version < 4 ? version : 4);
	else if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name))
		notify.cursor_shape = wl_registry_bind(registry, name,
			&wp_cursor_shape_manager_v1_interface, 1);
	else if (!strcmp(interface, xdg_activation_v1_interface.name))
		notify.activation = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
	else if (!strcmp(interface, wl_seat_interface.name) && !notify.seat) {
		notify.seat = wl_registry_bind(registry, name, &wl_seat_interface,
			version < 5 ? version : 5);
		wl_seat_add_listener(notify.seat, &seat_listener, NULL);
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- blisswm: theme, and quiet while a fullscreen window has focus ---- */

static int ipc_fd = -1;
static struct bliss_events events;
static bool need_theme, need_focus;

static void check_fullscreen(void) {
	struct json *reply = bliss_request("get focused");
	bool fullscreen = json_bool(json_get(json_get(reply, "result"), "fullscreen"), false);
	json_free(reply);
	if (fullscreen != notify.dnd_fullscreen) {
		notify.dnd_fullscreen = fullscreen;
		/* A game went fullscreen: clear the screen for it */
		if (fullscreen) {
			notify.nmissed = 0;
			struct notification *n;
			wl_list_for_each(n, &notify.shown, link)
				if (n->urgency < 2)
					notification_close(n, CLOSE_EXPIRED);
		} else {
			notify_fullscreen_ended();
		}
	}
}

static void handle_event(struct json *event, void *data) {
	const char *name = json_str(json_get(event, "event"), "");
	if (!strcmp(name, "reload"))
		need_theme = true;
	else
		need_focus = true;
}

static void ipc_connect(void) {
	ipc_fd = bliss_subscribe("focus window reload");
	theme_load(&notify.theme);
	if (ipc_fd >= 0)
		check_fullscreen();
}

static void handle_signal(int sig) {
	notify.running = false;
}

int main(int argc, char *argv[]) {
	if (argc > 1) {
		if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
			printf("usage: blissnotify [dnd [on|off|toggle] | restore | dismiss | clear]\n"
				"Without arguments, runs the notification daemon.\n");
			return 0;
		}
		return dbus_client(argc, argv);
	}

	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {.sa_handler = handle_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	wl_list_init(&notify.shown);
	wl_list_init(&notify.history);
	notify.display = wl_display_connect(NULL);
	if (!notify.display) {
		fprintf(stderr, "blissnotify: can't connect to a Wayland compositor\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(notify.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(notify.display);
	if (!notify.compositor || !notify.shm || !notify.layer_shell) {
		fprintf(stderr, "blissnotify: the compositor doesn't support layer-shell\n");
		return 1;
	}

	expiry_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	int bus_fd = dbus_init();
	if (bus_fd < 0)
		return 1;
	ipc_connect();

	notify.running = true;
	while (notify.running) {
		dbus_dispatch();
		while (wl_display_prepare_read(notify.display) != 0)
			wl_display_dispatch_pending(notify.display);
		wl_display_flush(notify.display);

		struct pollfd fds[] = {
			{wl_display_get_fd(notify.display), POLLIN, 0},
			{bus_fd, (short)dbus_events(), 0},
			{expiry_fd, POLLIN, 0},
			{ipc_fd, POLLIN, 0},
		};
		if (poll(fds, 4, dbus_timeout()) < 0) {
			wl_display_cancel_read(notify.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(notify.display) < 0)
				break;
		} else {
			wl_display_cancel_read(notify.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break;
		if (wl_display_dispatch_pending(notify.display) < 0)
			break;

		dbus_dispatch();
		if (fds[2].revents) {
			uint64_t expirations;
			if (read(expiry_fd, &expirations, sizeof(expirations)) < 0 && errno != EAGAIN)
				break;
			notifications_expire();
			timers_update();
		}
		if (fds[3].revents) {
			if (!bliss_read_events(ipc_fd, &events, handle_event, NULL)) {
				close(ipc_fd);
				ipc_fd = -1;
			}
			if (need_theme) {
				theme_load(&notify.theme);
				notify_redraw();
			}
			if (need_focus)
				check_fullscreen();
			need_theme = need_focus = false;
		}
	}

	destroy_surface();
	struct notification *n, *tmp;
	wl_list_for_each_safe(n, tmp, &notify.shown, link)
		notification_free(n);
	wl_list_for_each_safe(n, tmp, &notify.history, link)
		notification_free(n);
	wl_display_disconnect(notify.display);
	return 0;
}
