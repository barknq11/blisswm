#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "blisswm.h"

/* One command language for binds and IPC: `bind Mod+j focus next` runs the
 * same thing as `blissctl focus next`. */

#define MAX_ARGS 64

struct cmd_ctx {
	int argc;
	char *argv[MAX_ARGS];
	const char *rest; /* raw text after the command name */
	struct strbuf *result; /* JSON value for "result", if any */
	struct strbuf *error;
};

static bool fail(struct cmd_ctx *ctx, const char *fmt, const char *arg) {
	sb_printf(ctx->error, fmt, arg ? arg : "");
	return false;
}

/* ---- window actions ---- */

static bool on_output(struct bliss_toplevel *t, struct bliss_output *o, bool tiled_only) {
	return toplevel_visible(t) && t->output == o &&
		(!tiled_only || (!t->floating && !t->fullscreen));
}

/* Next window after `from` in tiling order, wrapping around */
static struct bliss_toplevel *neighbour(struct bliss_toplevel *from, int dir, bool tiled_only) {
	struct wl_list *link = &from->link;
	for (;;) {
		link = dir > 0 ? link->next : link->prev;
		if (link == &server.toplevels)
			continue; /* skip the list head */
		struct bliss_toplevel *t = wl_container_of(link, t, link);
		if (t == from)
			return NULL;
		if (on_output(t, from->output, tiled_only))
			return t;
	}
}

void list_swap(struct wl_list *a, struct wl_list *b) {
	if (a->next == b) {
		wl_list_remove(a);
		wl_list_insert(b, a);
	} else if (b->next == a) {
		wl_list_remove(b);
		wl_list_insert(a, b);
	} else {
		struct wl_list *a_prev = a->prev, *b_prev = b->prev;
		wl_list_remove(a);
		wl_list_remove(b);
		wl_list_insert(b_prev, a);
		wl_list_insert(a_prev, b);
	}
}

/* Directions: next/prev walk the tiling order; left/right/up/down go by
 * where windows are on screen */
enum { DIR_PREV = -1, DIR_NEXT = 1, DIR_LEFT, DIR_RIGHT, DIR_UP, DIR_DOWN };

static bool parse_dir(struct cmd_ctx *ctx, int *dir) {
	static const struct { const char *name; int dir; } dirs[] = {
		{"next", DIR_NEXT}, {"prev", DIR_PREV}, {"left", DIR_LEFT},
		{"right", DIR_RIGHT}, {"up", DIR_UP}, {"down", DIR_DOWN},
	};
	for (size_t i = 0; ctx->argc == 2 && i < LENGTH(dirs); i++) {
		if (!strcmp(ctx->argv[1], dirs[i].name)) {
			*dir = dirs[i].dir;
			return true;
		}
	}
	return fail(ctx, "%s wants next, prev, left, right, up or down", ctx->argv[0]);
}

/* The nearest window whose centre lies that way from from's centre.
 * Being off to the side counts double, so a window straight across wins
 * over a closer one diagonally. */
static struct bliss_toplevel *neighbour_towards(struct bliss_toplevel *from, int dir,
		bool tiled_only) {
	double fx = from->geom.x + from->geom.width / 2.0;
	double fy = from->geom.y + from->geom.height / 2.0;
	struct bliss_toplevel *best = NULL, *t;
	double best_score = 0;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t == from || !on_output(t, from->output, tiled_only))
			continue;
		double dx = t->geom.x + t->geom.width / 2.0 - fx;
		double dy = t->geom.y + t->geom.height / 2.0 - fy;
		double along = dir == DIR_LEFT ? -dx : dir == DIR_RIGHT ? dx :
			dir == DIR_UP ? -dy : dy;
		double across = dir == DIR_LEFT || dir == DIR_RIGHT ? dy : dx;
		if (along <= 0)
			continue;
		double score = along + 2 * (across < 0 ? -across : across);
		if (!best || score < best_score) {
			best = t;
			best_score = score;
		}
	}
	return best;
}

static struct bliss_toplevel *neighbour_dir(struct bliss_toplevel *from, int dir,
		bool tiled_only) {
	return dir == DIR_NEXT || dir == DIR_PREV ? neighbour(from, dir, tiled_only) :
		neighbour_towards(from, dir, tiled_only);
}

/* on / off / toggle against the current value */
static bool parse_switch(struct cmd_ctx *ctx, bool current, bool *out) {
	const char *a = ctx->argc == 2 ? ctx->argv[1] : "";
	if (!strcmp(a, "toggle"))
		*out = !current;
	else if (!strcmp(a, "on"))
		*out = true;
	else if (!strcmp(a, "off"))
		*out = false;
	else
		return fail(ctx, "%s wants on, off or toggle", ctx->argv[0]);
	return true;
}

