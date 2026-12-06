#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "../common/ipc.h"
#include "bar.h"
#include "cursor-shape-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

/* blissbar: the blisswm suite's bar. A layer-shell surface per output,
 * drawn with cairo into shared memory, redrawn only when something on it
 * changes. */

struct bar bar = {.ipc_fd = -1};

void spawn(const char *const argv[]) {
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
}

/* ---- blisswm state ---- */

static void load_theme(void) {
	theme_load(&bar.theme);
}

static void load_workspaces(void) {
	struct json *reply = bliss_request("get workspaces");
	struct json *list = json_get(reply, "result");
	bar.nscreens = 0;
	for (size_t i = 0; i < json_len(list); i++) {
		struct json *w = json_at(list, i);
		const char *output = json_str(json_get(w, "output"), "");
		int id = (int)json_num(json_get(w, "id"), 0);
		if (id < 1 || id > MAX_WORKSPACES)
			continue;
		int s;
		for (s = 0; s < bar.nscreens; s++)
			if (!strcmp(bar.screens[s].output, output))
				break;
		if (s == bar.nscreens) {
			if (s == (int)(sizeof(bar.screens) / sizeof(bar.screens[0])))
				continue;
			bar.nscreens++;
			memset(&bar.screens[s], 0, sizeof(bar.screens[s]));
			snprintf(bar.screens[s].output, sizeof(bar.screens[s].output), "%s", output);
		}
		bar.screens[s].ws[id - 1] = (struct workspace){
			.active = json_bool(json_get(w, "active"), false),
			.focused = json_bool(json_get(w, "focused"), false),
			.windows = (int)json_num(json_get(w, "windows"), 0),
			.urgent = json_bool(json_get(w, "urgent"), false),
		};
	}
	json_free(reply);
	bar_redraw();
}

/* Events only say that something changed; collect a burst of them and
 * ask for the new state once */
static bool need_theme, need_workspaces;

/* The layouts' short names for the bar: from the config's codes */
static void load_keyboard(struct json *kb) {
	struct json *list = json_get(kb, "layouts");
	bar.kb_count = 0;
	for (size_t i = 0; i < json_len(list) && i < 4; i++) {
		const char *code = json_str(json_get(json_at(list, i), "code"), "?");
		snprintf(bar.kb_names[bar.kb_count], sizeof(bar.kb_names[0]), "%s",
			json_str(json_get(json_at(list, i), "name"), code));
		snprintf(bar.kb_codes[bar.kb_count++], sizeof(bar.kb_codes[0]), "%.7s", code);
	}
	int was = bar.kb_active;
	static bool loaded;
	bar.kb_active = (int)json_num(json_get(kb, "active"), 0);
	/* No layout in the bar: switching says which, for a moment */
	if (loaded && was != bar.kb_active && bar.kb_active < bar.kb_count)
		osd_show_layout(bar.kb_names[bar.kb_active]);
	loaded = true;
	bar_redraw();
}

static void handle_event(struct json *event, void *data) {
	const char *name = json_str(json_get(event, "event"), "");
	if (!strcmp(name, "keyboard")) {
		load_keyboard(json_get(event, "keyboard"));
		return;
	}
	if (!strcmp(name, "nightlight")) {
		/* Just a brief note: the warmth itself says it's on */
		osd_show(OSD_NIGHTLIGHT, json_bool(json_get(event, "on"), false), false);
		return;
	}
	if (!strcmp(name, "reload"))
		need_theme = true;
	need_workspaces = true;
}

static void ipc_connect(void) {
	bar.ipc_fd = bliss_subscribe("workspace window reload keyboard nightlight");
	if (bar.ipc_fd >= 0) {
		load_theme();
		load_workspaces();
		struct json *reply = bliss_request("get keyboard");
		load_keyboard(json_get(reply, "result"));
		json_free(reply);
	}
}

/* ---- drawing ---- */

