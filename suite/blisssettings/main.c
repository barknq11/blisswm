#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../common/ipc.h"
#include "../common/shm.h"
#include "cursor-shape-v1-client-protocol.h"
#include "settings.h"
#include "xdg-shell-client-protocol.h"

/* blisssettings: blisswm's settings, in a window of its own. A sidebar of
 * pages on the left; every change applies at once and is written into
 * blisswm.conf in place (`blissctl config set`), comments and all, so the
 * file stays the one place your settings live.
 *
 *   blisssettings [PAGE]   PAGE: appearance, windows, displays, sound, apps,
 *                          input or about */

static const struct page *const pages[] = {
	&appearance_page, &windows_page, &displays_page, &sound_page, &apps_page, &input_page,
	&about_page,
};
#define NPAGES (int)(sizeof(pages) / sizeof(pages[0]))
static const char *const page_ids[NPAGES] = {
	"appearance", "windows", "displays", "sound", "apps", "input", "about",
};

#define DEFAULT_W 980
#define DEFAULT_H 700
#define CONTENT_MAX 760
#define SCROLL_STEP 56
#define ERROR_MS 5000

static struct {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct xdg_wm_base *wm_base;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wl_keyboard *keyboard;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	struct wl_output *output;
	int scale;
	int width, height;
	bool configured, running, dirty;
	struct buffer buffers[2];
	struct wl_callback *frame;

	int page;
	double scroll[NPAGES];
	double content_h;
	char error[256];
	uint64_t error_at;
	int tick_fd;
} S = {.scale = 1, .tick_fd = -1};

struct json *CFG;

uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void settings_quit(void) {
	S.running = false;
}

/* ---- helpers for the pages ---- */

void run(const char *const argv[]) {
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, STDIN_FILENO);
			dup2(null, STDOUT_FILENO);
			dup2(null, STDERR_FILENO);
		}
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
}

char *capture(const char *cmd) {
	FILE *f = popen(cmd, "r");
	if (!f)
		return NULL;
	size_t cap = 16384, len = 0, n;
	char *buf = malloc(cap);
	while (buf && (n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
		len += n;
		if (len + 1 >= cap) {
			char *grown = realloc(buf, cap *= 2);
			if (!grown)
				free(buf);
			buf = grown;
		}
	}
	pclose(f);
	if (buf)
		buf[len] = '\0';
	return buf;
}

void sh_quote(char *out, size_t len, const char *s) {
	size_t n = 0;
	if (n + 1 < len)
		out[n++] = '\'';
	for (; *s && n + 5 < len; s++) {
		if (*s == '\'') {
			memcpy(out + n, "'\\''", 4);
			n += 4;
		} else {
			out[n++] = *s;
		}
	}
	if (n + 1 < len)
		out[n++] = '\'';
	out[n] = '\0';
}

void settings_wake_in(int ms) {
	struct itimerspec cur;
	if (timerfd_gettime(S.tick_fd, &cur) == 0 &&
			(cur.it_value.tv_sec || cur.it_value.tv_nsec) &&
			cur.it_value.tv_sec * 1000 + cur.it_value.tv_nsec / 1000000 <= ms)
		return; /* sooner already */
	struct itimerspec spec = {.it_value = {ms / 1000, (ms % 1000) * 1000000L}};
	if (!spec.it_value.tv_sec && !spec.it_value.tv_nsec)
		spec.it_value.tv_nsec = 1;
	timerfd_settime(S.tick_fd, 0, &spec, NULL);
}

void settings_error(const char *msg) {
	snprintf(S.error, sizeof(S.error), "%s", msg);
	S.error_at = now_ms();
	settings_wake_in(ERROR_MS + 50);
	settings_redraw();
}

bool bliss(const char *fmt, ...) {
	char cmd[4096];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	struct json *reply = bliss_request(cmd);
	bool ok = reply && json_bool(json_get(reply, "ok"), false);
	if (!ok)
		settings_error(reply ? json_str(json_get(reply, "error"), "that didn't work") :
			"blisswm isn't answering");
	json_free(reply);
	return ok;
}

struct json *bliss_get(const char *what) {
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "get %s", what);
	struct json *reply = bliss_request(cmd);
	if (!reply)
		return NULL;
	/* Keep only the result: move it out of the reply */
	struct json *result = json_get(reply, "result");
	struct json *copy = NULL;
	if (result) {
		copy = malloc(sizeof(*copy));
		*copy = *result;
		result->type = JSON_NULL; /* so freeing the reply leaves it be */
		copy->key = NULL;
	}
	json_free(reply);
	return copy;
}

