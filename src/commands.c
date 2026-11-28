#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

#include "blisswm.h"

/* One command language for binds and IPC: `bind Mod+j focus next` runs the
 * same thing as `blissctl focus next`. */

#define MAX_ARGS 8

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

static void list_swap(struct wl_list *a, struct wl_list *b) {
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

static bool parse_dir(struct cmd_ctx *ctx, int *dir) {
	if (ctx->argc == 2 && !strcmp(ctx->argv[1], "next"))
		*dir = +1;
	else if (ctx->argc == 2 && !strcmp(ctx->argv[1], "prev"))
		*dir = -1;
	else
		return fail(ctx, "%s wants next or prev", ctx->argv[0]);
	return true;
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

/* 1..9 */
static bool parse_workspace(struct cmd_ctx *ctx, const char *s, int *ws) {
	char *end;
	long v = strtol(s, &end, 10);
	if (*end || v < 1 || v > NUM_WORKSPACES)
		return fail(ctx, "no workspace '%s' (1-9)", s);
	*ws = v - 1;
	return true;
}

static bool cmd_spawn(struct cmd_ctx *ctx) {
	if (!*ctx->rest)
		return fail(ctx, "spawn wants a command", NULL);
	spawn(ctx->rest);
	return true;
}

static bool cmd_close(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (t)
		toplevel_close(t);
	return true;
}

static bool cmd_focus(struct cmd_ctx *ctx) {
	int dir;
	if (!parse_dir(ctx, &dir))
		return false;
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->fullscreen)
		return true;
	struct bliss_toplevel *n = neighbour(t, dir, false);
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
	struct bliss_toplevel *n = neighbour(t, dir, true);
	if (!n)
		return true;
	list_swap(&t->link, &n->link);
	arrange(t->output);
	return true;
}

static bool cmd_zoom(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->floating || t->fullscreen)
		return true;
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
	if (on && wlr_box_empty(&t->float_geom))
		t->float_geom = t->geom;
	toplevel_set_floating(t, on);
	return true;
}

static bool cmd_fullscreen(struct cmd_ctx *ctx) {
	struct bliss_toplevel *t = focused_toplevel();
	bool on;
	if (!parse_switch(ctx, t && t->fullscreen, &on))
		return false;
	if (t && t->fullscreen != on)
		toplevel_set_fullscreen(t, on);
	return true;
}

static bool cmd_workspace(struct cmd_ctx *ctx) {
	struct bliss_output *o = output_focused();
	if (ctx->argc != 2)
		return fail(ctx, "workspace wants a number, next or prev", NULL);
	if (!o)
		return true;
	int ws;
	if (!strcmp(ctx->argv[1], "next"))
		ws = (o->workspace + 1) % NUM_WORKSPACES;
	else if (!strcmp(ctx->argv[1], "prev"))
		ws = (o->workspace + NUM_WORKSPACES - 1) % NUM_WORKSPACES;
	else if (!parse_workspace(ctx, ctx->argv[1], &ws))
		return false;
	if (o->workspace == ws)
		return true;
	o->workspace = ws;
	arrange(o);
	focus(focus_top(o));
	ipc_event_workspace(o);
	return true;
}

static bool cmd_move_to_workspace(struct cmd_ctx *ctx) {
	int ws;
	if (ctx->argc != 2)
		return fail(ctx, "move_to_workspace wants a number", NULL);
	if (!parse_workspace(ctx, ctx->argv[1], &ws))
		return false;
	struct bliss_toplevel *t = focused_toplevel();
	if (!t || t->workspace == ws)
		return true;
	t->workspace = ws;
	arrange(t->output);
	focus(focus_top(t->output));
	ipc_event_window("window_move", t);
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

static bool cmd_theme(struct cmd_ctx *ctx) {
	if (ctx->argc != 2)
		return fail(ctx, "theme wants a name, like gruvbox", NULL);
	char *err = NULL;
	if (!config_set_theme(ctx->argv[1], &err)) {
		sb_puts(ctx->error, err);
		free(err);
		return false;
	}
	return true;
}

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

void json_workspace(struct strbuf *sb, struct bliss_output *o, int ws) {
	int windows = 0;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->mapped && t->output == o && t->workspace == ws)
			windows++;
	bool active = o->workspace == ws;
	sb_printf(sb, "{\"id\":%d,\"output\":", ws + 1);
	sb_json_str(sb, o->wlr_output->name);
	sb_printf(sb, ",\"active\":%s,\"focused\":%s,\"windows\":%d}",
		active ? "true" : "false",
		active && output_focused() == o ? "true" : "false", windows);
}

static void json_color(struct strbuf *sb, const char *key, const float c[4]) {
	sb_printf(sb, "\"%s\":\"#%02x%02x%02x\"", key,
		(int)(c[0] * 255 + 0.5f), (int)(c[1] * 255 + 0.5f), (int)(c[2] * 255 + 0.5f));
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
				"\"master_ratio\":%.2f,\"master_count\":%d,\"focused\":%s}",
				o->box.x, o->box.y, o->box.width, o->box.height,
				o->wlr_output->refresh / 1000.0, o->wlr_output->scale,
				o->workspace + 1, o->mfact, o->nmaster,
				output_focused() == o ? "true" : "false");
			first = false;
		}
		sb_puts(sb, "]");
	} else if (!strcmp(what, "theme")) {
		/* What the suite tools read to match the compositor */
		struct bliss_theme *th = &config.theme;
		sb_puts(sb, "{\"name\":");
		sb_json_str(sb, th->name);
		sb_puts(sb, ",");
		json_color(sb, "bg", th->bg);
		sb_puts(sb, ",");
		json_color(sb, "surface", th->surface);
		sb_puts(sb, ",");
		json_color(sb, "border", th->border);
		sb_puts(sb, ",");
		json_color(sb, "accent", th->accent);
		sb_puts(sb, ",");
		json_color(sb, "text", th->text);
		sb_puts(sb, ",");
		json_color(sb, "muted", th->muted);
		sb_puts(sb, ",");
		json_color(sb, "urgent", th->urgent);
		sb_printf(sb, ",\"border_width\":%d,\"gaps_inner\":%d,\"gaps_outer\":%d}",
			config.border, config.gaps_inner, config.gaps_outer);
	} else if (!strcmp(what, "version")) {
		sb_puts(sb, "{\"version\":");
		sb_json_str(sb, BLISSWM_VERSION);
		sb_puts(sb, ",\"config\":");
		sb_json_str(sb, config_path());
		sb_puts(sb, "}");
	} else {
		return fail(ctx, "get wants windows, focused, workspaces, outputs, theme or version",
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
	{"close", cmd_close},
	{"focus", cmd_focus},
	{"swap", cmd_swap},
	{"zoom", cmd_zoom},
	{"master_ratio", cmd_master_ratio},
	{"master_count", cmd_master_count},
	{"float", cmd_float},
	{"fullscreen", cmd_fullscreen},
	{"workspace", cmd_workspace},
	{"move_to_workspace", cmd_move_to_workspace},
	{"reload", cmd_reload},
	{"theme", cmd_theme},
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
