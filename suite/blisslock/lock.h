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

	struct wl_pointer *pointer;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	struct lock_output *pointer_output;
	int media_hover; /* enum media_button, or -1 */
};

extern struct lock K;

/* main.c */
uint64_t now_ms(void);
void lock_redraw(void);

/* auth.c: PAM on a thread, so the screen stays responsive while it thinks */
int auth_init(void); /* fd that becomes readable with a result */
void auth_start(const char *password);
bool auth_result(bool *ok); /* after the fd fired */

/* media.c: what's playing, over MPRIS */
#define MEDIA_ART 56
enum media_button { MEDIA_PREV, MEDIA_PLAY, MEDIA_NEXT };
struct media_info {
	const char *title, *artist;
	bool playing;
	double progress; /* 0..1, or < 0 if the length isn't known */
	cairo_surface_t *cover; /* MEDIA_ART * 2 square, or NULL */
};
int media_init(void); /* the bus fd, or -1 */
short media_events(void);
void media_dispatch(void);
int media_tick_fd(void);
void media_tick(void);
bool media_now(struct media_info *out);
void media_action(enum media_button b);
void media_volume(int dir); /* +1, -1, or 0 to mute */

/* draw.c */
cairo_surface_t *background_load(int width, int height);
void lock_draw(struct lock_output *o, cairo_t *cr);
bool lock_animating(void);
bool lock_wrong_expired(void);
int lock_media_target(struct lock_output *o, double x, double y); /* button or -1 */

#endif