/* 1..NUM_WORKSPACES */
static bool parse_workspace(struct cmd_ctx *ctx, const char *s, int *ws) {
	char *end;
	long v = strtol(s, &end, 10);
	if (*end || v < 1 || v > NUM_WORKSPACES)
		return fail(ctx, "no workspace '%s' (1-10)", s);
	*ws = v - 1;
	return true;
}

static bool cmd_spawn(struct cmd_ctx *ctx) {
	if (!*ctx->rest)
		return fail(ctx, "spawn wants a command", NULL);
	if (!spawn_command(ctx->rest))
		return true; /* it said why in a notification */
	habits_launched(); /* its window is yours: follow it if a habit moves it */
	return true;
}

/* habits list | habits forget APP|all */
static bool cmd_habits(struct cmd_ctx *ctx) {
	const char *a = ctx->argc > 1 ? ctx->argv[1] : "list";
	if (!strcmp(a, "list") && ctx->argc <= 2) {
		habits_list(ctx->result);
		return true;
	}
	if (!strcmp(a, "forget") && ctx->argc == 3) {
		if (!habits_forget(ctx->argv[2]))
			return fail(ctx, "no habits for '%s'", ctx->argv[2]);
		return true;
	}
	return fail(ctx, "habits wants list, or forget and an app id (or all)", NULL);
}

/* switcher next|prev: Alt+Tab through every window */
static bool cmd_switcher(struct cmd_ctx *ctx) {
	const char *arg = ctx->argc > 1 ? ctx->argv[1] : "next";
	if (!strcmp(arg, "next"))
		switcher_step(1);
	else if (!strcmp(arg, "prev"))
		switcher_step(-1);
	else
		return fail(ctx, "switcher wants next or prev", NULL);
	return true;
}

/* nightlight [on|off|toggle]: warm the screen, or stop */
static bool cmd_nightlight(struct cmd_ctx *ctx) {
	const char *arg = ctx->argc > 1 ? ctx->argv[1] : "toggle";
	if (!strcmp(arg, "on"))
		nightlight_set(true);
	else if (!strcmp(arg, "off"))
		nightlight_set(false);
	else if (!strcmp(arg, "toggle"))
		nightlight_set(!nightlight_on());
	else
		return fail(ctx, "nightlight wants on, off or toggle", NULL);
	sb_printf(ctx->result, "{\"on\":%s}", nightlight_on() ? "true" : "false");
	return true;
}

/* scratchpad NAME COMMAND: show or hide the drop-down NAME, starting COMMAND
 * if it isn't open */
static bool cmd_scratchpad(struct cmd_ctx *ctx) {
	if (ctx->argc < 3)
		return fail(ctx, "scratchpad wants a name and a command", NULL);
	const char *name = ctx->argv[1];
	if (strlen(name) >= SCRATCH_NAME_MAX)
		return fail(ctx, "scratchpad name too long: %s", name);
	/* The raw command after the name, quoting intact */
	const char *cmd = ctx->rest + strlen(name);
	while (isspace((unsigned char)*cmd))
		cmd++;
	return scratchpad_toggle(name, cmd);
}

static bool cmd_close(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (t)
		toplevel_close(t);
	return true;
}

/* For windows that ignore close: end the process behind it */
static bool cmd_kill(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t)
		return true;
	pid_t pid = 0;
	if (t->x11)
		pid = t->xwayland->pid;
	else
		wl_client_get_credentials(wl_resource_get_client(t->xdg->base->resource),
			&pid, NULL, NULL);
	/* Never ourselves: Xwayland's own windows report our pid's children */
	if (pid > 0 && pid != getpid())
		kill(pid, SIGKILL);
	return true;
}

/* Put a floating window in the middle of its output */
static bool cmd_center(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || !t->floating || t->fullscreen || !t->output)
		return true;
	struct wlr_box *u = &t->output->usable;
	t->float_geom.x = u->x + (u->width - t->float_geom.width) / 2;
	t->float_geom.y = u->y + (u->height - t->float_geom.height) / 2;
	toplevel_resize(t, t->float_geom);
	float_remember(t);
	return true;
}

static bool cmd_focus(struct cmd_ctx *ctx) {
	int dir;
	if (!parse_dir(ctx, &dir))
		return false;
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->fullscreen)
		return true;
	struct bliss_toplevel *n = neighbour_dir(t, dir, false);
	if (n)
		focus(n);
	return true;
}

static bool cmd_swap(struct cmd_ctx *ctx) {
	int dir;
	if (!parse_dir(ctx, &dir))
		return false;
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->floating || t->fullscreen)
		return true;
	struct bliss_toplevel *n = neighbour_dir(t, dir, true);
	if (!n)
		return true;
	list_swap(&t->link, &n->link);
	dwindle_swap(t, n);
	arrange(t->output);
	return true;
}

