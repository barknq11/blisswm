#ifndef BLISSBAR_H
#define BLISSBAR_H

#include <cairo.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <wayland-client.h>

#include "../common/icon.h"
#include "../common/shm.h"
#include "../common/theme.h"

#define BAR_HEIGHT 30
#define MAX_WORKSPACES 10
#define MAX_HITS 32

/* Things on the bar the pointer can act on */
enum module {
	MOD_NONE,
	MOD_WORKSPACE, /* index = workspace number */
	MOD_NETWORK,
	MOD_VOLUME,
	MOD_BRIGHTNESS,
	MOD_CLOCK,
	MOD_DATE,   /* beside the clock; both open the calendar */
	MOD_TRAY,   /* index = tray item */
	MOD_LAYOUT, /* keyboard layout */
	MOD_BELL,   /* notifications: history, do-not-disturb */
	MOD_POWER,
	MOD_MEDIA,  /* what's playing: play/pause, next, previous */
	MOD_RECORD, /* a screen recording: click stops it */
	MOD_REC_MIC, /* its microphone: click mutes or unmutes it */
	MOD_BLUETOOTH, /* shown while a device is connected */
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
	bool urgent; /* a window opened there while you were elsewhere */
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


	/* Keyboard layouts, from blisswm */
	char kb_codes[4][8];
	char kb_names[4][48]; /* "English (US)": for the OSD when it switches */
	int kb_count, kb_active;

	/* blissnotify's do-not-disturb */
	bool dnd_known, dnd;

	/* Pointer */
	struct bar_output *pointer_output;
	double pointer_x;
	enum module hover_module;
	int hover_index;
	double scroll_acc;
	uint32_t button_serial; /* the last press, for popup grabs */
	bool pointer_in_menu;
	bool pointer_in_panel;
};

extern struct bar bar;

/* main.c */
void bar_redraw(void);
void spawn(const char *const argv[]);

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

/* panel.c: popups under the bar's modules */
enum panel_id {
	PANEL_NONE, PANEL_CALENDAR, PANEL_HISTORY, PANEL_POWER, PANEL_MEDIA, PANEL_SOUND,
	PANEL_NETWORK,
};
struct panel_kind {
	void (*open)(void);  /* optional */
	void (*close)(void); /* optional */
	void (*size)(int *width, int *height); /* asked once, when it opens */
	void (*draw)(cairo_t *cr, int width, int height);
	bool (*motion)(double x, double y); /* -1, -1 on leave; true to redraw */
	void (*press)(double x, double y, uint32_t button); /* on release, like menus */
	void (*scroll)(int steps); /* optional */
	void (*down)(double x, double y, uint32_t button); /* optional: a button went down */
	void (*drag)(double x, double y); /* optional: moved with it held down */
};
extern const struct panel_kind calendar_panel, history_panel, power_panel, media_panel,
	sound_panel, network_panel;

/* sound.c: the sound panel; audio.c tells it the sound server changed */
void sound_changed(void);
void panel_toggle(enum panel_id id, struct bar_output *o, int anchor_x, int anchor_width,
	uint32_t serial);
void panel_close(void);
enum panel_id panel_open_id(void);
void panel_redraw(void);
void panel_output_gone(struct bar_output *o);
bool panel_owns(struct wl_surface *surface);
void panel_pointer_motion(double x, double y);
void panel_pointer_leave(void);
void panel_pointer_button(uint32_t button, uint32_t state);
void panel_pointer_scroll(int steps);

/* Drawing helpers for panels */
enum panel_font {
	PF_TEXT, PF_BOLD, PF_SMALL, PF_TINY, PF_TITLE, PF_ICON, PF_ICON_BIG,
	PF_AR, PF_AR_BOLD, PF_AR_SMALL, /* Arabic: the Hijri calendar */
	PF_COUNT,
};
void panel_text_size(cairo_t *cr, enum panel_font f, const char *s, int max_width,
	int lines, bool markup, int *width, int *height);
int panel_text(cairo_t *cr, enum panel_font f, const char *s, double x, double y,
	struct color c, int max_width, int lines, bool markup);
void panel_text_centred(cairo_t *cr, enum panel_font f, const char *s,
	double x, double y, double width, double height, struct color c);