int cfg_generation;

void config_refresh(void) {
	struct json *next = bliss_get("config");
	if (next) {
		json_free(CFG);
		CFG = next;
		cfg_generation++;
	}
}

/* "keyboard.layout" looks inside "keyboard" */
static struct json *cfg_at(const char *key) {
	char k[64];
	snprintf(k, sizeof(k), "%s", key);
	char *dot = strchr(k, '.');
	if (dot) {
		*dot = '\0';
		return json_get(json_get(CFG, k), dot + 1);
	}
	return json_get(CFG, k);
}

double cfg_num(const char *key, double fallback) {
	return json_num(cfg_at(key), fallback);
}

bool cfg_bool(const char *key, bool fallback) {
	return json_bool(cfg_at(key), fallback);
}

const char *cfg_str(const char *key, const char *fallback) {
	return json_str(cfg_at(key), fallback);
}

/* ---- background jobs ---- */

#define MAX_JOBS 4
static struct {
	int fd;
	char *out;
	size_t len, cap;
	job_done done;
	void *data;
} jobs[MAX_JOBS] = {{.fd = -1}, {.fd = -1}, {.fd = -1}, {.fd = -1}};

bool job_run(const char *cmd, job_done done, void *data) {
	int slot = -1;
	for (int i = 0; i < MAX_JOBS && slot < 0; i++)
		if (jobs[i].fd < 0)
			slot = i;
	int fds[2];
	if (slot < 0 || pipe(fds) < 0)
		return false;
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		dup2(fds[1], STDOUT_FILENO);
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, STDIN_FILENO);
			dup2(null, STDERR_FILENO);
		}
		close(fds[0]);
		close(fds[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	if (pid < 0) {
		close(fds[0]);
		return false;
	}
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	jobs[slot].fd = fds[0];
	jobs[slot].out = NULL;
	jobs[slot].len = jobs[slot].cap = 0;
	jobs[slot].done = done;
	jobs[slot].data = data;
	return true;
}

static void job_readable(int slot) {
	for (;;) {
		if (jobs[slot].len + 4097 > jobs[slot].cap) {
			size_t cap = jobs[slot].cap ? jobs[slot].cap * 2 : 8192;
			char *grown = realloc(jobs[slot].out, cap);
			if (!grown)
				break;
			jobs[slot].out = grown;
			jobs[slot].cap = cap;
		}
		ssize_t n = read(jobs[slot].fd, jobs[slot].out + jobs[slot].len, 4096);
		if (n > 0) {
			jobs[slot].len += n;
			continue;
		}
		if (n < 0 && errno == EAGAIN)
			return;
		break;
	}
	close(jobs[slot].fd);
	jobs[slot].fd = -1;
	char *out = jobs[slot].out ? jobs[slot].out : strdup("");
	out[jobs[slot].len] = '\0';
	jobs[slot].out = NULL;
	if (jobs[slot].done)
		jobs[slot].done(out, jobs[slot].data);
	free(out);
	settings_redraw();
}

/* ---- drawing ---- */

static void render(void);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	wl_callback_destroy(cb);
	S.frame = NULL;
	if (S.dirty)
		render();
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void switch_page(int page) {
	if (page == S.page)
		return;
	if (pages[S.page]->close)
		pages[S.page]->close();
	U.combo.id = 0;
	S.page = page;
	if (pages[page]->open)
		pages[page]->open();
}

static void draw_sidebar(void) {
	struct theme *th = &U.th;
	ui_fill(0, 0, SIDEBAR_W, S.height, th->surface);
	ui_fill(SIDEBAR_W - 1, 0, 1, S.height, th->border);
	ui_text(F_ICON, "\xee\xa2\xb8", 22, 26, th->accent, 0); /* settings */
	ui_text(F_TITLE, "Settings", 54, 20, th->text, 0);
	double y = 76;
	for (int i = 0; i < NPAGES; i++, y += 42) {
		unsigned id = ui_id("page", i);
		bool hover = ui_hover(8, y, SIDEBAR_W - 16, 38);
		if (ui_clicked(id, 8, y, SIDEBAR_W - 16, 38))
			switch_page(i);
		bool on = i == S.page;
		if (on || hover)
			ui_fill(8, y, SIDEBAR_W - 16, 38, on ? th->bg : th->border);
		if (on)
			ui_fill(8, y, 3, 38, th->accent);
		ui_text(F_ICON, pages[i]->icon, 24, y + 10, on ? th->accent : th->muted, 0);
		ui_text(F_TEXT, pages[i]->name, 56, y + (38 - ui_text_height(F_TEXT)) / 2.0,
			on ? th->text : th->muted, SIDEBAR_W - 70);
	}
}

static void draw(cairo_t *cr) {
	theme_load(&U.th);
	ui_begin(cr, S.width, S.height);
	ui_fill(0, 0, S.width, S.height, U.th.bg);
	draw_sidebar();

	/* The page, scrolled, clipped to the right-hand side */
	double room = S.width - SIDEBAR_W - 2 * PAD;
	double w = room > CONTENT_MAX ? CONTENT_MAX : room;
	double x = SIDEBAR_W + PAD + (room - w) / 2;
	double max_scroll = S.content_h - (S.height - PAD);
	if (max_scroll < 0)
		max_scroll = 0;
	bool over_content = U.inside && U.mx >= SIDEBAR_W && !U.combo.id;
	if (over_content && U.wheel)
		S.scroll[S.page] += U.wheel * SCROLL_STEP;
	if (S.scroll[S.page] > max_scroll)
		S.scroll[S.page] = max_scroll;
	if (S.scroll[S.page] < 0)
		S.scroll[S.page] = 0;
	double top = PAD - S.scroll[S.page];
	cairo_save(cr);
	cairo_rectangle(cr, SIDEBAR_W, 0, S.width - SIDEBAR_W, S.height);
	cairo_clip(cr);
	ui_column(x, top, w, 0, S.height);
	pages[S.page]->draw();
	S.content_h = U.y - top + PAD;
	cairo_restore(cr);

	/* A scrollbar, when it scrolls */
	if (max_scroll > 0) {
		double bar_h = S.height * S.height / S.content_h;
		double bar_y = (S.height - bar_h) * S.scroll[S.page] / max_scroll;
		ui_fill(S.width - 5, bar_y, 3, bar_h, U.th.border);
	}

	/* The last thing that went wrong, for a few seconds */
	if (S.error[0] && now_ms() - S.error_at < ERROR_MS) {
		settings_wake_in((int)(ERROR_MS - (now_ms() - S.error_at)) + 50);
		double h = 36;
		ui_fill(SIDEBAR_W, S.height - h, S.width - SIDEBAR_W, h, U.th.surface);
		ui_fill(SIDEBAR_W, S.height - h, S.width - SIDEBAR_W, 1, U.th.urgent);
		ui_text(F_ICON_SMALL, "\xee\x80\x80", SIDEBAR_W + 16, S.height - h + 10, U.th.urgent,
			0); /* error */
		ui_text(F_TEXT, S.error, SIDEBAR_W + 42, S.height - h + 9, U.th.text,
			S.width - SIDEBAR_W - 60);
	}
	ui_end();
}

static void render(void) {
	if (!S.configured)
		return;
	if (S.frame) {
		S.dirty = true;
		return;
	}
	int pw = S.width * S.scale, ph = S.height * S.scale;
	struct buffer *b = buffer_pick(S.shm, S.buffers, pw, ph);
	if (!b) {
		/* Both still on screen: try again in a moment */
		S.dirty = true;
		settings_wake_in(16);
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, S.scale, S.scale);
	draw(cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(S.surface, S.scale);
	wl_surface_attach(S.surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(S.surface, 0, 0, pw, ph);
	S.frame = wl_surface_frame(S.surface);
	wl_callback_add_listener(S.frame, &frame_listener, NULL);
	wl_surface_commit(S.surface);
	b->busy = true;
	S.dirty = U.again;
}

/* A click must be seen by this frame's widgets even when the screen can't
 * take a new picture yet: run the frame on a scratch surface, and draw it
 * for real when it can */
static void render_input(void) {
	if (!S.configured)
		return;
	if (!S.frame && !(S.buffers[0].busy && S.buffers[1].busy)) {
		render();
		return;
	}
	cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(scratch);
	draw(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(scratch);
	S.dirty = true;
	if (!S.frame)
		settings_wake_in(16);
}

void settings_redraw(void) {
	S.dirty = true;
	if (!S.frame)
		render();
}

/* ---- the window ---- */

static void xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
	xdg_surface_ack_configure(xs, serial);
	S.configured = true;
	settings_redraw();
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
		struct wl_array *states) {
	S.width = w > 0 ? w : DEFAULT_W;
	S.height = h > 0 ? h : DEFAULT_H;
}

static void toplevel_close(void *data, struct xdg_toplevel *t) {
	S.running = false;
}

static void toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h) {}
static void toplevel_caps(void *data, struct xdg_toplevel *t, struct wl_array *caps) {}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
	.configure_bounds = toplevel_bounds,
	.wm_capabilities = toplevel_caps,
};

static void wm_base_ping(void *data, struct xdg_wm_base *b, uint32_t serial) {
	xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

/* The output it's on decides the buffer scale */
static void output_scale(void *data, struct wl_output *o, int32_t factor) {
	if (o == S.output && factor > 0 && factor != S.scale) {
		S.scale = factor;
		settings_redraw();
	}
}
static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw,
		int32_t ph, int32_t sub, const char *make, const char *model, int32_t t) {}
static void output_mode(void *data, struct wl_output *o, uint32_t f, int32_t w, int32_t h,
		int32_t r) {}
static void output_done(void *data, struct wl_output *o) {}
static void output_name(void *data, struct wl_output *o, const char *n) {}
static void output_description(void *data, struct wl_output *o, const char *d) {}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

static void surface_enter(void *data, struct wl_surface *s, struct wl_output *o) {
	S.output = o;
}
static void surface_leave(void *data, struct wl_surface *s, struct wl_output *o) {}
static void surface_scale(void *data, struct wl_surface *s, int32_t factor) {}
static void surface_transform(void *data, struct wl_surface *s, uint32_t t) {}

static const struct wl_surface_listener surface_listener = {
	.enter = surface_enter,
	.leave = surface_leave,
	.preferred_buffer_scale = surface_scale,
	.preferred_buffer_transform = surface_transform,
};

/* ---- input ---- */

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	U.inside = true;
	U.mx = wl_fixed_to_double(x);
	U.my = wl_fixed_to_double(y);
	if (S.cursor_device)
		wp_cursor_shape_device_v1_set_shape(S.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	settings_redraw();
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *s) {
	U.inside = false;
	settings_redraw();
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x,
		wl_fixed_t y) {
	U.mx = wl_fixed_to_double(x);
	U.my = wl_fixed_to_double(y);
	settings_redraw();
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state) {
	if (button != BTN_LEFT)
		return;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		U.down = U.pressed = true;
	} else {
		U.down = false;
		U.released = true;
	}
	render_input();
}