static void render(struct bar_output *o);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	struct bar_output *o = data;
	wl_callback_destroy(cb);
	o->frame = NULL;
	if (o->dirty)
		render(o);
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void render(struct bar_output *o) {
	if (!o->configured || o->frame) {
		o->dirty = true; /* the next frame callback draws it */
		return;
	}
	int width = o->width * o->scale, height = o->height * o->scale;
	struct buffer *b = buffer_pick(bar.shm, o->buffers, width, height);
	if (!b) {
		o->dirty = true;
		return;
	}

	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, o->scale, o->scale);
	draw_output(o, cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);

	wl_surface_set_buffer_scale(o->surface, o->scale);
	wl_surface_attach(o->surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(o->surface, 0, 0, width, height);
	o->frame = wl_surface_frame(o->surface);
	wl_callback_add_listener(o->frame, &frame_listener, o);
	wl_surface_commit(o->surface);
	b->busy = true;
	o->dirty = false;
}

void bar_redraw(void) {
	struct bar_output *o;
	wl_list_for_each(o, &bar.outputs, link)
		render(o);
}

/* ---- outputs and their layer surfaces ---- */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer,
		uint32_t serial, uint32_t width, uint32_t height) {
	struct bar_output *o = data;
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	o->width = width;
	o->height = height;
	o->configured = true;
	render(o);
}

