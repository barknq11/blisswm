#ifndef BLISSWM_H
#define BLISSWM_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/xwayland/xwayland.h>
#include <xkbcommon/xkbcommon.h>
/* SceneFX: the wlroots scene API plus blur and shadows */
#include <scenefx/types/wlr_scene.h>

#define NUM_WORKSPACES 10
#define SCRATCH_HIDDEN (-1) /* workspace of a drop-down that's slid away */
#define SCRATCH_NAME_MAX 32

struct wlr_foreign_toplevel_handle_v1;
struct wlr_ext_foreign_toplevel_handle_v1;
struct wlr_session_lock_v1;
struct bsp_node;
#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))

/* Scene layers, bottom to top. LAYER_SHELL_* hold layer-shell surfaces. */
enum layer {
	LAYER_BG,
	LAYER_SHELL_BACKGROUND,
	LAYER_SHELL_BOTTOM,
	LAYER_BLUR,       /* cached blur of everything below, for windows to show */
	LAYER_TILE,
	LAYER_FLOAT,
	LAYER_SHELL_TOP,
	LAYER_FULLSCREEN, /* above bars, so games and videos cover them */
	LAYER_SHELL_OVERLAY,
	LAYER_POPUP,      /* menus of layer surfaces */
	LAYER_OVERVIEW,   /* every workspace at once, over everything but the lock */
	LAYER_LOCK,       /* lock screen: covers and blocks everything */
	LAYER_COUNT,
};

/* First member of everything a scene node's data can point at */
enum node_kind {
	KIND_TOPLEVEL = 1,
	KIND_LAYER,
};

enum cursor_mode {
	CURSOR_PASSTHROUGH,
	CURSOR_MOVE,
	CURSOR_RESIZE,
	CURSOR_TILE_MOVE,   /* drag a tiled window to another slot */
	CURSOR_TILE_RESIZE, /* drag the master/stack split */
};

struct bliss_output {
	struct wl_list link;
	struct wlr_output *wlr_output;
	struct wlr_scene_output *scene_output;
	struct wlr_scene_rect *background;
	struct wlr_scene_rect *lock_bg; /* shown while the session is locked */
	struct wlr_scene_optimized_blur *blur;
	struct wlr_box box;   /* full output, layout coords */
	struct wlr_box usable; /* minus space reserved by bars */
	struct wl_list layers; /* bliss_layer.link */
	int workspace;
	int prev_workspace; /* for `workspace back` */
	bool tiled_alone; /* one tiled window: it fills the usable area */
	uint32_t urgent; /* workspaces lit by a window that opened there, by bit */
	bool gamma_dirty; /* night light switched: set the gamma ramp next frame */
	/* DPMS: off keeps its place and windows; on comes back in this mode */
	bool powered;
	struct wlr_output_mode *mode;
	int mode_width, mode_height, mode_refresh;
	struct bsp_node *bsp[NUM_WORKSPACES]; /* dwindle trees */
	int nmaster;
	float mfact;

	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

struct bliss_toplevel {
	enum node_kind kind;
	struct wl_list link;       /* server.toplevels, tiling order */
	struct wl_list focus_link; /* server.focus_stack, most recent first */
	bool x11;
	bool unmanaged; /* X11 override-redirect: menus, tooltips, drag icons */
	union {
		struct wlr_xdg_toplevel *xdg;
		struct wlr_xwayland_surface *xwayland;
	};
	struct wlr_xdg_toplevel_decoration_v1 *decoration;
	/* Taskbars and window switchers see us through these */
	struct wlr_foreign_toplevel_handle_v1 *foreign;
	struct wlr_ext_foreign_toplevel_handle_v1 *ext_foreign;
	bool tearing; /* a rule asked for tearing when fullscreen */