void panel_fill(cairo_t *cr, double x, double y, double width, double height, struct color c);
bool panel_inside(double px, double py, double x, double y, double width, double height);

/* history.c: blissnotify tells us when its history changes */
void history_changed(void);

/* hijri.c: the Umm al-Qura calendar, through ICU */
struct hijri {
	int year, month, day; /* month 1-12 */
};
bool hijri_from_time(time_t t, struct hijri *out);
time_t hijri_to_time(int year, int month, int day);
const char *hijri_month_name(int month);
void arabic_number(int n, char *out, size_t len);
void hijri_finish(void);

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

/* osd.c: the volume and brightness popup */
enum osd_kind { OSD_VOLUME, OSD_BRIGHTNESS, OSD_NIGHTLIGHT, OSD_LAYOUT };
void osd_show_layout(const char *name); /* the layout just switched to */
int osd_init(void); /* its hide timer's fd */
void osd_show(enum osd_kind kind, int value, bool muted);
void osd_timer(void);
void osd_finish(void);

/* dnd.c: blissnotify's do-not-disturb over D-Bus */
void dnd_init(void);

/* record.c: a screen recording in progress (blissshot record) */
int record_init(void); /* the runtime dir's inotify fd */
int record_tick_fd(void);
void record_readable(void);
void record_tick(void);
bool record_visible(bool *mic, char *label, size_t len);

/* media.c: MPRIS players, shown while something plays */
void media_init(void);
bool media_visible(bool *playing, char *label, size_t len);
void media_click(uint32_t button);
int media_tick_fd(void); /* every second while the panel is open */
cairo_surface_t *media_cover_small(void); /* the song's cover for the bar, or NULL */
double media_progress(void); /* 0 to 1, or -1 */
void media_control(int which); /* 0 previous, 1 play/pause, 2 next */
void media_scroll_volume(int steps);
int sound_stream_of(const char *name);
void media_tick(void);
void dnd_toggle(void);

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

/* proc.c: shell scripts in the background, their output when they end */
#define MAX_PROCS 4
typedef void (*proc_done)(int status, char *out, void *data);
bool proc_run(const char *script, const char *const args[], proc_done done, void *data);
int proc_fd(int slot);
void proc_readable(int slot);

/* wifi.c: wired and Wi-Fi through nmcli */
#define MAX_WIFI 32
#define MAX_WIRED 4
struct wifi_net {
	char ssid[64];
	int signal; /* 0-100 */
	bool secured, active, saved;
};
struct wired_dev {
	char dev[32], conn[64];
	bool connected, unplugged, connecting;
};
void wifi_refresh(const char *rescan); /* "no", "auto" or "yes" */
void wifi_refresh_now(void);
bool wifi_hw(void);
bool wifi_enabled(void);
int wifi_count(void);
const struct wifi_net *wifi_net(int i);
int wired_count(void);
const struct wired_dev *wired_dev(int i);
const char *wifi_busy(void);
void wifi_set_enabled(bool on);
void wifi_activate(int i);
void wifi_forget(int i);
void wired_connect(int i);

/* bluetooth.c: BlueZ over the system bus */
#define MAX_BT 48
enum bt_busy { BT_IDLE, BT_CONNECTING, BT_DISCONNECTING, BT_PAIRING };
struct bt_device {
	char path[96], name[128], real_name[128], icon[48], address[24];
	bool paired, connected, trusted, has_rssi;
	int rssi, battery; /* battery -1 if unknown */
	time_t seen;
	enum bt_busy busy;
};
int bt_init(void); /* the bus fd, or -1 */
short bt_events(void);
void bt_dispatch(void);
bool bt_present(void);
bool bt_powered(void);
bool bt_discovering(void);
int bt_list(const struct bt_device **out, int max);
bool bt_connected_summary(char *label, size_t len);
void bt_set_powered(bool on);
void bt_scan(bool on);
void bt_activate(const struct bt_device *d);
void bt_forget(const struct bt_device *d);

/* netpanel.c: the network panel */
void netpanel_changed(void);
int netpanel_tick_fd(void);
void netpanel_tick(void);

/* net.c: netlink tells us when links, addresses or routes change */
int net_init(void);
void net_readable(void);
void net_refresh(void);

#endif
