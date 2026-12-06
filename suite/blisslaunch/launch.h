#ifndef BLISSLAUNCH_H
#define BLISSLAUNCH_H

#include <cairo.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "../common/shm.h"
#include "../common/theme.h"

#define BOX_WIDTH 580
#define INPUT_HEIGHT 52
#define ROW_HEIGHT 44
#define VISIBLE_ROWS 8
#define ICON_SIZE 28
#define MAX_RESULTS 64

struct app {
	char *id;      /* desktop file id, e.g. org.mozilla.firefox.desktop */
	char *name, *generic, *keywords, *exec, *icon_name;
	bool terminal;
	cairo_surface_t *icon; /* loaded the first time it's shown */
	bool icon_tried;
	int launches;  /* from history */
};

enum result_kind { RESULT_APP, RESULT_RUN, RESULT_MATH, RESULT_POWER, RESULT_CLIP, RESULT_KEY };

struct result {
	enum result_kind kind;
	struct app *app;
	int index; /* power action or clip */
	int score;
};

enum mode { MODE_APPS, MODE_POWER, MODE_CLIPBOARD, MODE_KEYS, MODE_SECRET };

struct launch {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wl_seat *seat;
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	bool running;

	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	bool configured;
	int width, height, scale; /* the whole output; the box sits in it */
	struct buffer buffers[2];
	struct wl_callback *frame;
	bool dirty;
	uint64_t opened;

	struct xkb_context *xkb;
	struct xkb_keymap *keymap;
	struct xkb_state *xkb_state;
	int repeat_rate, repeat_delay;
	int repeat_fd;
	xkb_keysym_t repeat_sym;
	uint32_t repeat_key;

	struct theme theme;
	char query[512];

	struct app *apps;
	int napps;
	struct result results[MAX_RESULTS];
	int nresults;
	int selected, scroll;
	char math[64]; /* the answer, when the query is arithmetic */
	enum mode mode;
	int armed; /* power action waiting for a second Enter, or -1 */

	double pointer_x, pointer_y;
	double scroll_acc;
	char after[512]; /* a bind's command, sent to blisswm once we've closed */
	const char *prompt; /* --password: what it's for */
	bool answered;      /* --password: Enter, not Escape */
};

extern struct launch L;

/* main.c */
void launch_redraw(void);
void launch_quit(void);
uint64_t now_ms(void);

/* apps.c: what can be launched */
void apps_load(void);
void apps_free(void);
void results_update(void);
void result_activate(int index);
cairo_surface_t *app_icon(struct app *a);

/* modes.c: --power, --clipboard and --keys */
void modes_load(void);
void modes_free(void);
void modes_results(const char *query);
bool modes_activate(struct result *r); /* false: waiting for a second Enter */
void modes_delete(int result);
const char *clip_text(int index, char *out, size_t len);
bool clip_is_image(int index);
void key_text(int index, const char **keys, const char **command, bool *runnable);

/* draw.c */
struct box {
	int x, y, width, height;
};
struct box launcher_box(void);
void launcher_draw(cairo_t *cr);
bool launcher_fading(void);
int row_at(double x, double y); /* -1 outside the list */

/* math.c */
bool math_eval(const char *expr, double *out);

#endif
