#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <linux/input-event-codes.h>

#include "cursor-shape-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "lock.h"

/* blisslock: the blisswm suite's lock screen, on ext-session-lock. The
 * compositor shows nothing but our surfaces until we unlock, and stays
 * locked if we die, so a crash can't leave the session open.
 *
 *   blisslock      lock now
 *   blisslock -f   lock, then go to the background once locked (for idle
 *                  daemons and before-sleep hooks, which wait for it) */

struct lock K = {.repeat_fd = -1, .media_hover = -1};


uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- drawing ---- */

static void render(struct lock_output *o);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	struct lock_output *o = data;
	wl_callback_destroy(cb);
	o->frame = NULL;
	if (o->dirty || lock_animating())
		render(o);
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void render(struct lock_output *o) {
	if (!o->configured || o->frame) {
		o->dirty = true;
		return;
	}
	int pw = o->width * o->scale, ph = o->height * o->scale;
	if (!o->background)
		o->background = background_load(pw, ph);
	struct buffer *b = buffer_pick(K.shm, o->buffers, pw, ph);
	if (!b) {
		o->dirty = true;
		return;
	}
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, o->scale, o->scale);
	lock_draw(o, cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(o->surface, o->scale);
	wl_surface_attach(o->surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(o->surface, 0, 0, pw, ph);
	o->frame = wl_surface_frame(o->surface);
	wl_callback_add_listener(o->frame, &frame_listener, o);
	wl_surface_commit(o->surface);
	b->busy = true;
	o->dirty = false;
}

void lock_redraw(void) {
	struct lock_output *o;
	wl_list_for_each(o, &K.outputs, link) {
		o->dirty = true;
		if (!o->frame)
			render(o);
	}
}

/* ---- lock surfaces ---- */

static void lock_surface_configure(void *data, struct ext_session_lock_surface_v1 *ls,
		uint32_t serial, uint32_t width, uint32_t height) {
	struct lock_output *o = data;
	ext_session_lock_surface_v1_ack_configure(ls, serial);
	if ((int)width != o->width || (int)height != o->height) {
		/* A new size wants a new blurred copy */
		if (o->background)
			cairo_surface_destroy(o->background);
		o->background = NULL;
	}
	o->width = width;
	o->height = height;
	o->configured = true;
	render(o);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = {
	.configure = lock_surface_configure,
};

static void output_add_surface(struct lock_output *o) {
	if (o->surface || !K.lock)
		return;
	o->surface = wl_compositor_create_surface(K.compositor);
	o->lock_surface = ext_session_lock_v1_get_lock_surface(K.lock, o->surface, o->wl_output);
	ext_session_lock_surface_v1_add_listener(o->lock_surface, &lock_surface_listener, o);
}

static void output_scale(void *data, struct wl_output *wo, int32_t factor) {
	struct lock_output *o = data;
	o->scale = factor > 0 ? factor : 1;
}

static void output_geometry(void *data, struct wl_output *wo, int32_t x, int32_t y, int32_t pw,
		int32_t ph, int32_t sub, const char *make, const char *model, int32_t t) {}
static void output_mode(void *data, struct wl_output *wo, uint32_t f, int32_t w, int32_t h,
		int32_t r) {}
static void output_done(void *data, struct wl_output *wo) {
	output_add_surface(data);
}
static void output_name(void *data, struct wl_output *wo, const char *name) {}
static void output_description(void *data, struct wl_output *wo, const char *d) {}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

static void output_destroy(struct lock_output *o) {
	if (o->frame)
		wl_callback_destroy(o->frame);
	for (int i = 0; i < 2; i++)
		buffer_destroy(&o->buffers[i]);
	if (o->background)
		cairo_surface_destroy(o->background);
	if (o->lock_surface)
		ext_session_lock_surface_v1_destroy(o->lock_surface);
	if (o->surface)
		wl_surface_destroy(o->surface);
	wl_output_release(o->wl_output);
	wl_list_remove(&o->link);
	free(o);
}

/* ---- the lock itself ---- */

static bool daemonize;

static void lock_locked(void *data, struct ext_session_lock_v1 *lock) {
	K.locked = true;
	if (daemonize) {
		/* Locked: whoever started us (an idle daemon, a sleep hook) can go
		 * on. The child keeps the connection. */
		pid_t pid = fork();
		if (pid > 0)
			_exit(0);
		if (pid == 0) {
			setsid();
			int null = open("/dev/null", O_RDWR);
			if (null >= 0) {
				dup2(null, STDIN_FILENO);
				dup2(null, STDOUT_FILENO);
				dup2(null, STDERR_FILENO);
			}
		}
	}
}

static void lock_finished(void *data, struct ext_session_lock_v1 *lock) {
	/* Refused (another locker has it) or taken away */
	if (!K.locked)
		fprintf(stderr, "blisslock: the compositor wouldn't lock (is another locker running?)\n");
	K.running = false;
}

static const struct ext_session_lock_v1_listener lock_listener = {
	.locked = lock_locked,
	.finished = lock_finished,
};

/* ---- keyboard ---- */

static void clear_password(void) {
	explicit_bzero(K.password, MAX_PASSWORD);
	K.password_len = 0;
}

static void submit(void) {
	if (K.state == STATE_CHECKING || K.password_len == 0)
		return;
	K.state = STATE_CHECKING;
	auth_start(K.password);
	clear_password();
	lock_redraw();
}

/* Media and volume keys: the compositor's binds sleep while locked */
static bool media_key(xkb_keysym_t sym) {
	switch (sym) {
	case XKB_KEY_XF86AudioPlay:
	case XKB_KEY_XF86AudioPause:
		media_action(MEDIA_PLAY);
		return true;
	case XKB_KEY_XF86AudioNext:
		media_action(MEDIA_NEXT);
		return true;
	case XKB_KEY_XF86AudioPrev:
		media_action(MEDIA_PREV);
		return true;
	case XKB_KEY_XF86AudioRaiseVolume:
		media_volume(1);
		return true;
	case XKB_KEY_XF86AudioLowerVolume:
		media_volume(-1);
		return true;
	case XKB_KEY_XF86AudioMute:
		media_volume(0);
		return true;
	}
	return false;
}

static void handle_key(uint32_t key) {
	xkb_keysym_t sym = xkb_state_key_get_one_sym(K.xkb_state, key);
	if (media_key(sym))
		return;
	if (K.state == STATE_CHECKING)
		return; /* wait for PAM's answer */
	bool ctrl = xkb_state_mod_name_is_active(K.xkb_state, XKB_MOD_NAME_CTRL,
		XKB_STATE_MODS_EFFECTIVE) > 0;
	switch (sym) {
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		submit();
		return;
	case XKB_KEY_Escape:
		clear_password();
		break;
	case XKB_KEY_BackSpace:
		if (ctrl) {
			clear_password();
		} else if (K.password_len) {
			size_t len = K.password_len - 1;
			while (len > 0 && (K.password[len] & 0xc0) == 0x80)
				len--;
			explicit_bzero(K.password + len, K.password_len - len);
			K.password_len = len;
		}
		break;
	default:
		if (ctrl && sym == XKB_KEY_u) {
			clear_password();
			break;
		}
		char utf8[16];
		int n = xkb_state_key_get_utf8(K.xkb_state, key, utf8, sizeof(utf8));
		if (n > 0 && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f &&
				K.password_len + n < MAX_PASSWORD) {
			memcpy(K.password + K.password_len, utf8, n);
			K.password_len += n;
		}
		explicit_bzero(utf8, sizeof(utf8));
		break;
	}
	K.state = K.password_len ? STATE_TYPING : STATE_IDLE;
	lock_redraw();
}

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd,
		uint32_t size) {
	char *map = format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ?
		mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	close(fd);
	if (map == MAP_FAILED)
		return;
	struct xkb_keymap *km = xkb_keymap_new_from_string(K.xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km)
		return;
	xkb_state_unref(K.xkb_state);
	xkb_keymap_unref(K.keymap);
	K.keymap = km;
	K.xkb_state = xkb_state_new(km);
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s, struct wl_array *keys) {}

static void stop_repeat(void) {
	struct itimerspec off = {0};
	timerfd_settime(K.repeat_fd, 0, &off, NULL);
	K.repeat_key = 0;
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
		struct wl_surface *s) {
	stop_repeat();
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
		uint32_t key, uint32_t state) {
	if (!K.xkb_state)
		return;
	uint32_t code = key + 8;
	if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
		if (code == K.repeat_key)
			stop_repeat();
		return;
	}
	handle_key(code);
	/* Only Backspace and the volume keys repeat: a held letter shouldn't
	 * fill the field */
	xkb_keysym_t sym = xkb_state_key_get_one_sym(K.xkb_state, code);
	if ((sym == XKB_KEY_BackSpace || sym == XKB_KEY_XF86AudioRaiseVolume ||
			sym == XKB_KEY_XF86AudioLowerVolume) && K.repeat_rate > 0) {
		K.repeat_key = code;
		struct itimerspec spec = {
			.it_value = {K.repeat_delay / 1000, (K.repeat_delay % 1000) * 1000000L},
			.it_interval = {0, 1000000000L / K.repeat_rate},
		};
		timerfd_settime(K.repeat_fd, 0, &spec, NULL);
	}
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
		uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
	if (!K.xkb_state)
		return;
	xkb_state_update_mask(K.xkb_state, dep, lat, lock, 0, 0, group);
	bool caps = xkb_state_mod_name_is_active(K.xkb_state, XKB_MOD_NAME_CAPS,
		XKB_STATE_MODS_LOCKED) > 0;
	if (caps != K.caps) {
		K.caps = caps;
		lock_redraw();
	}
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
	K.repeat_rate = rate;
	K.repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap,
	.enter = keyboard_enter,
	.leave = keyboard_leave,
	.key = keyboard_key,
	.modifiers = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

/* ---- pointer: only for the media buttons ---- */

static void set_hover(int target) {
	if (target != K.media_hover) {
		K.media_hover = target;
		lock_redraw();
	}
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
	K.pointer_output = NULL;
	struct lock_output *o;
	wl_list_for_each(o, &K.outputs, link)
		if (o->surface == surface)
			K.pointer_output = o;
	if (K.cursor_device)
		wp_cursor_shape_device_v1_set_shape(K.cursor_device, serial,
			WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	if (K.pointer_output)
		set_hover(lock_media_target(K.pointer_output, wl_fixed_to_double(x),
			wl_fixed_to_double(y)));
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
		struct wl_surface *surface) {
	K.pointer_output = NULL;
	set_hover(-1);
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x,
		wl_fixed_t y) {
	if (K.pointer_output)
		set_hover(lock_media_target(K.pointer_output, wl_fixed_to_double(x),
			wl_fixed_to_double(y)));
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
		uint32_t button, uint32_t state) {
	if (button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_RELEASED && K.media_hover >= 0)
		media_action(K.media_hover);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
		wl_fixed_t value) {}
static void pointer_frame(void *data, struct wl_pointer *p) {}
static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source) {}
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis) {}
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
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !K.keyboard) {
		K.keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(K.keyboard, &keyboard_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !K.pointer) {
		K.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(K.pointer, &pointer_listener, NULL);
		if (K.cursor_shape)
			K.cursor_device = wp_cursor_shape_manager_v1_get_pointer(K.cursor_shape, K.pointer);
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version) {
	if (!strcmp(interface, wl_compositor_interface.name)) {
		K.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
	} else if (!strcmp(interface, wl_shm_interface.name)) {
		K.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	} else if (!strcmp(interface, ext_session_lock_manager_v1_interface.name)) {
		K.manager = wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1);
	} else if (!strcmp(interface, wp_cursor_shape_manager_v1_interface.name)) {
		K.cursor_shape = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
	} else if (!strcmp(interface, wl_seat_interface.name) && !K.seat) {
		K.seat = wl_registry_bind(registry, name, &wl_seat_interface, version < 5 ? version : 5);
		wl_seat_add_listener(K.seat, &seat_listener, NULL);
	} else if (!strcmp(interface, wl_output_interface.name)) {
		struct lock_output *o = calloc(1, sizeof(*o));
		if (!o)
			return;
		o->global = name;
		o->scale = 1;
		o->wl_output = wl_registry_bind(registry, name, &wl_output_interface,
			version < 4 ? version : 4);
		wl_output_add_listener(o->wl_output, &output_listener, o);
		wl_list_insert(K.outputs.prev, &o->link);
	}
}