static bool cmd_zoom(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->floating || t->fullscreen)
		return true;
	if (config.layout == LAYOUT_DWINDLE) {
		/* Trade places with the first (largest) window */
		struct bliss_toplevel *first = dwindle_first(t);
		if (first && first != t) {
			dwindle_swap(t, first);
			arrange(t->output);
		}
		return true;
	}
	struct bliss_toplevel *first = NULL, *it;
	wl_list_for_each(it, &server.toplevels, link) {
		if (on_output(it, t->output, true)) {
			first = it;
			break;
		}
	}
	/* Already master: promote the next one instead, like dwm */
	if (first == t) {
		t = neighbour(t, +1, true);
		if (!t)
			return true;
	}
	wl_list_remove(&t->link);
	wl_list_insert(&server.toplevels, &t->link);
	arrange(t->output);
	focus(t);
	return true;
}

/* Dwindle: flip the focused window's split between side by side and
 * top and bottom */
static bool cmd_togglesplit(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->floating || t->fullscreen || config.layout != LAYOUT_DWINDLE)
		return true;
	dwindle_toggle_split(t);
	arrange(t->output);
	return true;
}

/* Grow the focused window by X and Y pixels (negative shrinks) */
static bool cmd_resize(struct cmd_ctx *ctx) {
	char *end_x, *end_y;
	long dx = ctx->argc == 3 ? strtol(ctx->argv[1], &end_x, 10) : 0;
	long dy = ctx->argc == 3 ? strtol(ctx->argv[2], &end_y, 10) : 0;
	if (ctx->argc != 3 || *end_x || *end_y)
		return fail(ctx, "resize wants X and Y in pixels, like resize 40 0", NULL);
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->fullscreen || !t->output)
		return true;
	if (t->floating) {
		t->float_geom.width += dx;
		t->float_geom.height += dy;
		toplevel_resize(t, t->float_geom);
		float_remember(t);
		return true;
	}
	if (config.layout == LAYOUT_DWINDLE) {
		dwindle_resize(t, dx, dy);
	} else {
		/* Master: sideways moves the split, towards whichever side it's on */
		struct bliss_output *o = t->output;
		int area = o->usable.width - 2 * config.gaps_outer - config.gaps_inner;
		bool master = false;
		struct bliss_toplevel *it;
		int i = 0;
		wl_list_for_each(it, &server.toplevels, link) {
			if (!on_output(it, o, true))
				continue;
			if (it == t)
				master = i < o->nmaster;
			i++;
		}
		if (area > 0) {
			float f = o->mfact + (master ? dx : -dx) / (float)area;
			o->mfact = f < 0.1f ? 0.1f : f > 0.9f ? 0.9f : f;
		}
		/* Up and down: a bigger share of its column */
		if (dy && t->geom.height > 0) {
			float f = t->cfact * (t->geom.height + dy) / (float)t->geom.height;
			t->cfact = f < 0.1f ? 0.1f : f > 10 ? 10 : f;
		}
	}
	arrange(t->output);
	return true;
}

/* master, dwindle, or toggle between them */
static bool cmd_layout(struct cmd_ctx *ctx) {
	const char *a = ctx->argc == 2 ? ctx->argv[1] : "";
	if (!strcmp(a, "master"))
		config.layout = LAYOUT_MASTER;
	else if (!strcmp(a, "dwindle"))
		config.layout = LAYOUT_DWINDLE;
	else if (!strcmp(a, "toggle"))
		config.layout = config.layout == LAYOUT_DWINDLE ? LAYOUT_MASTER : LAYOUT_DWINDLE;
	else
		return fail(ctx, "layout wants master, dwindle or toggle", NULL);
	arrange_all();
	return true;
}

/* "+0.05" / "-1" adjust, "0.6" / "2" set */
static bool parse_adjust(struct cmd_ctx *ctx, double current, double *out) {
	if (ctx->argc != 2)
		return fail(ctx, "%s wants a value like +0.05 or 0.6", ctx->argv[0]);
	const char *a = ctx->argv[1];
	char *end;
	errno = 0;
	double v = strtod(a, &end);
	if (errno || *end || end == a)
		return fail(ctx, "'%s' isn't a number", a);
	*out = (a[0] == '+' || a[0] == '-') ? current + v : v;
	return true;
}

static bool cmd_master_ratio(struct cmd_ctx *ctx) {
	struct bliss_output *o = output_focused();
	double v;
	if (!o || !parse_adjust(ctx, o->mfact, &v))
		return o == NULL;
	/* Dwindle has no master: grow or shrink the focused window's split
	 * sideways instead, so the same keys still do something */
	if (config.layout == LAYOUT_DWINDLE) {
		struct bliss_toplevel *t = focused_toplevel();
		if (t && !t->floating && !t->fullscreen && t->output == o) {
			dwindle_resize(t, (int)((v - o->mfact) * o->usable.width), 0);
			arrange(o);
		}
		return true;
	}
	if (v < 0.1 || v > 0.9)
		return true; /* clamp silently at the edges, like holding the key */
	o->mfact = v;
	arrange(o);
	return true;
}