static void output_destroy(struct bar_output *o);

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	output_destroy(data);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static void output_create_surface(struct bar_output *o) {
	o->surface = wl_compositor_create_surface(bar.compositor);
	o->layer = zwlr_layer_shell_v1_get_layer_surface(bar.layer_shell, o->surface,
		o->wl_output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "blissbar");
	zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
	zwlr_layer_surface_v1_set_size(o->layer, 0, BAR_HEIGHT);
	zwlr_layer_surface_v1_set_anchor(o->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(o->layer, BAR_HEIGHT);
	wl_surface_commit(o->surface);
}

static void output_geometry(void *data, struct wl_output *wl_output, int32_t x, int32_t y,
		int32_t pw, int32_t ph, int32_t subpixel, const char *make, const char *model,
		int32_t transform) {}

static void output_mode(void *data, struct wl_output *wl_output, uint32_t flags,
		int32_t width, int32_t height, int32_t refresh) {}

static void output_done(void *data, struct wl_output *wl_output) {
	struct bar_output *o = data;
	if (!o->surface)
		output_create_surface(o);
	else
		render(o);
}

static void output_scale(void *data, struct wl_output *wl_output, int32_t factor) {
	struct bar_output *o = data;
	o->scale = factor > 0 ? factor : 1;
}

static void output_name(void *data, struct wl_output *wl_output, const char *name) {
	struct bar_output *o = data;
	free(o->name);
	o->name = strdup(name);
}

static void output_description(void *data, struct wl_output *wl_output, const char *d) {}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

static void output_destroy(struct bar_output *o) {
	menu_close(); /* it may hang off this output's bar */
	panel_output_gone(o);
	if (bar.pointer_output == o)
		bar.pointer_output = NULL;
	if (o->frame)
		wl_callback_destroy(o->frame);
	for (int i = 0; i < 2; i++)
		buffer_destroy(&o->buffers[i]);
	if (o->layer)
		zwlr_layer_surface_v1_destroy(o->layer);
	if (o->surface)
		wl_surface_destroy(o->surface);
	wl_output_release(o->wl_output);
	wl_list_remove(&o->link);
	free(o->name);
	free(o);
}

/* ---- pointer ---- */

static struct hit *hit_at(struct bar_output *o, double x) {
	if (!o)
		return NULL;
	for (int i = 0; i < o->nhits; i++)
		if (x >= o->hits[i].x && x < o->hits[i].x + o->hits[i].width)
			return &o->hits[i];
	return NULL;
}

static void update_hover(void) {
	struct hit *h = hit_at(bar.pointer_output, bar.pointer_x);
	enum module m = h ? h->module : MOD_NONE;
	int index = h ? h->index : 0;
	if (m != bar.hover_module || index != bar.hover_index) {
		bar.hover_module = m;
		bar.hover_index = index;
		bar_redraw();
	}
}

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
	bar.pointer_in_panel = panel_owns(surface);
	if (bar.pointer_in_panel) {
		if (bar.cursor_device)
			wp_cursor_shape_device_v1_set_shape(bar.cursor_device, serial,
				WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
		panel_pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
		return;
	}
	bar.pointer_in_menu = menu_owns(surface);
	if (bar.pointer_in_menu) {
		if (bar.cursor_device)
			wp_cursor_shape_device_v1_set_shape(bar.cursor_device, serial,
				WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
		menu_pointer_enter(surface, wl_fixed_to_double(x), wl_fixed_to_double(y));
		return;
	}
	struct bar_output *o;
	wl_list_for_each(o, &bar.outputs, link)
		if (o->surface == surface)
			bar.pointer_output = o;
	bar.pointer_x = wl_fixed_to_double(x);
	if (bar.cursor_device)
		wp_cursor_shape_device_v1_set_shape(bar.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	update_hover();
}

static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
		struct wl_surface *surface) {
	if (bar.pointer_in_panel) {
		bar.pointer_in_panel = false;
		panel_pointer_leave();
		return;
	}
	if (bar.pointer_in_menu) {
		bar.pointer_in_menu = false;
		menu_pointer_leave();
		return;
	}
	bar.pointer_output = NULL;
	bar.scroll_acc = 0;
	update_hover();
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time,
		wl_fixed_t x, wl_fixed_t y) {
	if (bar.pointer_in_panel) {
		panel_pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
		return;
	}
	if (bar.pointer_in_menu) {
		menu_pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
		return;
	}
	bar.pointer_x = wl_fixed_to_double(x);
	update_hover();
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
		uint32_t time, uint32_t button, uint32_t state) {
	if (bar.pointer_in_panel) {
		panel_pointer_button(button, state);
		return;
	}
	if (bar.pointer_in_menu) {
		menu_pointer_button(button, state);
		return;
	}
	if (state != WL_POINTER_BUTTON_STATE_PRESSED)
		return;
	bar.button_serial = serial;
	struct hit *h = hit_at(bar.pointer_output, bar.pointer_x);
	if (h)
		hit_click(h->module, h->index, button);
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time,
		uint32_t axis, wl_fixed_t value) {
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
		return;
	double v = wl_fixed_to_double(value);
	/* Changing direction starts fresh, so a flick back acts at once */
	if ((v > 0) != (bar.scroll_acc > 0))
		bar.scroll_acc = 0;
	bar.scroll_acc += v;
}

/* A wheel notch is about 15 units; touchpads send many small ones */
#define SCROLL_STEP 10.0

static void pointer_frame(void *data, struct wl_pointer *pointer) {
	if (bar.pointer_in_menu) {
		bar.scroll_acc = 0;
		return;
	}
	int steps = (int)(bar.scroll_acc / SCROLL_STEP);
	if (!steps)
		return;
	bar.scroll_acc -= steps * SCROLL_STEP;
	if (bar.pointer_in_panel) {
		panel_pointer_scroll(steps);
		return;
	}
	struct hit *h = hit_at(bar.pointer_output, bar.pointer_x);
	if (h)
		hit_scroll(h->module, h->index, steps);
}

static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source) {}

static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
	bar.scroll_acc = 0;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
		int32_t discrete) {}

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
	if (has && !bar.pointer) {
		bar.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(bar.pointer, &pointer_listener, NULL);
		if (bar.cursor_shape)
			bar.cursor_device = wp_cursor_shape_manager_v1_get_pointer(
				bar.cursor_shape, bar.pointer);
	} else if (!has && bar.pointer) {
		if (bar.cursor_device)
			wp_cursor_shape_device_v1_destroy(bar.cursor_device);
		bar.cursor_device = NULL;
		wl_pointer_release(bar.pointer);
		bar.pointer = NULL;
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
	xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

/* ---- registry ---- */

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	if (!strcmp(interface, wl_compositor_interface.name)) {
		bar.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	} else if (!strcmp(interface, wl_shm_interface.name)) {
		bar.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name)) {
		bar.layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
			version < 4 ? version : 4);
	} else if (!strcmp(interface, xdg_wm_base_interface.name)) {
		bar.wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(bar.wm_base, &wm_base_listener, NULL);
	} else if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name)) {
		bar.cursor_shape = wl_registry_bind(registry, name,
			&wp_cursor_shape_manager_v1_interface, 1);
	} else if (!strcmp(interface, wl_seat_interface.name) && !bar.seat) {
		bar.seat = wl_registry_bind(registry, name, &wl_seat_interface,
			version < 5 ? version : 5);
		wl_seat_add_listener(bar.seat, &seat_listener, NULL);
	} else if (!strcmp(interface, wl_output_interface.name)) {
		if (version < 4)
			return; /* we need its name to match blisswm's outputs */
		struct bar_output *o = calloc(1, sizeof(*o));
		if (!o)
			return;
		o->global = name;
		o->scale = 1;
		o->wl_output = wl_registry_bind(registry, name, &wl_output_interface, 4);
		wl_output_add_listener(o->wl_output, &output_listener, o);
		wl_list_insert(bar.outputs.prev, &o->link);
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
	struct bar_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &bar.outputs, link)
		if (o->global == name)
			output_destroy(o);
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- main loop ---- */