	struct wlr_scene_tree *scene;   /* container: borders + surface */
	struct wlr_scene_tree *surface; /* client surface tree; NULL while an X11 window is unmapped */
	struct wlr_scene_rect *border[4];
	struct wlr_scene_rect *dim; /* over the window while it isn't focused */
	struct wlr_scene_blur *blur; /* behind the surface, seen through transparency */
	struct wlr_scene_shadow *shadow; /* under everything else */

	struct wlr_box geom; /* outer box including border, layout coords */
	/* Where it's drawn: geom, or on its way there while animating */
	struct wlr_box shown;
	struct {
		bool active;
		struct wlr_box from, to;
		float alpha_from, alpha_to;
		uint32_t start; /* ms, CLOCK_MONOTONIC */
		bool hide_when_done; /* slid off with its workspace */
	} anim;
	float alpha;
	float cfact; /* share of its tiling column's height, 1 by default */
	struct bsp_node *leaf; /* its place in a dwindle tree, if any */
	struct wlr_box float_geom;
	bool float_set;                    /* placed by you since it opened */
	int natural_width, natural_height; /* what it asked for, borders included */
	bool fullscreen_by_size; /* an X11 window sized like its monitor */
	uint32_t id; /* stable id for IPC */
	struct bliss_output *output;
	int workspace;
	bool mapped, floating, fullscreen;
	bool lone; /* the only tiled window on its workspace: no gaps, no border */
	char scratch[SCRATCH_NAME_MAX]; /* a drop-down's name, "" for other windows */
	/* For habits.c: where you were and what the app would do by itself */
	int habit_open_ws;
	bool habit_def_floating, habit_def_fullscreen, habit_skip;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener set_title;
	struct wl_listener set_app_id;
	struct wl_listener set_decoration_mode;
	struct wl_listener destroy_decoration;
	/* X11 only */
	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener request_configure;
	struct wl_listener request_activate;
	/* foreign-toplevel requests */
	struct wl_listener foreign_activate;
	struct wl_listener foreign_close;
	struct wl_listener foreign_fullscreen;
};

struct bliss_layer {
	enum node_kind kind;
	struct wl_list link; /* bliss_output.layers */
	struct wlr_layer_surface_v1 *surface;
	struct wlr_scene_layer_surface_v1 *scene;
	struct wlr_scene_tree *popups; /* in LAYER_POPUP, kept over the surface */
	struct wlr_scene_blur *blur;
	struct bliss_output *output;
	bool mapped;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener new_popup;
};

struct bliss_popup {
	struct wlr_xdg_popup *xdg;
	struct wl_listener commit;
	struct wl_listener destroy;
};

struct bliss_pointer {
	struct wl_list link;
	struct wlr_input_device *device;
	struct wl_listener destroy;
};

struct bliss_keyboard {
	struct wl_list link;
	struct wlr_keyboard *wlr_keyboard;
	bool grouped; /* in server.kb_group, which does its listening */
	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
};

struct bliss_server {
	struct wl_display *display;
	struct wl_event_loop *event_loop;
	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_scene_tree *layers[LAYER_COUNT];
	struct wlr_output_layout *output_layout;
	struct wl_list outputs;

	struct wlr_xdg_shell *xdg_shell;
	struct wlr_xwayland *xwayland;
	struct wl_list toplevels;
	struct wl_list focus_stack;

	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	char cursor_name[64]; /* the named cursor showing, "" while a client draws its own */
	bool xwayland_up; /* ready: it can take a cursor */
	enum cursor_mode cursor_mode;
	struct bliss_toplevel *grabbed;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t resize_edges;
	float grab_mfact;
	/* Tiled resize: the two windows either side of the dragged row edge */
	struct bliss_toplevel *grab_above, *grab_below;
	int grab_pair_height;  /* their combined height, fixed during the drag */
	int grab_above_height; /* the upper one's height at grab time */

