#ifndef BLISSLOCK_H
#define BLISSLOCK_H

#include <cairo.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "../common/shm.h"
#include "../common/theme.h"

#define MAX_PASSWORD 256

enum lock_state {
	STATE_IDLE,     /* nothing typed */
	STATE_TYPING,
	STATE_CHECKING, /* PAM is deciding */
	STATE_WRONG,    /* shown for a moment after a failed try */
};

struct lock_output {
	struct wl_list link;
	struct wl_output *wl_output;
	uint32_t global;
	int scale;
	struct wl_surface *surface;
	struct ext_session_lock_surface_v1 *lock_surface;
	int width, height;
	bool configured;
	struct buffer buffers[2];
	struct wl_callback *frame;
	bool dirty;
	cairo_surface_t *background; /* the blurred wallpaper, small; drawn scaled */
};

struct lock {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct wl_keyboard *keyboard;
	struct ext_session_lock_manager_v1 *manager;
	struct ext_session_lock_v1 *lock;
	struct wl_list outputs;
	bool locked, running;

	struct xkb_context *xkb;
	struct xkb_keymap *keymap;
	struct xkb_state *xkb_state;
	int repeat_rate, repeat_delay, repeat_fd;
	uint32_t repeat_key;

	struct theme theme;
	char *password; /* mlock'd, MAX_PASSWORD bytes */
	size_t password_len;
	enum lock_state state;
	uint64_t wrong_at;
	bool caps;
	int attempts;
};

extern struct lock K;

/* main.c */
uint64_t now_ms(void);
void lock_redraw(void);

/* auth.c: PAM on a thread, so the screen stays responsive while it thinks */
int auth_init(void); /* fd that becomes readable with a result */
void auth_start(const char *password);
bool auth_result(bool *ok); /* after the fd fired */

/* draw.c */
cairo_surface_t *background_load(int width, int height);
void lock_draw(struct lock_output *o, cairo_t *cr);
bool lock_animating(void);
bool lock_wrong_expired(void);

#endif