static bool cmd_master_count(struct cmd_ctx *ctx) {
	struct bliss_output *o = output_focused();
	double v;
	if (!o || !parse_adjust(ctx, o->nmaster, &v))
		return o == NULL;
	if (v < 0 || v > 16)
		return true;
	o->nmaster = (int)v;
	arrange(o);
	return true;
}

static bool cmd_float(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	bool on;
	if (!parse_switch(ctx, t && t->floating, &on))
		return false;
	if (!t || t->fullscreen || t->floating == on)
		return true;
	if (on)
		float_place(t);
	toplevel_set_floating(t, on);
	return true;
}

static bool cmd_fullscreen(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	bool on;
	if (!parse_switch(ctx, t && t->fullscreen, &on))
		return false;
	if (t && t->fullscreen != on) {
		t->fullscreen_by_size = false; /* yours now */
		toplevel_set_fullscreen(t, on);
	}
	return true;
}

static bool cmd_workspace(struct cmd_ctx *ctx) {
	struct bliss_output *o = output_focused();
	if (ctx->argc != 2)
		return fail(ctx, "workspace wants a number, next, prev or back", NULL);
	if (!o)
		return true;
	int ws;
	if (!strcmp(ctx->argv[1], "back"))
		ws = o->prev_workspace;
	else if (!strcmp(ctx->argv[1], "next"))
		ws = (o->workspace + 1) % NUM_WORKSPACES;
	else if (!strcmp(ctx->argv[1], "prev"))
		ws = (o->workspace + NUM_WORKSPACES - 1) % NUM_WORKSPACES;
	else if (!parse_workspace(ctx, ctx->argv[1], &ws))
		return false;
	if (o->workspace == ws)
		return true;
	int from = o->workspace;
	o->prev_workspace = o->workspace;
	o->workspace = ws;
	arrange(o);
	anim_workspace(o, from, ws);
	focus(focus_top(o));
	ipc_event_workspace(o);
	return true;
}

static bool cmd_move_to_workspace(struct cmd_ctx *ctx) {
	int ws;
	bool follow = ctx->argc == 3 && !strcmp(ctx->argv[2], "follow");
	if (ctx->argc != 2 && !follow)
		return fail(ctx, "move_to_workspace wants a number, and optionally follow", NULL);
	if (!parse_workspace(ctx, ctx->argv[1], &ws))
		return false;
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->workspace == ws)
		return true;
	t->workspace = ws;
	ipc_event_window("window_move", t);
	struct bliss_output *o = t->output;
	if (follow && o) {
		/* Go along with it, and keep it focused there */
		int from = o->workspace;
		o->prev_workspace = o->workspace;
		o->workspace = ws;
		arrange(o);
		anim_workspace(o, from, ws);
		focus(t);
		ipc_event_workspace(o);
		return true;
	}
	arrange(o);
	focus(focus_top(o));
	return true;
}

static bool cmd_reload(struct cmd_ctx *ctx) {
	char *err = NULL;
	if (!config_reload(&err)) {
		sb_puts(ctx->error, err);
		free(err);
		return false;
	}
	return true;
}

/* theme NAME: until the config changes; theme save NAME: into the config */
static bool cmd_theme(struct cmd_ctx *ctx) {
	bool save = ctx->argc == 3 && !strcmp(ctx->argv[1], "save");
	if (ctx->argc != 2 && !save)
		return fail(ctx, "theme wants a name, like gruvbox, or save and a name", NULL);
	char *err = NULL;
	if (!(save ? config_save_theme(ctx->argv[2], &err) : config_set_theme(ctx->argv[1], &err))) {
		sb_puts(ctx->error, err);
		free(err);
		return false;
	}
	return true;
}

/* cursor [save] NAME [SIZE]: the pointer's theme; save writes it into the
 * config so it stays (and the config's `cursor` line then applies it) */
static bool cmd_cursor(struct cmd_ctx *ctx) {
	bool save = ctx->argc >= 2 && !strcmp(ctx->argv[1], "save");
	int first = save ? 2 : 1;
	if (ctx->argc < first + 1 || ctx->argc > first + 2)
		return fail(ctx, "cursor wants a theme name and optionally a size, after save to keep it", NULL);
	const char *name = ctx->argv[first];
	int size = ctx->argc == first + 2 ? atoi(ctx->argv[first + 1]) : 0;
	if (ctx->argc == first + 2 && (size < 8 || size > 256))
		return fail(ctx, "cursor size wants 8 to 256", NULL);
	if (save) {
		char *err = NULL;
		if (!config_save_cursor(name, size, &err)) {
			sb_puts(ctx->error, err);
			free(err);
			return false;
		}
		return true;
	}
	/* Just for now: until the config is reloaded */
	free(config.cursor_theme);
	config.cursor_theme = xstrdup(name);
	if (size)
		config.cursor_size = size;
	cursor_theme_apply();
	return true;
}