	struct wlr_seat *seat;
	/* All keyboards as one: shared modifiers, one keymap */
	struct wlr_keyboard_group *kb_group;
	struct bliss_keyboard group_kb;
	bool locked; /* stays true if the lock client dies before unlocking */
	struct wlr_session_lock_v1 *lock;
	struct bliss_layer *exclusive_layer; /* holds the keyboard, e.g. a launcher */
	struct wl_list keyboards;
	struct wl_list pointers;
	uint32_t modkey; /* WLR_MODIFIER_LOGO, or ALT when nested */
	bool nested;

	struct wl_listener new_output;
	struct wl_listener new_input;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_listener new_decoration;
	struct wl_listener new_layer_surface;
	struct wl_listener xwayland_ready;
	struct wl_listener new_xwayland_surface;
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;
	struct wl_listener request_cursor;
	struct wl_listener request_cursor_shape;
	struct wl_listener pointer_focus_change;
	struct wl_listener request_set_selection;
	struct wl_listener request_set_primary_selection;
	struct wl_listener request_start_drag;
	struct wl_listener gpu_lost;
};

struct bliss_bind {
	uint32_t mods;
	bool mod; /* includes the Mod key (Super, or Alt when nested) */
	xkb_keysym_t sym; /* NoSymbol: a later line binds the same keys */
	int line;
	char *command;
	/* As written in the config, for the cheat sheet: on the first bind of a
	 * line only (a 1..9 range makes several), the rest NULL */
	char *keys, *line_command;
};

struct bliss_rule {
	char *app_id; /* fnmatch patterns, NULL matches anything */
	char *title;
	int floating;   /* -1 unset */
	int fullscreen; /* -1 unset */
	int workspace;  /* -1 unset, else 0-based */
	int tearing;    /* -1 unset */
};

/* Colour roles shared by blisswm and the suite */
struct bliss_theme {
	char name[64];
	float bg[4], surface[4], border[4], accent[4], text[4], muted[4], urgent[4];
};

enum layout_kind {
	LAYOUT_MASTER,  /* dwm: master column and a stack */
	LAYOUT_DWINDLE, /* Hyprland: every new window splits the focused one */
};

enum accel_profile {
	ACCEL_DEFAULT,
	ACCEL_FLAT,
	ACCEL_ADAPTIVE,
};

/* An `output NAME { }` block; NAME may be * for every output. Unset
 * fields leave the output as it comes up. */
struct bliss_output_rule {
	char *name;
	int width, height, refresh; /* mode; refresh in mHz, 0 for the highest */
	bool preferred;             /* the monitor's own preferred mode */
	bool has_position;
	int x, y;
	double scale;               /* 0: unset */
	int transform;              /* enum wl_output_transform, -1 unset */
	int adaptive_sync;          /* -1 unset */
};

struct bliss_config {
	int border;
	int gaps_inner;
	int gaps_outer;
	float mfact;
	int nmaster;
	bool focus_follows_mouse;
	enum layout_kind layout;
	bool allow_tearing;
	bool blur;
	int blur_radius, blur_passes;
	bool shadows;
	int shadow_blur;
	float shadow_color[4];
	bool animations;
	bool restore_session;
	bool learn_habits; /* habits.c: open apps where you keep them */
	bool gamemode; /* gamemode.c: GameMode for fullscreen games */
	bool theme_apps; /* run `blisstheme apply` when the theme changes */
	float dim_inactive; /* how much unfocused windows darken, 0 to 0.6 */
	float opacity, inactive_opacity; /* of focused and unfocused windows */
	int nightlight_temperature; /* kelvin */
	int animation_ms;

	char *theme_name;
	char *cursor_theme; /* `cursor NAME SIZE`; NULL: XCURSOR_THEME, or the default */
	int cursor_size;
	struct bliss_theme theme;
	/* Resolved from the theme, then the colors block */
	float background[4], border_active[4], border_inactive[4];

	struct {
		char *layout, *variant, *options, *model;
		int repeat_rate, repeat_delay;
	} keyboard;
	struct {
		enum accel_profile accel_profile;
		double speed;
		bool natural_scroll, tap;
	} pointer;