static void registry_global_remove(void *data, struct wl_registry *r, uint32_t name) {
	struct lock_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &K.outputs, link)
		if (o->global == name)
			output_destroy(o);
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- main loop ---- */

static int minute_timer(void) {
	int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	struct itimerspec spec = {
		.it_value = {now.tv_sec - now.tv_sec % 60 + 60, 0},
		.it_interval = {60, 0},
	};
	timerfd_settime(fd, TFD_TIMER_ABSTIME, &spec, NULL);
	return fd;
}

int main(int argc, char *argv[]) {
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--daemonize")) {
			daemonize = true;
		} else {
			printf("usage: blisslock [-f]\n"
				"Locks the session; -f goes to the background once it's locked.\n");
			return strcmp(argv[i], "-h") && strcmp(argv[i], "--help");
		}
	}
	/* Nothing in here should be swapped to disk or dumped */
	K.password = malloc(MAX_PASSWORD);
	if (!K.password)
		return 1;
	mlock(K.password, MAX_PASSWORD);
	memset(K.password, 0, MAX_PASSWORD);
	signal(SIGPIPE, SIG_IGN);

	wl_list_init(&K.outputs);
	K.display = wl_display_connect(NULL);
	if (!K.display) {
		fprintf(stderr, "blisslock: can't connect to a Wayland compositor\n");
		return 1;
	}
	K.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	K.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	struct wl_registry *registry = wl_display_get_registry(K.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(K.display);
	if (!K.compositor || !K.shm || !K.manager) {
		fprintf(stderr, "blisslock: the compositor doesn't support ext-session-lock\n");
		return 1;
	}
	theme_load(&K.theme);
	int auth_fd = auth_init();
	int clock_fd = minute_timer();
	int wrong_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	int media_fd = media_init();

	K.lock = ext_session_lock_manager_v1_lock(K.manager);
	ext_session_lock_v1_add_listener(K.lock, &lock_listener, NULL);
	struct lock_output *o;
	wl_list_for_each(o, &K.outputs, link)
		output_add_surface(o);

	bool unlocked = false;
	K.running = true;
	while (K.running) {
		while (wl_display_prepare_read(K.display) != 0)
			wl_display_dispatch_pending(K.display);
		wl_display_flush(K.display);
		struct pollfd fds[] = {
			{wl_display_get_fd(K.display), POLLIN, 0},
			{K.repeat_fd, POLLIN, 0},
			{auth_fd, POLLIN, 0},
			{clock_fd, POLLIN, 0},
			{wrong_fd, POLLIN, 0},
			{media_fd, media_events(), 0},
			{media_tick_fd(), POLLIN, 0},
		};
		if (poll(fds, 7, -1) < 0) {
			wl_display_cancel_read(K.display);
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(K.display) < 0)
				break;
		} else {
			wl_display_cancel_read(K.display);
		}
		if (fds[0].revents & (POLLERR | POLLHUP))
			break;
		if (wl_display_dispatch_pending(K.display) < 0)
			break;

		uint64_t n;
		if (fds[1].revents && read(K.repeat_fd, &n, sizeof(n)) > 0 && K.repeat_key)
			for (uint64_t i = 0; i < n; i++)
				handle_key(K.repeat_key);
		bool ok;
		if (fds[2].revents && auth_result(&ok)) {
			if (ok) {
				unlocked = true;
				K.running = false;
			} else {
				K.attempts++;
				K.state = STATE_WRONG;
				K.wrong_at = now_ms();
				struct itimerspec spec = {.it_value = {1, 600000000L}};
				timerfd_settime(wrong_fd, 0, &spec, NULL);
				lock_redraw();
			}
		}
		if (fds[3].revents && read(clock_fd, &n, sizeof(n)) >= 0)
			lock_redraw();
		if (fds[4].revents && read(wrong_fd, &n, sizeof(n)) > 0 && lock_wrong_expired()) {
			K.state = K.password_len ? STATE_TYPING : STATE_IDLE;
			lock_redraw();
		}
		if (fds[5].revents)
			media_dispatch();
		if (fds[6].revents)
			media_tick();
	}

	clear_password();
	if (unlocked && K.lock) {
		ext_session_lock_v1_unlock_and_destroy(K.lock);
		wl_display_roundtrip(K.display);
	}
	struct lock_output *tmp;
	wl_list_for_each_safe(o, tmp, &K.outputs, link)
		output_destroy(o);
	wl_display_disconnect(K.display);
	return unlocked ? 0 : 1;
}
