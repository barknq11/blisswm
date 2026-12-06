#ifndef BLISSNOTIFY_H
#define BLISSNOTIFY_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wayland-client.h>

#include "../common/shm.h"
#include "../common/theme.h"

#define POPUP_WIDTH 360
#define MARGIN 10       /* from the screen edge */
#define SPACING 8       /* between popups */
#define MAX_SHOWN 5
#define MAX_ACTIONS 4
#define MAX_HISTORY 30
#define MAX_MISSED 30 /* remembered while a fullscreen window keeps us quiet */
#define ICON_SIZE 40
#define DEFAULT_TIMEOUT 5000 /* ms, when the app leaves it to us */

/* Closed reasons, from the spec */
enum close_reason {
	CLOSE_EXPIRED = 1,
	CLOSE_DISMISSED = 2,
	CLOSE_CALLED = 3, /* the app asked */
};

struct action {
	char *key, *label;
	int x, y, width, height; /* the button, within the popup */
};

struct notification {
	struct wl_list link; /* notify.shown or notify.history, newest first */
	uint32_t id;
	char *app, *summary, *body; /* body is valid Pango markup */
	char *desktop_entry;
	char *icon_name;  /* a themed icon for it, for the bar's history */
	time_t received;
	cairo_surface_t *icon;
	struct action actions[MAX_ACTIONS];
	int nactions;
	bool has_default; /* a "default" action: clicking the popup runs it */
	int urgency;      /* 0 low, 1 normal, 2 critical */
	bool transient;   /* don't keep it in history */
	bool resident;    /* stays after an action */
	bool summary_popup; /* ours: "3 notifications while you were away" */

	int timeout;      /* ms; 0 never */
	uint64_t expires; /* ms, CLOCK_MONOTONIC; 0 while paused or never */
	uint64_t remaining;

	/* Layout and animation, in surface coordinates */
	int height;
	double y, y_from, y_to;
	uint64_t y_start, appeared;
	bool closing;
	uint64_t close_start;
	enum close_reason close_reason;
};

struct notify {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	struct xdg_activation_v1 *activation;
	bool running;

	/* One layer surface holds every popup; it exists only while there's
	 * something to show */
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	bool configured;
	int width, height; /* what we asked for */
	struct buffer buffers[2];
	struct wl_callback *frame;
	bool dirty;

	struct wl_list shown;   /* on screen, newest first */
	struct wl_list history; /* closed, newest first */
	int history_len;
	uint32_t next_id;

	struct theme theme;
	bool dnd;            /* do not disturb, by hand */
	bool dnd_fullscreen; /* ...or because a fullscreen window has focus */
	uint32_t missed[MAX_MISSED]; /* what came meanwhile, oldest first */
	int nmissed;

	/* Pointer */
	bool pointer_inside;
	double pointer_x, pointer_y;
	struct notification *hovered;
	uint32_t last_serial;
};

extern struct notify notify;

/* main.c */
uint64_t now_ms(void);
void notify_redraw(void);
void timers_update(void);
void request_activation(struct notification *n, const char *action);

/* popup.c: the notifications themselves */
struct notification *notification_find(uint32_t id);
void notification_show(struct notification *n);
void notification_close(struct notification *n, enum close_reason reason);
void notification_free(struct notification *n);
void notification_restore(uint32_t id); /* 0: the newest */
bool notification_forget(uint32_t id);   /* 0: all of them */
void notifications_dismiss_all(void);
void notifications_expire(void);
bool notify_quiet(void);
void notify_set_dnd(bool dnd);
void notify_fullscreen_ended(void);
bool popups_animating(void);
void popups_layout(int *total_height);
void popups_draw(cairo_t *cr);
struct notification *popup_at(double x, double y);
void popup_click(struct notification *n, double x, double y, uint32_t button);
void popups_input_region(struct wl_region *region);

/* dbus.c: org.freedesktop.Notifications */
int dbus_init(void); /* the bus fd, or -1 if another daemon has the name */
int dbus_events(void);
int dbus_timeout(void);
void dbus_dispatch(void);
void dbus_closed(uint32_t id, enum close_reason reason);
void dbus_dnd_changed(void);
void dbus_history_changed(void);
void dbus_action_invoked(uint32_t id, const char *key, const char *token);
int dbus_client(int argc, char *argv[]); /* blissnotify dnd|restore|dismiss */

#endif