	struct bliss_bind *binds;
	size_t nbinds;
	struct bliss_rule *rules;
	size_t nrules;
	struct bliss_output_rule *output_rules;
	size_t noutput_rules;
	char **execs;
	size_t nexecs;
};

/* Growable string, used for IPC replies and JSON */
struct strbuf {
	char *data;
	size_t len, cap;
};

extern struct bliss_server server;
extern struct bliss_config config;

/* util.c */
void sb_append(struct strbuf *sb, const char *s, size_t n);
void sb_puts(struct strbuf *sb, const char *s);
void sb_printf(struct strbuf *sb, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
void sb_json_str(struct strbuf *sb, const char *s);
void sb_reset(struct strbuf *sb);
void sb_free(struct strbuf *sb);
char *xstrdup(const char *s);
char *read_file(const char *path, char **err);

/* config.c */
void config_init(const char *path);
void config_run_execs(void);
void config_finish(void);
bool config_reload(char **err);
bool config_set_theme(const char *name, char **err);
const char *config_path(void);
bool config_save_theme(const char *name, char **err);
bool config_save_cursor(const char *name, int size, char **err);
bool config_set(const char *block, const char *const *pairs, int npairs, char **err);
void config_json(struct strbuf *sb);
const char *config_theme_path(void);
void config_theme_apps_start(void);
void config_list_themes(struct strbuf *sb);
void json_theme_colors(struct strbuf *sb, const struct bliss_theme *th);

/* ipc.c */
void ipc_init(const char *wayland_socket);
void ipc_finish(void);
const char *ipc_socket_path(void);
void ipc_event_workspace(struct bliss_output *o);
void ipc_event_output_power(struct bliss_output *o);
void ipc_event_keyboard(void);
void ipc_event_nightlight(void);
void ipc_event_window(const char *event, struct bliss_toplevel *t);
void ipc_event_reload(bool ok, const char *error);

/* main.c */
pid_t spawn(const char *cmd);
/* spawn, but a missing terminal opens one that's installed, and any other
 * missing program says so in a notification: false when nothing ran */
bool spawn_command(const char *cmd);
/* Tell (a notification) and return true if cmd's program isn't installed */
bool command_missing(const char *cmd);
/* One welcome note on the first login, with the keys that matter */
void firstrun_welcome(void);

/* nightlight.c: a warmer screen at night */
bool nightlight_on(void);
void nightlight_set(bool enable);
void nightlight_refresh(void);
struct wlr_color_transform *nightlight_transform(size_t n);
void nightlight_finish(void);

/* gamemode.c: Feral GameMode while a game is fullscreen */
void gamemode_update(void);
void gamemode_finish(void);

/* habits.c: apps open where you keep them */
void habits_open(struct bliss_toplevel *t, struct bliss_output *o, bool def_floating,
	bool def_fullscreen, bool restored);
void habits_close(struct bliss_toplevel *t);
void habits_logout(void);
void habits_launched(void);
bool habits_recent_launch(void);
bool habits_forget(const char *app_id);
void habits_list(struct strbuf *sb);
bool rules_match(struct bliss_toplevel *t);

/* scratchpad.c: drop-down windows */
bool scratchpad_toggle(const char *name, const char *cmd);
bool scratchpad_claim(struct bliss_toplevel *t);
void scratchpad_show(struct bliss_toplevel *t);
pid_t toplevel_pid(struct bliss_toplevel *t);
void anim_drop(struct bliss_toplevel *t, bool in);

/* supervise.c: exec lines come back when they crash */
void supervise_init(void);
void supervise_spawn(const char *cmd);
void supervise_child_exited(pid_t pid, int status);
void supervise_stop(void);
void supervise_finish(void);
void quit(void);

/* output.c */
void output_new(struct wl_listener *listener, void *data);
void outputs_init(void);
void outputs_finish(void);
void outputs_apply_config(void);
struct bliss_output *output_focused(void);
struct bliss_output *output_at(double lx, double ly);

/* xdg.c */
void xdg_new_toplevel(struct wl_listener *listener, void *data);
void xdg_new_popup(struct wl_listener *listener, void *data);
void xdg_new_decoration(struct wl_listener *listener, void *data);
struct bliss_toplevel *toplevel_from_node(struct wlr_scene_node *node);
void *owner_from_node(struct wlr_scene_node *node, enum node_kind *kind);
void popup_create(struct wlr_xdg_popup *xdg_popup, struct wlr_scene_tree *parent);

/* client.c: the same operations for xdg and X11 windows */
struct wlr_surface *toplevel_surface(struct bliss_toplevel *t);
const char *toplevel_app_id(struct bliss_toplevel *t);
const char *toplevel_title(struct bliss_toplevel *t);
struct wlr_box toplevel_geometry(struct bliss_toplevel *t);
void toplevel_configure(struct bliss_toplevel *t, int x, int y, int width, int height);
void toplevel_set_activated(struct bliss_toplevel *t, bool activated);
void toplevel_send_fullscreen(struct bliss_toplevel *t, bool fullscreen);
void toplevel_close(struct bliss_toplevel *t);
bool toplevel_wants_floating(struct bliss_toplevel *t);
bool toplevel_is_transient(struct bliss_toplevel *t);
bool toplevel_wants_fullscreen(struct bliss_toplevel *t);
bool toplevel_covers_output(struct bliss_toplevel *t, int width, int height);

/* xwayland.c */
void xwayland_init(void);
void xwayland_update_cursor(void);
void xwayland_finish(void);

/* protocols.c: constraints, idle, activation, foreign-toplevel, lock, tearing */
void protocols_init(void);
void protocols_finish(void);
void pointer_motion(struct wlr_pointer *pointer, uint32_t time_msec,
	double dx, double dy, double unaccel_dx, double unaccel_dy);
void pointer_constraint_focus(struct wlr_surface *surface);
void idle_activity(void);
void idle_update_inhibit(void);
void foreign_toplevel_map(struct bliss_toplevel *t);
void foreign_toplevel_unmap(struct bliss_toplevel *t);
void foreign_toplevel_update(struct bliss_toplevel *t);
void foreign_toplevel_activated(struct bliss_toplevel *t, bool activated);
bool output_wants_tearing(struct bliss_output *o);
void lock_output_added(struct bliss_output *o);

/* layer.c */
void layer_new_surface(struct wl_listener *listener, void *data);
void arrange_layers(struct bliss_output *o);
void layer_focus(struct bliss_layer *l);
void layers_destroy_output(struct bliss_output *o);

/* input.c */
void input_new(struct wl_listener *listener, void *data);
void input_apply_config(void);
void input_finish(void);
int keyboard_layout_count(void);
int keyboard_layout_active(void);
const char *keyboard_layout_name(int i);
void keyboard_layout_set(int i);
void cursor_init(void);
void cursor_set_named(const char *name);
void cursor_theme_apply(void);
void seat_init(void);
struct bliss_toplevel *toplevel_at(double lx, double ly,
		struct wlr_surface **surface, double *sx, double *sy);
void pointer_refocus(void);
void begin_interactive(struct bliss_toplevel *t, enum cursor_mode mode, uint32_t edges);

/* layout.c */
bool toplevel_visible(struct bliss_toplevel *t);
void toplevel_resize(struct bliss_toplevel *t, struct wlr_box box);
void toplevel_update_surface(struct bliss_toplevel *t);
void toplevel_set_floating(struct bliss_toplevel *t, bool floating);
void toplevel_set_fullscreen(struct bliss_toplevel *t, bool fullscreen);
void focus(struct bliss_toplevel *t);
struct bliss_toplevel *focused_toplevel(void);
struct bliss_toplevel *focus_top(struct bliss_output *o);
void arrange(struct bliss_output *o);
void arrange_all(void);
void apply_colors(void);
int toplevel_border(struct bliss_toplevel *t);
int outer_gap(struct bliss_output *o);
void toplevel_update_dim(struct bliss_toplevel *t);
void dim_update_all(void);
float toplevel_opacity(struct bliss_toplevel *t);
void toplevel_update_opacity(struct bliss_toplevel *t);
bool toplevel_inhibits_idle(struct bliss_toplevel *t);
void apply_rules(struct bliss_toplevel *t);
void toplevel_mapped(struct bliss_toplevel *t);
void toplevel_unmapped(struct bliss_toplevel *t);

/* effects.c */
void effects_apply(void);
void effects_output_create(struct bliss_output *o);
void effects_output_update(struct bliss_output *o);
void effects_background_changed(struct bliss_output *o);
void effects_toplevel_create(struct bliss_toplevel *t);
void effects_toplevel_update(struct bliss_toplevel *t);
void effects_layer_create(struct bliss_layer *l);
void effects_layer_update(struct bliss_layer *l);

/* floatmem.c: where floating windows go, remembered per app */
void float_place(struct bliss_toplevel *t);

/* session.c */
void session_save(void);
void session_changed(void);
void session_finish(void);
void session_restore(void);
bool session_place(struct bliss_toplevel *t);
void float_place_new(struct bliss_toplevel *t);
void float_remember(struct bliss_toplevel *t);

/* output.c: monitor power */
void output_set_power(struct bliss_output *o, bool on);
void outputs_wake(void);

/* dwindle.c: the Hyprland-style layout */
struct bsp_node;
void dwindle_tile(struct bliss_output *o);
void dwindle_remove(struct bliss_toplevel *t);
void dwindle_swap(struct bliss_toplevel *a, struct bliss_toplevel *b);
struct bliss_toplevel *dwindle_first(struct bliss_toplevel *t);
void dwindle_toggle_split(struct bliss_toplevel *t);
void dwindle_resize(struct bliss_toplevel *t, int dx, int dy);
void dwindle_drag_begin(struct bliss_toplevel *t);
bool dwindle_drag(double dx, double dy);
void dwindle_output_destroy(struct bliss_output *o);

/* anim.c: windows ease to where layout puts them */
void toplevel_place(struct bliss_toplevel *t, struct wlr_box box);
void anim_move(struct bliss_toplevel *t, struct wlr_box to);
void anim_open(struct bliss_toplevel *t);
void anim_close(struct bliss_toplevel *t);
void anim_workspace(struct bliss_output *o, int from, int to);
void anim_tick(void);
bool anim_running(void);
void anim_finish(void);
void anim_snapshot(struct bliss_toplevel *t, float scale, struct wlr_scene_tree *into);
void anim_snapshot_node(struct wlr_scene_node *node, float scale, struct wlr_scene_tree *into);
void anim_fade_tree(struct wlr_scene_node *node, float alpha);

/* switcher.c: Alt+Tab through every window */
bool switcher_active(void);
void switcher_step(int dir);
void switcher_modifiers(uint32_t mods);
bool switcher_key(xkb_keysym_t sym);
void switcher_scroll(double delta);
void switcher_click(double x, double y);
void switcher_window_gone(struct bliss_toplevel *t);
void switcher_finish(void);

/* overview.c: every workspace at once */
bool overview_active(void);
void overview_toggle(void);
void overview_close(void);
bool overview_key(uint32_t mods, xkb_keysym_t sym);
void overview_motion(double x, double y);
void overview_button(uint32_t button, bool pressed);
void overview_tick(void);
void overview_window_gone(struct bliss_toplevel *t);
void overview_output_gone(struct bliss_output *o);

/* commands.c */
bool handle_keybinding(uint32_t mods, xkb_keysym_t sym);
bool command_run(const char *line, struct strbuf *reply);
bool command_exists(const char *name);
void list_swap(struct wl_list *a, struct wl_list *b);
void json_window(struct strbuf *sb, struct bliss_toplevel *t);
void json_workspace(struct strbuf *sb, struct bliss_output *o, int ws);
void json_keyboard(struct strbuf *sb);

#endif
