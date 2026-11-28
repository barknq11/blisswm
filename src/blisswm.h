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
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <xkbcommon/xkbcommon.h>

#define NUM_WORKSPACES 9
#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))

/* Scene layers, bottom to top */
enum layer {
	LAYER_BG,
	LAYER_TILE,
	LAYER_FLOAT,
	LAYER_FULLSCREEN,
	LAYER_COUNT,
};

enum cursor_mode {
	CURSOR_PASSTHROUGH,
	CURSOR_MOVE,
	CURSOR_RESIZE,
};

struct bliss_output {
	struct wl_list link;
	struct wlr_output *wlr_output;
	struct wlr_scene_output *scene_output;
	struct wlr_scene_rect *background;
	struct wlr_box box;   /* full output, layout coords */
	struct wlr_box usable; /* minus reserved space (bars, later) */
	int workspace;
	int nmaster;
	float mfact;

	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

struct bliss_toplevel {
	struct wl_list link;       /* server.toplevels, tiling order */
	struct wl_list focus_link; /* server.focus_stack, most recent first */
	struct wlr_xdg_toplevel *xdg;
	struct wlr_xdg_toplevel_decoration_v1 *decoration;

	struct wlr_scene_tree *scene;   /* container: borders + surface */
	struct wlr_scene_tree *surface; /* xdg surface tree */
	struct wlr_scene_rect *border[4];

	struct wlr_box geom; /* outer box including border, layout coords */
	struct wlr_box float_geom;
	struct bliss_output *output;
	int workspace;
	bool mapped, floating, fullscreen;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_move;
	struct wl_listener request_resize;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener set_decoration_mode;
	struct wl_listener destroy_decoration;
};

struct bliss_popup {
	struct wlr_xdg_popup *xdg;
	struct wl_listener commit;
	struct wl_listener destroy;
};

struct bliss_keyboard {
	struct wl_list link;
	struct wlr_keyboard *wlr_keyboard;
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
	struct wl_list toplevels;
	struct wl_list focus_stack;

	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	enum cursor_mode cursor_mode;
	struct bliss_toplevel *grabbed;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t resize_edges;

	struct wlr_seat *seat;
	struct wl_list keyboards;
	uint32_t modkey; /* WLR_MODIFIER_LOGO, or ALT when nested */
	bool nested;

	struct wl_listener new_output;
	struct wl_listener new_input;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_listener new_decoration;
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

/* Appearance; becomes config + theme file in phase 2 */
struct bliss_style {
	int border;
	int gaps_inner;
	int gaps_outer;
	float mfact;
	int nmaster;
	bool focus_follows_mouse;
	float bg[4];
	float border_active[4];
	float border_inactive[4];
};

extern struct bliss_server server;
extern const struct bliss_style style;

/* main.c */
void spawn(const char *cmd);
void quit(void);

/* output.c */
void output_new(struct wl_listener *listener, void *data);
struct bliss_output *output_focused(void);
struct bliss_output *output_at(double lx, double ly);

/* xdg.c */
void xdg_new_toplevel(struct wl_listener *listener, void *data);
void xdg_new_popup(struct wl_listener *listener, void *data);
void xdg_new_decoration(struct wl_listener *listener, void *data);
struct bliss_toplevel *toplevel_from_node(struct wlr_scene_node *node);

/* input.c */
void input_new(struct wl_listener *listener, void *data);
void cursor_init(void);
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

/* actions.c */
bool handle_keybinding(uint32_t mods, xkb_keysym_t sym);
void focus_stack(int dir);
void swap_stack(int dir);
void zoom(void);
void kill_focused(void);
void view_workspace(int ws);
void move_to_workspace(int ws);
void set_mfact(float delta);
void inc_nmaster(int delta);
void toggle_floating(void);
void toggle_fullscreen(void);

#endif