static int clock_timer(void) {
	int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
	if (fd < 0)
		return -1;
	/* Tick on the minute, and hear about it when the clock is set */
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	struct itimerspec spec = {
		.it_value = {.tv_sec = now.tv_sec - now.tv_sec % 60 + 60},
		.it_interval = {.tv_sec = 60},
	};
	timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &spec, NULL);
	return fd;
}

static void handle_signal(int sig) {
	bar.running = false;
}

/* `pkill -USR1 blissbar` / `-USR2`: brightness up / down 10%, for keys */
static volatile sig_atomic_t bright_steps;

static void handle_brightness_signal(int sig) {
	bright_steps += sig == SIGUSR1 ? 1 : -1;
}

#ifdef BLISSBAR_TEST
/* Test builds: commands on stdin stand in for the pointer.
 *   open        right-click the first tray item
 *   hover L R   hover row R of menu level L
 *   click L R   ...and release on it
 *   panel M     open the panel of module M (clock, bell, power, media, sound)
 *   pmove X Y   point at X, Y in the panel
 *   pclick X Y  click in the panel at X, Y (pright: right-click)
 *   bhover X    point at X on the bar itself
 *   pdown X Y   press the button at X, Y in the panel (pmove drags, pup lets go)
 *   pscroll N   turn the wheel over the panel
 *   media B     click the media module with button B (left, right, middle) */
