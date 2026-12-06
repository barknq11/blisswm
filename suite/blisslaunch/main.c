#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "../common/ipc.h"
#include "cursor-shape-v1-client-protocol.h"
#include "launch.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

/* blisslaunch: the blisswm suite's launcher. `blisslaunch` opens it on
 * apps; `--run` starts in command mode, `--power`, `--clipboard` and
 * `--keys` show the power menu, the clipboard history and every keybind
 * instead. Running it while it's
 * open closes it, so one key toggles it. */

struct launch L = {.scale = 1, .repeat_fd = -1};

uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void launch_quit(void) {
	L.running = false;
}


/* ---- drawing ---- */

static void render(void);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	wl_callback_destroy(cb);
	L.frame = NULL;
	if (L.dirty || launcher_fading())
		render();
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void render(void) {
	if (!L.configured || L.frame) {
		L.dirty = true;
		return;
	}
	struct buffer *b = buffer_pick(L.shm, L.buffers, L.width * L.scale, L.height * L.scale);
	if (!b) {
		L.dirty = true;
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, L.scale, L.scale);
	launcher_draw(cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(L.surface, L.scale);
	wl_surface_attach(L.surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(L.surface, 0, 0, b->width, b->height);
	L.frame = wl_surface_frame(L.surface);
	wl_callback_add_listener(L.frame, &frame_listener, NULL);
	wl_surface_commit(L.surface);
	b->busy = true;
	L.dirty = false;
}

void launch_redraw(void) {
	L.dirty = true;
	if (!L.frame)
		render();
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial,
		uint32_t width, uint32_t height) {
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	L.width = width;
	L.height = height;
	L.configured = true;
	render();
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
	launch_quit();
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static void surface_enter(void *data, struct wl_surface *s, struct wl_output *o) {}
static void surface_leave(void *data, struct wl_surface *s, struct wl_output *o) {}

static void surface_scale(void *data, struct wl_surface *s, int32_t factor) {
	if (factor > 0 && factor != L.scale) {
		L.scale = factor;
		/* Icons were made for the old scale */
		for (int i = 0; i < L.napps; i++) {
			if (L.apps[i].icon)
				cairo_surface_destroy(L.apps[i].icon);
			L.apps[i].icon = NULL;
			L.apps[i].icon_tried = false;
		}
		launch_redraw();
	}
}

static void surface_transform(void *data, struct wl_surface *s, uint32_t transform) {}

static const struct wl_surface_listener surface_listener = {
	.enter = surface_enter,
	.leave = surface_leave,
	.preferred_buffer_scale = surface_scale,
	.preferred_buffer_transform = surface_transform,
};

/* ---- keyboard ---- */

static void select_row(int index) {
	if (L.nresults == 0)
		return;
	if (index < 0)
		index = L.nresults - 1;
	if (index >= L.nresults)
		index = 0;
	L.selected = index;
	if (L.selected < L.scroll)
		L.scroll = L.selected;
	if (L.selected >= L.scroll + VISIBLE_ROWS)
		L.scroll = L.selected - VISIBLE_ROWS + 1;
	launch_redraw();
}

/* Back over one UTF-8 character */
static void delete_char(void) {
	size_t len = strlen(L.query);
	if (!len)
		return;
	len--;
	while (len > 0 && (L.query[len] & 0xc0) == 0x80)
		len--;
	L.query[len] = '\0';
}

static void delete_word(void) {
	size_t len = strlen(L.query);
	while (len > 0 && L.query[len - 1] == ' ')
		len--;
	while (len > 0 && L.query[len - 1] != ' ')
		len--;
	L.query[len] = '\0';
}

static void handle_key(uint32_t key) {
	xkb_keysym_t sym = xkb_state_key_get_one_sym(L.xkb_state, key);
	bool ctrl = xkb_state_mod_name_is_active(L.xkb_state, XKB_MOD_NAME_CTRL,
		XKB_STATE_MODS_EFFECTIVE) > 0;
	bool shift = xkb_state_mod_name_is_active(L.xkb_state, XKB_MOD_NAME_SHIFT,
		XKB_STATE_MODS_EFFECTIVE) > 0;

	switch (sym) {
	case XKB_KEY_Escape:
		launch_quit();
		return;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (L.mode == MODE_SECRET) {
			L.answered = true;
			launch_quit();
			return;
		}
		result_activate(L.selected);
		return;
	case XKB_KEY_Up:
		select_row(L.selected - 1);
		return;
	case XKB_KEY_Down:
		select_row(L.selected + 1);
		return;
	case XKB_KEY_Tab:
	case XKB_KEY_ISO_Left_Tab:
		select_row(L.selected + (shift || sym == XKB_KEY_ISO_Left_Tab ? -1 : 1));
		return;
	case XKB_KEY_Page_Up:
		select_row(L.selected > VISIBLE_ROWS ? L.selected - VISIBLE_ROWS : 0);
		return;
	case XKB_KEY_Page_Down:
		select_row(L.selected + VISIBLE_ROWS < L.nresults ? L.selected + VISIBLE_ROWS :
			L.nresults - 1);
		return;
	case XKB_KEY_Delete:
	case XKB_KEY_KP_Delete:
		if (shift)
			modes_delete(L.selected);
		return;
	case XKB_KEY_BackSpace:
		if (ctrl)
			delete_word();
		else
			delete_char();
		results_update();
		return;
	default:
		break;
	}
	if (ctrl) {
		if (sym == XKB_KEY_n || sym == XKB_KEY_j)
			select_row(L.selected + 1);
		else if (sym == XKB_KEY_p || sym == XKB_KEY_k)
			select_row(L.selected - 1);
		else if (sym == XKB_KEY_w) {
			delete_word();
			results_update();
		} else if (sym == XKB_KEY_u) {
			L.query[0] = '\0';
			results_update();
		}
		return;
	}

	/* Anything that types something: in any layout, Arabic included */
	char utf8[16];
	int n = xkb_state_key_get_utf8(L.xkb_state, key, utf8, sizeof(utf8));
	if (n <= 0 || (unsigned char)utf8[0] < 0x20 || utf8[0] == 0x7f)
		return;
	size_t len = strlen(L.query);
	if (len + n < sizeof(L.query)) {
		memcpy(L.query + len, utf8, n + 1);
		results_update();
	}
}

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
		int32_t fd, uint32_t size) {
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return;
	struct xkb_keymap *keymap = xkb_keymap_new_from_string(L.xkb, map,
		XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!keymap)
		return;
	xkb_state_unref(L.xkb_state);
	xkb_keymap_unref(L.keymap);
	L.keymap = keymap;
	L.xkb_state = xkb_state_new(keymap);
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *surface, struct wl_array *keys) {}

static void stop_repeat(void) {
	struct itimerspec off = {0};
	timerfd_settime(L.repeat_fd, 0, &off, NULL);
	L.repeat_key = 0;
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *surface) {
	stop_repeat();
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
		uint32_t key, uint32_t state) {
	if (!L.xkb_state)
		return;
	uint32_t code = key + 8;
	if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
		if (code == L.repeat_key)
			stop_repeat();
		return;
	}
	handle_key(code);
	/* Held keys repeat, at the rate the compositor gave us */
	if (L.running && L.repeat_rate > 0 && xkb_keymap_key_repeats(L.keymap, code)) {
		L.repeat_key = code;
		struct itimerspec spec = {
			.it_value = {L.repeat_delay / 1000, (L.repeat_delay % 1000) * 1000000L},
			.it_interval = {0, 1000000000L / L.repeat_rate},
		};
		timerfd_settime(L.repeat_fd, 0, &spec, NULL);
	}
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
		uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
	if (L.xkb_state)
		xkb_state_update_mask(L.xkb_state, depressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate,
		int32_t delay) {
	L.repeat_rate = rate;
	L.repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap,
	.enter = keyboard_enter,
	.leave = keyboard_leave,
	.key = keyboard_key,
	.modifiers = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

/* ---- pointer ---- */

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
	L.pointer_x = wl_fixed_to_double(x);
	L.pointer_y = wl_fixed_to_double(y);
	if (L.cursor_device)
		wp_cursor_shape_device_v1_set_shape(L.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface) {}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
		wl_fixed_t x, wl_fixed_t y) {
	L.pointer_x = wl_fixed_to_double(x);
	L.pointer_y = wl_fixed_to_double(y);
	int row = row_at(L.pointer_x, L.pointer_y);
	if (row >= 0 && row != L.selected) {
		L.selected = row;
		launch_redraw();
	}
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state) {
	if (state != WL_POINTER_BUTTON_STATE_PRESSED)
		return;
	struct box b = launcher_box();
	bool inside = L.pointer_x >= b.x && L.pointer_x < b.x + b.width &&
		L.pointer_y >= b.y && L.pointer_y < b.y + b.height;
	if (!inside) {
		launch_quit(); /* a click anywhere else closes it */
		return;
	}
	int row = row_at(L.pointer_x, L.pointer_y);
	if (row >= 0 && button == 0x110)
		result_activate(row);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
		wl_fixed_t value) {
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
		L.scroll_acc += wl_fixed_to_double(value);
}

static void pointer_frame(void *data, struct wl_pointer *p) {
	/* A wheel notch moves the selection a row */
	while (L.scroll_acc >= 10) {
		select_row(L.selected + 1 < L.nresults ? L.selected + 1 : L.selected);
		L.scroll_acc -= 10;
	}
	while (L.scroll_acc <= -10) {
		select_row(L.selected > 0 ? L.selected - 1 : 0);
		L.scroll_acc += 10;
	}
}

static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source) {}
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {
	L.scroll_acc = 0;
}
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
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !L.keyboard) {
		L.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(L.keyboard, &keyboard_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !L.pointer) {
		L.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(L.pointer, &pointer_listener, NULL);
		if (L.cursor_shape)
			L.cursor_device = wp_cursor_shape_manager_v1_get_pointer(L.cursor_shape, L.pointer);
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
		L.compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
			version < 6 ? version : 6);
	else if (!strcmp(interface, wl_shm_interface.name))
		L.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name))
		L.layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
			version < 4 ? version : 4);
	else if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name))
		L.cursor_shape = wl_registry_bind(registry, name,
			&wp_cursor_shape_manager_v1_interface, 1);
	else if (!strcmp(interface, wl_seat_interface.name) && !L.seat) {
		L.seat = wl_registry_bind(registry, name, &wl_seat_interface,
			version < 5 ? version : 5);
		wl_seat_add_listener(L.seat, &seat_listener, NULL);
	}
}