static double axis_acc;

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
		wl_fixed_t value) {
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
		return;
	/* A notch is 15; touchpads send small steps */
	axis_acc += wl_fixed_to_double(value);
	int notches = (int)(axis_acc / 15);
	if (notches) {
		axis_acc -= notches * 15;
		U.wheel += notches;
		settings_redraw();
	}
}

static void pointer_frame(void *data, struct wl_pointer *p) {}
static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t s) {}
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t a, int32_t d) {}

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

/* The keyboard: only Escape, to close an open list */
static void kb_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd,
		uint32_t size) {
	close(fd);
}
static void kb_enter(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
		struct wl_array *keys) {}
static void kb_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {}
static void kb_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time,
		uint32_t key, uint32_t state) {
	if (state == WL_KEYBOARD_KEY_STATE_PRESSED && key == KEY_ESC) {
		U.key_escape = true;
		settings_redraw();
	}
}
static void kb_modifiers(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
		uint32_t lat, uint32_t lock, uint32_t group) {}
static void kb_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay) {}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = kb_keymap,
	.enter = kb_enter,
	.leave = kb_leave,
	.key = kb_key,
	.modifiers = kb_modifiers,
	.repeat_info = kb_repeat,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !S.pointer) {
		S.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(S.pointer, &pointer_listener, NULL);
		if (S.cursor_shape)
			S.cursor_device = wp_cursor_shape_manager_v1_get_pointer(S.cursor_shape,
				S.pointer);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !S.keyboard) {
		S.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(S.keyboard, &keyboard_listener, NULL);
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void registry_global(void *data, struct wl_registry *r, uint32_t name,
		const char *iface, uint32_t version) {
	if (!strcmp(iface, wl_compositor_interface.name))
		S.compositor = wl_registry_bind(r, name, &wl_compositor_interface,
			version < 6 ? version : 6);
	else if (!strcmp(iface, wl_shm_interface.name))
		S.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		S.wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(S.wm_base, &wm_base_listener, NULL);
	} else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name))
		S.cursor_shape = wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name) && !S.seat) {
		S.seat = wl_registry_bind(r, name, &wl_seat_interface, version < 5 ? version : 5);
		wl_seat_add_listener(S.seat, &seat_listener, NULL);
	} else if (!strcmp(iface, wl_output_interface.name)) {
		struct wl_output *o = wl_registry_bind(r, name, &wl_output_interface,
			version < 2 ? version : 2);
		wl_output_add_listener(o, &output_listener, NULL);
	}
}