void menu_test_pointer(int level, int row, bool click);
void panel_test_click(double x, double y, uint32_t button);
static void test_command(void) {
	char line[64];
	if (!fgets(line, sizeof(line), stdin))
		return;
	int l, r;
	struct bar_output *o = wl_list_empty(&bar.outputs) ? NULL :
		wl_container_of(bar.outputs.next, o, link);
	if (!strncmp(line, "open", 4) && tray_count > 0 && o) {
		int cell_x = 0;
		for (int i = 0; i < o->nhits; i++)
			if (o->hits[i].module == MOD_TRAY && o->hits[i].index == 0)
				cell_x = o->hits[i].x;
		tray_activate(&tray_items[0], o, cell_x, 0x111);
	} else if (sscanf(line, "hover %d %d", &l, &r) == 2) {
		menu_test_pointer(l, r, false);
	} else if (sscanf(line, "click %d %d", &l, &r) == 2) {
		menu_test_pointer(l, r, true);
	} else if (!strncmp(line, "panel ", 6) && o) {
		enum module m = !strncmp(line + 6, "clock", 5) ? MOD_CLOCK :
			!strncmp(line + 6, "bell", 4) ? MOD_BELL :
			!strncmp(line + 6, "media", 5) ? MOD_MEDIA :
			!strncmp(line + 6, "sound", 5) ? MOD_VOLUME :
			!strncmp(line + 6, "network", 7) ? MOD_NETWORK :
			!strncmp(line + 6, "bluetooth", 9) ? MOD_BLUETOOTH : MOD_POWER;
		bar.pointer_output = o;
		for (int i = 0; i < o->nhits; i++)
			if (o->hits[i].module == m)
				bar.pointer_x = o->hits[i].x + 1;
		hit_click(m, 0, 0x110);
	} else if (sscanf(line, "pmove %d %d", &l, &r) == 2) {
		panel_pointer_motion(l, r);
	} else if (sscanf(line, "pclick %d %d", &l, &r) == 2) {
		panel_test_click(l, r, 0x110);
	} else if (sscanf(line, "pright %d %d", &l, &r) == 2) {
		panel_test_click(l, r, 0x111);
	} else if (sscanf(line, "bhover %d", &l) == 1 && o) {
		bar.pointer_output = o;
		bar.pointer_x = l;
		update_hover();
	} else if (sscanf(line, "pdown %d %d", &l, &r) == 2) {
		panel_pointer_motion(l, r);
		panel_pointer_button(0x110, WL_POINTER_BUTTON_STATE_PRESSED);
	} else if (sscanf(line, "pup %d %d", &l, &r) == 2) {
		panel_pointer_motion(l, r);
		panel_pointer_button(0x110, WL_POINTER_BUTTON_STATE_RELEASED);
	} else if (sscanf(line, "pscroll %d", &l) == 1) {
		panel_pointer_scroll(l);
	} else if (!strncmp(line, "media ", 6)) {
		hit_click(MOD_MEDIA, 0, !strncmp(line + 6, "right", 5) ? 0x111 :
			!strncmp(line + 6, "middle", 6) ? 0x112 : 0x110);
	}
}
#endif

