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

/* Everforest, the default theme, until blisswm tells us its own */
static const struct theme fallback_theme = {
	.bg = {0x2d / 255.0, 0x35 / 255.0, 0x3b / 255.0},
	.surface = {0x34 / 255.0, 0x3f / 255.0, 0x44 / 255.0},
	.border = {0x47 / 255.0, 0x52 / 255.0, 0x58 / 255.0},
	.accent = {0xa7 / 255.0, 0xc0 / 255.0, 0x80 / 255.0},
	.text = {0xd3 / 255.0, 0xc6 / 255.0, 0xaa / 255.0},
	.muted = {0x85 / 255.0, 0x92 / 255.0, 0x89 / 255.0},
	.urgent = {0xe6 / 255.0, 0x7e / 255.0, 0x80 / 255.0},
};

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

static void parse_color(const char *hex, struct color *c) {
	unsigned int r, g, b;
	if (hex && sscanf(hex, "#%02x%02x%02x", &r, &g, &b) == 3)
		*c = (struct color){r / 255.0, g / 255.0, b / 255.0};
}

static void load_theme(void) {
	bar.theme = fallback_theme;
	struct json *reply = bliss_request("get theme");
	struct json *t = json_get(reply, "result");
	parse_color(json_str(json_get(t, "bg"), NULL), &bar.theme.bg);
	parse_color(json_str(json_get(t, "surface"), NULL), &bar.theme.surface);
	parse_color(json_str(json_get(t, "border"), NULL), &bar.theme.border);
	parse_color(json_str(json_get(t, "accent"), NULL), &bar.theme.accent);
	parse_color(json_str(json_get(t, "text"), NULL), &bar.theme.text);
	parse_color(json_str(json_get(t, "muted"), NULL), &bar.theme.muted);
	parse_color(json_str(json_get(t, "urgent"), NULL), &bar.theme.urgent);
	json_free(reply);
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
		};
	}
	json_free(reply);
	bar_redraw();
}

/* Events only say that something changed; collect a burst of them and
 * ask for the new state once */
static bool need_theme, need_workspaces;

static void handle_event(struct json *event, void *data) {
	const char *name = json_str(json_get(event, "event"), "");
	if (!strcmp(name, "reload"))
		need_theme = true;
	need_workspaces = true;
}

static void ipc_connect(void) {
	bar.ipc_fd = bliss_subscribe("workspace window reload");
	if (bar.ipc_fd >= 0) {
		load_theme();
		load_workspaces();
	}
}

/* ---- drawing ---- */

static void buffer_release(void *data, struct wl_buffer *wl_buffer) {
	struct buffer *b = data;
	b->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

void buffer_destroy(struct buffer *b) {
	if (b->cairo)
		cairo_surface_destroy(b->cairo);
	if (b->wl_buffer)
		wl_buffer_destroy(b->wl_buffer);
	if (b->data)
		munmap(b->data, b->size);
	*b = (struct buffer){0};
}

bool buffer_create(struct buffer *b, int width, int height) {
	int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
	size_t size = (size_t)stride * height;
	int fd = memfd_create("blissbar", MFD_CLOEXEC);
	if (fd < 0)
		return false;
	if (ftruncate(fd, size) < 0) {
		close(fd);
		return false;
	}
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return false;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(bar.shm, fd, size);
	b->wl_buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
		WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_buffer_add_listener(b->wl_buffer, &buffer_listener, b);
	b->data = data;
	b->size = size;
	b->width = width;
	b->height = height;
	b->cairo = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32,
		width, height, stride);
	return true;
}

struct buffer *buffer_pick(struct buffer buffers[2], int width, int height) {
	for (int i = 0; i < 2; i++) {
		struct buffer *b = &buffers[i];
		if (b->busy)
			continue;
		if (b->width != width || b->height != height) {
			buffer_destroy(b);
			if (!buffer_create(b, width, height))
				return NULL;
		}
		return b;
	}
	return NULL;
}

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
	struct buffer *b = buffer_pick(o->buffers, width, height);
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
	if (bar.pointer_in_menu) {
		menu_pointer_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
		return;
	}
	bar.pointer_x = wl_fixed_to_double(x);
	update_hover();
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial,
		uint32_t time, uint32_t button, uint32_t state) {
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
 *   click L R   ...and release on it */
void menu_test_pointer(int level, int row, bool click);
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
	bar.theme = fallback_theme;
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
	brightness_init();
	struct bliss_events events = {0};

	bar.running = true;
	wl_display_roundtrip(bar.display);
	while (bar.running) {
		/* sd-bus may hold messages it read already, which poll can't see */
		tray_dispatch();
		/* Here, not after poll: the signal interrupts poll and we loop */
		if (bright_steps) {
			int steps = bright_steps;
			bright_steps = 0;
			brightness_set(bar.brightness + 10 * steps);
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
#ifdef BLISSBAR_TEST
		if (fds[7].revents)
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
		}
	}

	struct bar_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &bar.outputs, link)
		output_destroy(o);
	wl_display_disconnect(bar.display);
	return 0;
}