/* config set BLOCK KEY VALUE [-- KEY VALUE]...: settings written into the
 * config in place, then reloaded. BLOCK is general, input/keyboard,
 * output:DP-1, or . for the top level; a value of - removes the line.
 * config unset BLOCK KEY is the same as a value of -. */
static bool cmd_config(struct cmd_ctx *ctx) {
	bool unset = ctx->argc >= 4 && !strcmp(ctx->argv[1], "unset");
	if (ctx->argc < 4 || (strcmp(ctx->argv[1], "set") && !unset))
		return fail(ctx, "config wants set BLOCK KEY VALUE [-- KEY VALUE...] or unset BLOCK KEY",
			NULL);
	const char *pairs[64];
	char *values[32];
	int npairs = 0;
	for (int i = 3; i < ctx->argc && npairs < 32;) {
		int j = i + 1;
		while (j < ctx->argc && strcmp(ctx->argv[j], "--"))
			j++;
		struct strbuf v = {0};
		for (int k = i + 1; k < j; k++)
			sb_printf(&v, "%s%s", k > i + 1 ? " " : "", ctx->argv[k]);
		values[npairs] = v.data;
		pairs[2 * npairs] = ctx->argv[i];
		pairs[2 * npairs + 1] = unset || !v.data || !strcmp(v.data, "-") ? NULL : v.data;
		npairs++;
		i = j + 1;
	}
	/* "bind Mod+Return": a key can be two words, joined by = on the wire */
	char *keys[32];
	for (int i = 0; i < npairs; i++) {
		keys[i] = xstrdup(pairs[2 * i]);
		for (char *c = keys[i]; *c; c++)
			if (*c == '=')
				*c = ' ';
		pairs[2 * i] = keys[i];
	}
	char *err = NULL;
	bool ok = config_set(ctx->argv[2], pairs, npairs, &err);
	for (int i = 0; i < npairs; i++) {
		free(values[i]);
		free(keys[i]);
	}
	if (!ok) {
		sb_puts(ctx->error, err ? err : "couldn't save");
		free(err);
	}
	return ok;
}

/* Monitors off or on, for idle daemons and keybinds */
static bool cmd_dpms(struct cmd_ctx *ctx) {
	const char *a = ctx->argc == 2 ? ctx->argv[1] : "";
	if (strcmp(a, "on") && strcmp(a, "off") && strcmp(a, "toggle"))
		return fail(ctx, "dpms wants on, off or toggle", NULL);
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		output_set_power(o, !strcmp(a, "toggle") ? !o->powered : !strcmp(a, "on"));
	return true;
}

/* session save: write down what's open now, as a logout would */
static bool cmd_session(struct cmd_ctx *ctx) {
	const char *a = ctx->argc == 2 ? ctx->argv[1] : "";
	if (strcmp(a, "save"))
		return fail(ctx, "session wants save", NULL);
	if (!config.restore_session)
		return fail(ctx, "restore_session is off", NULL);
	session_save();
	return true;
}

/* keyboard_layout next | prev | N (from 0, in the config's order) */
static bool cmd_keyboard_layout(struct cmd_ctx *ctx) {
	const char *a = ctx->argc == 2 ? ctx->argv[1] : "";
	int cur = keyboard_layout_active();
	char *end;
	long n = strtol(a, &end, 10);
	if (!strcmp(a, "next"))
		keyboard_layout_set(cur + 1);
	else if (!strcmp(a, "prev"))
		keyboard_layout_set(cur - 1);
	else if (*a && !*end && n >= 0 && n < keyboard_layout_count())
		keyboard_layout_set(n);
	else
		return fail(ctx, "keyboard_layout wants next, prev or a number", NULL);
	return true;
}

static bool cmd_overview(struct cmd_ctx *ctx) {
	overview_toggle();
	return true;
}

#ifdef BLISSWM_TEST
/* Test builds only: test_pointer X Y [press|release BUTTON], test_key NAME */
void input_test_pointer(double x, double y, int button, bool pressed);
static bool cmd_test_pointer(struct cmd_ctx *ctx) {
	if (ctx->argc < 3)
		return fail(ctx, "test_pointer X Y [press|release BUTTON]", NULL);
	int button = ctx->argc == 5 ? atoi(ctx->argv[4]) : 0;
	input_test_pointer(atof(ctx->argv[1]), atof(ctx->argv[2]), button,
		ctx->argc == 5 && !strcmp(ctx->argv[3], "press"));
	return true;
}