static void registry_global_remove(void *data, struct wl_registry *r, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- one at a time: a second launch closes the first ---- */

static bool take_lock(void) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char path[512];
	snprintf(path, sizeof(path), "%s/blisslaunch.pid", dir ? dir : "/tmp");
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return true;
	if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
		char pid[32];
		int n = snprintf(pid, sizeof(pid), "%d\n", getpid());
		if (ftruncate(fd, 0) == 0 && write(fd, pid, n) == n) {
			/* the lock lives as long as we do */
		}
		return true;
	}
	char buf[32] = {0};
	if (read(fd, buf, sizeof(buf) - 1) > 0) {
		pid_t other = atoi(buf);
		if (other > 0)
			kill(other, SIGTERM);
	}
	close(fd);
	return false;
}

static void handle_signal(int sig) {
	L.running = false;
}

int main(int argc, char *argv[]) {
	bool run_mode = false;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--run") || !strcmp(argv[i], "-r")) {
			run_mode = true;
		} else if (!strcmp(argv[i], "--power") || !strcmp(argv[i], "-p")) {
			L.mode = MODE_POWER;
		} else if (!strcmp(argv[i], "--clipboard") || !strcmp(argv[i], "-c")) {
			L.mode = MODE_CLIPBOARD;
		} else if (!strcmp(argv[i], "--keys") || !strcmp(argv[i], "-k")) {
			L.mode = MODE_KEYS;
		} else if (!strcmp(argv[i], "--password") && i + 1 < argc) {
			L.mode = MODE_SECRET;
			L.prompt = argv[++i];
		} else {
			printf("usage: blisslaunch [--run | --power | --clipboard | --keys | "
				"--password PROMPT]\n"
				"Opens the launcher; running it again closes it.\n"
				"  --run        start in command mode (> command)\n"
				"  --power      lock, suspend, log out, reboot, shut down\n"
				"  --clipboard  cliphist's history; Enter copies, Shift+Delete forgets\n"
				"  --keys       every keybind; Enter runs one\n"
				"  --password PROMPT  ask for a secret, shown as dots; Enter prints it\n"
				"               (exit 1 if cancelled)\n");
			return !strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ? 0 : 1;
		}
	}
	if (!take_lock())
		return 0; /* it was open: we closed it */

	signal(SIGCHLD, SIG_IGN); /* launched apps are never waited for */
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {.sa_handler = handle_signal};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	L.display = wl_display_connect(NULL);
	if (!L.display) {
		fprintf(stderr, "blisslaunch: can't connect to a Wayland compositor\n");
		return 1;
	}
	L.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	L.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	struct wl_registry *registry = wl_display_get_registry(L.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(L.display);
	if (!L.compositor || !L.shm || !L.layer_shell) {
		fprintf(stderr, "blisslaunch: the compositor doesn't support layer-shell\n");
		return 1;
	}

	theme_load(&L.theme);
	if (L.mode == MODE_APPS)
		apps_load();
	else
		modes_load();
	if (run_mode)
		strcpy(L.query, "> ");
	results_update();

	/* The whole screen, so a click outside the box closes it; it takes the
	 * keyboard until it closes */
	L.surface = wl_compositor_create_surface(L.compositor);
	wl_surface_add_listener(L.surface, &surface_listener, NULL);
	L.layer = zwlr_layer_shell_v1_get_layer_surface(L.layer_shell, L.surface, NULL,
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "blisslaunch");
	zwlr_layer_surface_v1_add_listener(L.layer, &layer_listener, NULL);
	zwlr_layer_surface_v1_set_anchor(L.layer,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(L.layer, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(L.layer,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	wl_surface_commit(L.surface);
	L.opened = now_ms();

	L.running = true;
	while (L.running) {
		while (wl_display_prepare_read(L.display) != 0)
			wl_display_dispatch_pending(L.display);
		wl_display_flush(L.display);
		struct pollfd fds[] = {
			{wl_display_get_fd(L.display), POLLIN, 0},
			{L.repeat_fd, POLLIN, 0},
		};
		if (poll(fds, 2, -1) < 0) {
			wl_display_cancel_read(L.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(L.display) < 0)
				break;
		} else {
			wl_display_cancel_read(L.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break;
		if (wl_display_dispatch_pending(L.display) < 0)
			break;
		if (fds[1].revents) {
			uint64_t n;
			if (read(L.repeat_fd, &n, sizeof(n)) > 0 && L.repeat_key)
				for (uint64_t i = 0; i < n && L.running; i++)
					handle_key(L.repeat_key);
		}
	}

	/* Hand the keyboard back before the launched app maps */
	zwlr_layer_surface_v1_destroy(L.layer);
	wl_surface_destroy(L.surface);
	wl_display_flush(L.display);
	for (int i = 0; i < 2; i++)
		buffer_destroy(&L.buffers[i]);
	apps_free();
	modes_free();
	wl_display_disconnect(L.display);
	/* A bind picked from --keys: now the keyboard is back where it was, so
	 * commands like close or fullscreen find the window you were in */
	if (L.after[0])
		bliss_command(L.after);
	if (L.mode == MODE_SECRET) {
		if (L.answered)
			printf("%s\n", L.query);
		explicit_bzero(L.query, sizeof(L.query));
		return L.answered ? 0 : 1;
	}
	return 0;
}