int main(int argc, char *argv[]) {
	if (argc > 1) {
		fprintf(stderr, "usage: blissbar\n");
		return argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) ? 0 : 1;
	}
	/* Children we spawn are never waited for */
	signal(SIGCHLD, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {.sa_handler = handle_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	struct sigaction bright_sa = {.sa_handler = handle_brightness_signal};
	sigaction(SIGUSR1, &bright_sa, NULL);
	sigaction(SIGUSR2, &bright_sa, NULL);

	wl_list_init(&bar.outputs);
	theme_load(&bar.theme);
	bar.display = wl_display_connect(NULL);
	if (!bar.display) {
		fprintf(stderr, "blissbar: can't connect to a Wayland compositor\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(bar.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(bar.display);
	if (!bar.compositor || !bar.shm || !bar.layer_shell) {
		fprintf(stderr, "blissbar: the compositor doesn't support layer-shell\n");
		return 1;
	}

	ipc_connect();
	int audio_fd = audio_init();
	int net_fd = net_init();
	int clock_fd = clock_timer();
	int tray_fd = tray_init();
	dnd_init();
	media_init();
	int record_fd = record_init();
	brightness_init();
	int osd_fd = osd_init();
	int bt_fd = bt_init();
	struct bliss_events events = {0};

	bar.running = true;
	wl_display_roundtrip(bar.display);
	while (bar.running) {
		/* sd-bus may hold messages it read already, which poll can't see */
		tray_dispatch();
		bt_dispatch();
		/* Here, not after poll: the signal interrupts poll and we loop */
		if (bright_steps) {
			int steps = bright_steps;
			bright_steps = 0;
			brightness_set(bar.brightness + 10 * steps);
			if (bar.bright_ok)
				osd_show(OSD_BRIGHTNESS, bar.brightness, false);
		}
		while (wl_display_prepare_read(bar.display) != 0)
			wl_display_dispatch_pending(bar.display);
		wl_display_flush(bar.display);

		struct pollfd fds[] = {
			{wl_display_get_fd(bar.display), POLLIN, 0},
			{bar.ipc_fd, POLLIN, 0},
			{audio_running() ? audio_fd : -1, POLLIN, 0},
			{net_fd, POLLIN, 0},
			{clock_fd, POLLIN, 0},
			{tray_fd, (short)tray_poll_events(), 0},
			{brightness_fd(), POLLIN, 0},
			{osd_fd, POLLIN, 0},
			{record_fd, POLLIN, 0},
			{record_tick_fd(), POLLIN, 0},
			{media_tick_fd(), POLLIN, 0},
			{bt_fd, bt_events(), 0},
			{netpanel_tick_fd(), POLLIN, 0},
			{proc_fd(0), POLLIN, 0},
			{proc_fd(1), POLLIN, 0},
			{proc_fd(2), POLLIN, 0},
			{proc_fd(3), POLLIN, 0},
#ifdef BLISSBAR_TEST
			{STDIN_FILENO, POLLIN, 0},
#endif
		};
		if (poll(fds, sizeof(fds) / sizeof(fds[0]), tray_timeout()) < 0) {
			wl_display_cancel_read(bar.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(bar.display) < 0)
				break;
		} else {
			wl_display_cancel_read(bar.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break; /* compositor gone */
		if (wl_display_dispatch_pending(bar.display) < 0)
			break;

		if (fds[1].revents) {
			if (!bliss_read_events(bar.ipc_fd, &events, handle_event, NULL)) {
				close(bar.ipc_fd);
				bar.ipc_fd = -1;
				events.len = 0;
			}
			if (need_theme)
				load_theme();
			if (need_workspaces)
				load_workspaces();
			need_theme = need_workspaces = false;
		}
		if (fds[2].revents)
			audio_readable();
		if (fds[3].revents)
			net_readable();
		/* Also on timeouts: sd-bus has its own timers for pending calls */
		tray_dispatch();
		if (fds[6].revents)
			brightness_readable();
		if (fds[7].revents)
			osd_timer();
		if (fds[8].revents)
			record_readable();
		if (fds[9].revents)
			record_tick();
		if (fds[10].revents)
			media_tick();
		if (fds[11].revents)
			bt_dispatch();
		if (fds[12].revents)
			netpanel_tick();
		for (int i = 0; i < MAX_PROCS; i++)
			if (fds[13 + i].revents)
				proc_readable(i);
#ifdef BLISSBAR_TEST
		if (fds[17].revents)
			test_command();
#endif
		if (fds[4].revents) {
			uint64_t expirations;
			if (read(clock_fd, &expirations, sizeof(expirations)) < 0 &&
					errno == ECANCELED) {
				/* Someone set the clock: realign to the new minute */
				close(clock_fd);
				clock_fd = clock_timer();
			}
			/* Once a minute, reconnect whatever dropped */
			if (bar.ipc_fd < 0)
				ipc_connect();
			if (!audio_running())
				audio_fd = audio_init();
			/* Catch changes made with the monitor's own buttons */
			brightness_refresh();
			bar_redraw();
			panel_redraw(); /* "5m ago", and the calendar's today */
		}
	}

	osd_finish();
	hijri_finish();
	struct bar_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &bar.outputs, link)
		output_destroy(o);
	wl_display_disconnect(bar.display);
	return 0;
}