/* test_keycode CODE press|release|tap: an evdev keycode on the keyboard */
void input_test_keycode(uint32_t keycode, bool pressed);
static bool cmd_test_keycode(struct cmd_ctx *ctx) {
	if (ctx->argc != 3)
		return fail(ctx, "test_keycode CODE press|release|tap", NULL);
	uint32_t code = atoi(ctx->argv[1]);
	const char *a = ctx->argv[2];
	if (strcmp(a, "release"))
		input_test_keycode(code, true);
	if (strcmp(a, "press"))
		input_test_keycode(code, false);
	return true;
}

static bool cmd_test_key(struct cmd_ctx *ctx) {
	if (ctx->argc != 2)
		return fail(ctx, "test_key KEYSYM", NULL);
	xkb_keysym_t sym = xkb_keysym_from_name(ctx->argv[1], XKB_KEYSYM_CASE_INSENSITIVE);
	if (!(overview_active() && overview_key(0, sym)))
		handle_keybinding(0, sym);
	return true;
}
#endif

static bool cmd_quit(struct cmd_ctx *ctx) {
	quit();
	return true;
}

/* ---- queries ---- */

void json_window(struct strbuf *sb, struct bliss_toplevel *t) {
	sb_printf(sb, "{\"id\":%u,\"app_id\":", t->id);
	sb_json_str(sb, toplevel_app_id(t));
	sb_puts(sb, ",\"title\":");
	sb_json_str(sb, toplevel_title(t));
	sb_printf(sb, ",\"workspace\":%d,\"output\":", t->workspace + 1);
	sb_json_str(sb, t->output ? t->output->wlr_output->name : NULL);
	sb_printf(sb, ",\"xwayland\":%s,\"floating\":%s,\"fullscreen\":%s,\"focused\":%s,"
		"\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
		t->x11 ? "true" : "false",
		t->floating ? "true" : "false", t->fullscreen ? "true" : "false",
		focused_toplevel() == t ? "true" : "false",
		t->geom.x, t->geom.y, t->geom.width, t->geom.height);
}

/* {"active":0,"layouts":[{"code":"us","name":"English (US)"},...]}; the
 * codes come from the config's layout line, in order */
void json_keyboard(struct strbuf *sb) {
	sb_printf(sb, "{\"active\":%d,\"layouts\":[", keyboard_layout_active());
	char *codes = xstrdup(config.keyboard.layout ? config.keyboard.layout : "us");
	char *save = NULL, *code = strtok_r(codes, ",", &save);
	for (int i = 0; i < keyboard_layout_count(); i++) {
		if (i)
			sb_puts(sb, ",");
		sb_puts(sb, "{\"code\":");
		sb_json_str(sb, code ? code : "");
		sb_puts(sb, ",\"name\":");
		sb_json_str(sb, keyboard_layout_name(i));
		sb_puts(sb, "}");
		code = code ? strtok_r(NULL, ",", &save) : NULL;
	}
	free(codes);
	sb_puts(sb, "]}");
}

void json_workspace(struct strbuf *sb, struct bliss_output *o, int ws) {
	int windows = 0;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->mapped && t->output == o && t->workspace == ws)
			windows++;
	bool active = o->workspace == ws;
	sb_printf(sb, "{\"id\":%d,\"output\":", ws + 1);
	sb_json_str(sb, o->wlr_output->name);
	sb_printf(sb, ",\"active\":%s,\"focused\":%s,\"windows\":%d,\"urgent\":%s}",
		active ? "true" : "false",
		active && output_focused() == o ? "true" : "false", windows,
		o->urgent & (1u << ws) ? "true" : "false");
}

static void json_color(struct strbuf *sb, const char *key, const float c[4]) {
	sb_printf(sb, ",\"%s\":\"#%02x%02x%02x\"", key,
		(int)(c[0] * 255 + 0.5f), (int)(c[1] * 255 + 0.5f), (int)(c[2] * 255 + 0.5f));
}

/* The seven roles, each as ,"role":"#rrggbb" */
void json_theme_colors(struct strbuf *sb, const struct bliss_theme *th) {
	json_color(sb, "bg", th->bg);
	json_color(sb, "surface", th->surface);
	json_color(sb, "border", th->border);
	json_color(sb, "accent", th->accent);
	json_color(sb, "text", th->text);
	json_color(sb, "muted", th->muted);
	json_color(sb, "urgent", th->urgent);
}