static void registry_global_remove(void *data, struct wl_registry *r, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- blisswm's events: the config changed elsewhere ---- */

static void handle_event(struct json *event, void *data) {
	const char *name = json_str(json_get(event, "event"), "");
	if (!strcmp(name, "reload") || !strcmp(name, "nightlight") || !strcmp(name, "output")) {
		config_refresh();
		settings_redraw();
	}
}

/* One window at a time: a second start just exits */
static bool take_lock(void) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	const char *display = getenv("WAYLAND_DISPLAY");
	char path[512];
	snprintf(path, sizeof(path), "%s/blisssettings-%s.lock", dir ? dir : "/tmp",
		display ? display : "wayland-0");
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	return fd < 0 || flock(fd, LOCK_EX | LOCK_NB) == 0;
}

int main(int argc, char *argv[]) {
	if (argc > 2 || (argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")))) {
		printf("usage: blisssettings [PAGE]\n"
			"blisswm's settings. PAGE: appearance, windows, displays, sound, apps,\n"
			"input or about.\n");
		return argc > 2;
	}
	if (argc == 2) {
		bool found = false;
		for (int i = 0; i < NPAGES; i++)
			if (!strcmp(argv[1], page_ids[i])) {
				S.page = i;
				found = true;
			}
		if (!found) {
			fprintf(stderr, "blisssettings: no page called %s\n", argv[1]);
			return 1;
		}
	}
	if (!take_lock()) {
		fprintf(stderr, "blisssettings: it's already open\n");
		return 0;
	}
	signal(SIGCHLD, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	S.display = wl_display_connect(NULL);
	if (!S.display) {
		fprintf(stderr, "blisssettings: can't connect to a Wayland compositor\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(S.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(S.display);
	if (!S.compositor || !S.shm || !S.wm_base) {
		fprintf(stderr, "blisssettings: the compositor is missing xdg-shell\n");
		return 1;
	}
	config_refresh();
	if (!CFG)
		fprintf(stderr, "blisssettings: blisswm isn't answering; settings won't save\n");
	S.tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);

	S.surface = wl_compositor_create_surface(S.compositor);
	wl_surface_add_listener(S.surface, &surface_listener, NULL);
	S.xdg_surface = xdg_wm_base_get_xdg_surface(S.wm_base, S.surface);
	xdg_surface_add_listener(S.xdg_surface, &xdg_surface_listener, NULL);
	S.toplevel = xdg_surface_get_toplevel(S.xdg_surface);
	xdg_toplevel_add_listener(S.toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_app_id(S.toplevel, "blisssettings");
	xdg_toplevel_set_title(S.toplevel, "Settings");
	xdg_toplevel_set_min_size(S.toplevel, 760, 480);
	wl_surface_commit(S.surface);
	if (pages[S.page]->open)
		pages[S.page]->open();

	int ipc_fd = bliss_subscribe("reload nightlight output");
	struct bliss_events events = {0};
	S.running = true;
	while (S.running) {
		while (wl_display_prepare_read(S.display) != 0)
			wl_display_dispatch_pending(S.display);
		wl_display_flush(S.display);
		struct pollfd fds[3 + MAX_JOBS] = {
			{wl_display_get_fd(S.display), POLLIN, 0},
			{ipc_fd, POLLIN, 0},
			{S.tick_fd, POLLIN, 0},
		};
		for (int i = 0; i < MAX_JOBS; i++)
			fds[3 + i] = (struct pollfd){jobs[i].fd, POLLIN, 0};
		if (poll(fds, 3 + MAX_JOBS, -1) < 0) {
			wl_display_cancel_read(S.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(S.display) < 0)
				break;
		} else {
			wl_display_cancel_read(S.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break;
		if (wl_display_dispatch_pending(S.display) < 0)
			break;
		if (fds[1].revents && !bliss_read_events(ipc_fd, &events, handle_event, NULL)) {
			close(ipc_fd);
			ipc_fd = -1;
		}
		if (fds[2].revents) {
			uint64_t n;
			if (read(S.tick_fd, &n, sizeof(n)) > 0)
				settings_redraw(); /* the error line goes */
		}
		for (int i = 0; i < MAX_JOBS; i++)
			if (fds[3 + i].revents)
				job_readable(i);
		if (U.again)
			settings_redraw();
	}
	if (pages[S.page]->close)
		pages[S.page]->close();
	for (int i = 0; i < 2; i++)
		buffer_destroy(&S.buffers[i]);
	xdg_toplevel_destroy(S.toplevel);
	xdg_surface_destroy(S.xdg_surface);
	wl_surface_destroy(S.surface);
	wl_display_disconnect(S.display);
	json_free(CFG);
	return 0;
}
