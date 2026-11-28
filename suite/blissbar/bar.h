#ifndef BLISSBAR_H
#define BLISSBAR_H

#include <cairo.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-client.h>

#define BAR_HEIGHT 30
#define MAX_WORKSPACES 10
#define MAX_HITS 32

struct color {
	double r, g, b;
};

/* The seven colour roles every blisswm theme has */
struct theme {
	struct color bg, surface, border, accent, text, muted, urgent;
};

/* Things on the bar the pointer can act on */
enum module {
	MOD_NONE,
	MOD_WORKSPACE, /* index = workspace number */
	MOD_NETWORK,
	MOD_VOLUME,
	MOD_BRIGHTNESS,
	MOD_CLOCK,
	MOD_TRAY, /* index = tray item */
};

#define MAX_TRAY_ITEMS 24
#define TRAY_ICON_SIZE 18

enum tray_status { TRAY_ACTIVE, TRAY_PASSIVE, TRAY_ATTENTION };

struct tray_pixmap {
	int width, height;
	uint8_t data[]; /* ARGB32, network byte order */
};

struct tray_item {
	char *bus_name, *path;
	char *id; /* what the watcher lists: bus_name + path */
	bool loaded;
	char *icon_name, *attention_icon_name, *theme_path;
	char *menu_path; /* com.canonical.dbusmenu object, if it has one */
	struct tray_pixmap *pixmap, *attention_pixmap;
	enum tray_status status;
	bool is_menu;
	cairo_surface_t *icon; /* rendered at icon_size, until it changes */
	int icon_size;
	struct sd_bus_slot *props_slot, *signal_slot;
};

struct hit {
	int x, width;
	enum module module;
	int index;
};

struct buffer {
	struct wl_buffer *wl_buffer;
	void *data;
	size_t size;
	int width, height; /* pixels */
	cairo_surface_t *cairo;
	bool busy;
};

struct bar_output {
	struct wl_list link;
	struct wl_output *wl_output;
	uint32_t global;
	char *name;
	int scale;

	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	int width, height; /* logical */
	bool configured;
	struct buffer buffers[2];
	struct wl_callback *frame;
	bool dirty;

	struct hit hits[MAX_HITS];
	int nhits;
};

struct workspace {
	bool active, focused;
	int windows;
};

struct bar {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct xdg_wm_base *wm_base; /* for tray menus */
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wp_cursor_shape_manager_v1 *cursor_shape;
	struct wp_cursor_shape_device_v1 *cursor_device;
	struct wl_list outputs; /* bar_output.link */
	bool running;

	struct theme theme;

	/* Workspaces per output name, from blisswm */
	int ipc_fd;
	struct {
		char output[64];
		struct workspace ws[MAX_WORKSPACES];
	} screens[8];
	int nscreens;

	/* Volume of the default sink */
	bool audio_ok;
	int volume; /* percent */
	bool muted;

	/* The connection the default route goes through */
	bool net_up, net_wifi;
	char net_iface[32], net_ssid[64], net_ip[64];
	bool net_show_ip;

	/* Monitor brightness over DDC/CI */
	bool bright_ok;
	int brightness; /* percent */

	bool clock_show_date;

	/* Pointer */
	struct bar_output *pointer_output;
	double pointer_x;
	enum module hover_module;
	int hover_index;
	double scroll_acc;
	uint32_t button_serial; /* the last press, for popup grabs */
	bool pointer_in_menu;
};

extern struct bar bar;

/* main.c */
void bar_redraw(void);
void spawn(const char *const argv[]);
bool buffer_create(struct buffer *b, int width, int height);
void buffer_destroy(struct buffer *b);
/* A free buffer of this size from the pair, (re)made as needed */
struct buffer *buffer_pick(struct buffer buffers[2], int width, int height);

/* menu.c: tray menus over com.canonical.dbusmenu */
bool menu_open(struct tray_item *it, struct bar_output *o, int anchor_x, uint32_t serial);
void menu_close(void);
bool menu_is_open_for(struct tray_item *it);
void menu_item_gone(struct tray_item *it);
bool menu_owns(struct wl_surface *surface);
void menu_pointer_enter(struct wl_surface *surface, double x, double y);
void menu_pointer_motion(double x, double y);
void menu_pointer_leave(void);
void menu_pointer_button(uint32_t button, uint32_t state);

/* draw.c */
void draw_output(struct bar_output *o, cairo_t *cr);
void hit_click(enum module m, int index, uint32_t button);
void hit_scroll(enum module m, int index, int steps);

/* audio.c: volume through pactl, so it works with PulseAudio and PipeWire */
int audio_init(void); /* returns an fd to poll, or -1 */
void audio_readable(void);
bool audio_running(void);
void audio_set_volume(int percent);
void audio_toggle_mute(void);

/* brightness.c: ddcutil in the background, one call at a time */
int brightness_init(void);
int brightness_fd(void); /* the running call's output, or -1 */
void brightness_readable(void);
void brightness_set(int percent);
void brightness_refresh(void);

/* tray.c */
extern struct tray_item tray_items[MAX_TRAY_ITEMS];
extern int tray_count;
int tray_init(void); /* returns the bus fd, or -1 */
int tray_poll_events(void);
int tray_timeout(void);
void tray_dispatch(void);
cairo_surface_t *tray_icon(struct tray_item *it, int size);
struct sd_bus *tray_bus(void);
void tray_activate(struct tray_item *it, struct bar_output *o, int cell_x, uint32_t button);
void tray_scroll(struct tray_item *it, int steps);

/* icon.c */
cairo_surface_t *icon_load_name(const char *name, const char *theme_path, int size);
cairo_surface_t *icon_load_pixmap(int width, int height, const uint8_t *argb, int size);

/* net.c: netlink tells us when links, addresses or routes change */
int net_init(void);
void net_readable(void);
void net_refresh(void);

#endif