static bool cmd_get(struct cmd_ctx *ctx) {
	struct strbuf *sb = ctx->result;
	const char *what = ctx->argc == 2 ? ctx->argv[1] : "";
	struct bliss_toplevel *t;
	struct bliss_output *o;
	bool first = true;

	if (!strcmp(what, "windows")) {
		sb_puts(sb, "[");
		wl_list_for_each(t, &server.toplevels, link) {
			if (!t->mapped)
				continue;
			if (!first)
				sb_puts(sb, ",");
			json_window(sb, t);
			first = false;
		}
		sb_puts(sb, "]");
	} else if (!strcmp(what, "focused")) {
		t = focused_toplevel();
		if (t)
			json_window(sb, t);
		else
			sb_puts(sb, "null");
	} else if (!strcmp(what, "workspaces")) {
		sb_puts(sb, "[");
		wl_list_for_each(o, &server.outputs, link) {
			for (int ws = 0; ws < NUM_WORKSPACES; ws++) {
				if (!first)
					sb_puts(sb, ",");
				json_workspace(sb, o, ws);
				first = false;
			}
		}
		sb_puts(sb, "]");
	} else if (!strcmp(what, "outputs")) {
		sb_puts(sb, "[");
		wl_list_for_each(o, &server.outputs, link) {
			if (!first)
				sb_puts(sb, ",");
			sb_puts(sb, "{\"name\":");
			sb_json_str(sb, o->wlr_output->name);
			sb_printf(sb, ",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,"
				"\"refresh\":%.3f,\"scale\":%.2f,\"workspace\":%d,"
				"\"master_ratio\":%.2f,\"master_count\":%d,\"focused\":%s,"
				"\"power\":%s}",
				o->box.x, o->box.y, o->box.width, o->box.height,
				o->wlr_output->refresh / 1000.0, o->wlr_output->scale,
				o->workspace + 1, o->mfact, o->nmaster,
				output_focused() == o ? "true" : "false", o->powered ? "true" : "false");
			/* What `output` blocks can ask for */
			struct wlr_output *w = o->wlr_output;
			sb->len--; /* reopen the object */
			sb_puts(sb, ",\"description\":");
			sb_json_str(sb, w->description ? w->description : "");
			sb_printf(sb, ",\"mode\":\"%dx%d@%.2f\",\"transform\":%d,\"adaptive_sync\":%s,"
				"\"modes\":[", w->width, w->height, w->refresh / 1000.0, (int)w->transform,
				w->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED ? "true" : "false");
			struct wlr_output_mode *m;
			bool first_mode = true;
			wl_list_for_each(m, &w->modes, link) {
				sb_printf(sb, "%s\"%dx%d@%.2f\"", first_mode ? "" : ",",
					m->width, m->height, m->refresh / 1000.0);
				first_mode = false;
			}
			sb_puts(sb, "]}");
			first = false;
		}
		sb_puts(sb, "]");
	} else if (!strcmp(what, "binds")) {
		/* Every bind line, as written: keys, command, and whether it can be
		 * run as it stands (a 1..9 range can't) */
		sb_puts(sb, "[");
		bool first = true;
		for (size_t i = 0; i < config.nbinds; i++) {
			struct bliss_bind *b = &config.binds[i];
			/* A single key a later line took over isn't bound any more */
			if (!b->keys || (!b->line_command && b->sym == XKB_KEY_NoSymbol))
				continue;
			sb_printf(sb, "%s{\"keys\":", first ? "" : ",");
			sb_json_str(sb, b->keys);
			sb_puts(sb, ",\"command\":");
			sb_json_str(sb, b->line_command ? b->line_command : b->command);
			sb_printf(sb, ",\"runnable\":%s}", b->line_command ? "false" : "true");
			first = false;
		}
		sb_puts(sb, "]");
	} else if (!strcmp(what, "cursor")) {
		sb_puts(sb, "{\"theme\":");
		sb_json_str(sb, server.cursor_mgr ? server.cursor_mgr->name : NULL);
		sb_printf(sb, ",\"size\":%u}", server.cursor_mgr ? server.cursor_mgr->size : 24);
	} else if (!strcmp(what, "theme")) {
		/* What the suite tools read to match the compositor */
		struct bliss_theme *th = &config.theme;
		sb_puts(sb, "{\"name\":");
		sb_json_str(sb, th->name);
		sb_puts(sb, ",\"path\":");
		sb_json_str(sb, config_theme_path() ? config_theme_path() : "");
		json_theme_colors(sb, th);
		sb_printf(sb, ",\"border_width\":%d,\"gaps_inner\":%d,\"gaps_outer\":%d}",
			config.border, config.gaps_inner, config.gaps_outer);
	} else if (!strcmp(what, "themes")) {
		config_list_themes(sb);
	} else if (!strcmp(what, "config")) {
		config_json(sb);
	} else if (!strcmp(what, "keyboard")) {
		json_keyboard(sb);
	} else if (!strcmp(what, "version")) {
		sb_puts(sb, "{\"version\":");
		sb_json_str(sb, BLISSWM_VERSION);
		sb_puts(sb, ",\"config\":");
		sb_json_str(sb, config_path());
		sb_puts(sb, "}");
	} else {
		return fail(ctx, "get wants windows, focused, workspaces, outputs, keyboard, theme, themes, cursor, binds, config or version",
			NULL);
	}
	return true;
}

/* ---- dispatch ---- */

static const struct {
	const char *name;
	bool (*fn)(struct cmd_ctx *ctx);
} commands[] = {
	{"spawn", cmd_spawn},
	{"scratchpad", cmd_scratchpad},
	{"nightlight", cmd_nightlight},
	{"switcher", cmd_switcher},
	{"habits", cmd_habits},
	{"close", cmd_close},
	{"focus", cmd_focus},
	{"swap", cmd_swap},
	{"kill", cmd_kill},
	{"togglesplit", cmd_togglesplit},
	{"resize", cmd_resize},
	{"layout", cmd_layout},
	{"overview", cmd_overview},
	{"keyboard_layout", cmd_keyboard_layout},
	{"dpms", cmd_dpms},
	{"session", cmd_session},
#ifdef BLISSWM_TEST
	{"test_pointer", cmd_test_pointer},
	{"test_key", cmd_test_key},
	{"test_keycode", cmd_test_keycode},
#endif
	{"center", cmd_center},
	{"zoom", cmd_zoom},
	{"master_ratio", cmd_master_ratio},
	{"master_count", cmd_master_count},
	{"float", cmd_float},
	{"fullscreen", cmd_fullscreen},
	{"workspace", cmd_workspace},
	{"move_to_workspace", cmd_move_to_workspace},
	{"reload", cmd_reload},
	{"config", cmd_config},
	{"theme", cmd_theme},
	{"cursor", cmd_cursor},
	{"quit", cmd_quit},
	{"get", cmd_get},
};

bool command_exists(const char *name) {
	for (size_t i = 0; i < LENGTH(commands); i++)
		if (!strcmp(commands[i].name, name))
			return true;
	return false;
}

/* Runs one command line. The JSON reply ({"ok":...}) goes into reply. */
bool command_run(const char *line, struct strbuf *reply) {
	char *copy = xstrdup(line);
	struct cmd_ctx ctx = {0};
	struct strbuf result = {0}, error = {0};
	ctx.result = &result;
	ctx.error = &error;

	/* Split on whitespace, but keep the raw remainder for spawn */
	char *p = copy;
	while (isspace((unsigned char)*p))
		p++;
	char *name_end = p + strcspn(p, " \t\r\n");
	ctx.rest = name_end;
	while (isspace((unsigned char)*ctx.rest))
		ctx.rest++;
	size_t rest_off = ctx.rest - copy;
	char *rest_copy = xstrdup(line + rest_off);
	/* Trim trailing whitespace off the raw remainder */
	for (size_t n = strlen(rest_copy); n && isspace((unsigned char)rest_copy[n - 1]); n--)
		rest_copy[n - 1] = '\0';
	ctx.rest = rest_copy;

	for (char *tok = strtok(p, " \t\r\n"); tok && ctx.argc < MAX_ARGS;
			tok = strtok(NULL, " \t\r\n"))
		ctx.argv[ctx.argc++] = tok;

	bool ok = false;
	if (ctx.argc == 0) {
		sb_puts(&error, "empty command");
	} else {
		size_t i;
		for (i = 0; i < LENGTH(commands); i++) {
			if (!strcmp(commands[i].name, ctx.argv[0])) {
				ok = commands[i].fn(&ctx);
				break;
			}
		}
		if (i == LENGTH(commands))
			sb_printf(&error, "unknown command '%s'", ctx.argv[0]);
	}

	if (reply) {
		sb_printf(reply, "{\"ok\":%s", ok ? "true" : "false");
		if (!ok) {
			sb_puts(reply, ",\"error\":");
			sb_json_str(reply, error.data ? error.data : "failed");
		} else if (result.data) {
			sb_puts(reply, ",\"result\":");
			sb_puts(reply, result.data);
		}
		sb_puts(reply, "}");
	} else if (!ok) {
		wlr_log(WLR_ERROR, "command '%s': %s", line, error.data ? error.data : "failed");
	}

	sb_free(&result);
	sb_free(&error);
	free(rest_copy);
	free(copy);
	return ok;
}

bool handle_keybinding(uint32_t mods, xkb_keysym_t sym) {
	/* Caps Lock and Num Lock never change what a bind means */
	mods &= ~(WLR_MODIFIER_CAPS | WLR_MODIFIER_MOD2);
	sym = xkb_keysym_to_lower(sym);
	for (size_t i = 0; i < config.nbinds; i++) {
		struct bliss_bind *b = &config.binds[i];
		uint32_t want = b->mods | (b->mod ? server.modkey : 0);
		if (b->sym == sym && want == mods) {
			/* Copy: the command may reload the config and free the bind */
			char *cmd = xstrdup(b->command);
			command_run(cmd, NULL);
			free(cmd);
			return true;
		}
	}
	return false;
}
