#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "blisswm.h"
#include "default_config.h"

struct bliss_config config;

static char *conf_path;
static char *theme_path; /* file the active theme came from, NULL if built in */
static int inotify_fd = -1;
static int wd_conf = -1, wd_theme = -1;
static struct wl_event_source *inotify_source, *reload_timer;
/* `blissctl theme X` wins until the config's own theme line changes */
static char *theme_override, *theme_override_base;

/* ---- tokenizer ---- */

enum tok_type {
	TOK_WORD,
	TOK_LBRACE,
	TOK_RBRACE,
	TOK_END, /* newline or ';' */
	TOK_EOF,
};

struct token {
	enum tok_type type;
	char *text;       /* TOK_WORD, unquoted */
	size_t start, end; /* raw span in the source */
	int line;
};

struct lexer {
	const char *src;
	size_t pos;
	int line;
};

static bool is_hex_color(const char *p) {
	size_t n = 0;
	while (isxdigit((unsigned char)p[1 + n]))
		n++;
	char after = p[1 + n];
	return (n == 6 || n == 8) &&
		(after == '\0' || isspace((unsigned char)after) || after == ';' || after == '}');
}

static bool lex_next(struct lexer *lx, struct token *tok, char **err) {
	const char *s = lx->src;
	for (;;) {
		while (s[lx->pos] == ' ' || s[lx->pos] == '\t' || s[lx->pos] == '\r')
			lx->pos++;
		/* '#' starts a comment, unless it's a colour like #d79921 */
		if (s[lx->pos] == '#' && !is_hex_color(s + lx->pos)) {
			while (s[lx->pos] && s[lx->pos] != '\n')
				lx->pos++;
			continue;
		}
		/* Backslash-newline continues a statement */
		if (s[lx->pos] == '\\' && s[lx->pos + 1] == '\n') {
			lx->pos += 2;
			lx->line++;
			continue;
		}
		break;
	}

	*tok = (struct token){.start = lx->pos, .line = lx->line};
	char c = s[lx->pos];
	if (c == '\0') {
		tok->type = TOK_EOF;
		return true;
	}
	if (c == '\n' || c == ';') {
		tok->type = TOK_END;
		if (c == '\n')
			lx->line++;
		lx->pos++;
		tok->end = lx->pos;
		return true;
	}
	if (c == '{' || c == '}') {
		tok->type = c == '{' ? TOK_LBRACE : TOK_RBRACE;
		lx->pos++;
		tok->end = lx->pos;
		return true;
	}

	struct strbuf word = {0};
	if (c == '"') {
		lx->pos++;
		while (s[lx->pos] != '"') {
			if (s[lx->pos] == '\0' || s[lx->pos] == '\n') {
				sb_free(&word);
				struct strbuf e = {0};
				sb_printf(&e, "line %d: unterminated string", tok->line);
				*err = e.data;
				return false;
			}
			if (s[lx->pos] == '\\' && (s[lx->pos + 1] == '"' || s[lx->pos + 1] == '\\'))
				lx->pos++;
			sb_append(&word, s + lx->pos, 1);
			lx->pos++;
		}
		lx->pos++;
	} else {
		while (s[lx->pos] && !isspace((unsigned char)s[lx->pos]) &&
				s[lx->pos] != ';' && s[lx->pos] != '{' && s[lx->pos] != '}') {
			sb_append(&word, s + lx->pos, 1);
			lx->pos++;
		}
	}
	if (!word.data)
		sb_puts(&word, "");
	tok->type = TOK_WORD;
	tok->text = word.data;
	tok->end = lx->pos;
	return true;
}

/* ---- syntax tree ---- */

struct node {
	char **args; /* args[0] is the statement name */
	size_t *arg_start;
	size_t nargs;
	size_t end; /* end of the last arg, for raw spans */
	struct node *children;
	size_t nchildren;
	bool block;
	int line;
};

static void node_free(struct node *n) {
	for (size_t i = 0; i < n->nargs; i++)
		free(n->args[i]);
	free(n->args);
	free(n->arg_start);
	for (size_t i = 0; i < n->nchildren; i++)
		node_free(&n->children[i]);
	free(n->children);
}

static void node_push_arg(struct node *n, struct token *tok) {
	n->args = realloc(n->args, (n->nargs + 1) * sizeof(*n->args));
	n->arg_start = realloc(n->arg_start, (n->nargs + 1) * sizeof(*n->arg_start));
	if (!n->args || !n->arg_start)
		abort();
	n->args[n->nargs] = tok->text;
	n->arg_start[n->nargs] = tok->start;
	n->nargs++;
	n->end = tok->end;
	tok->text = NULL;
}

static struct node *node_push_child(struct node *parent) {
	parent->children = realloc(parent->children,
		(parent->nchildren + 1) * sizeof(*parent->children));
	if (!parent->children)
		abort();
	struct node *n = &parent->children[parent->nchildren++];
	*n = (struct node){0};
	return n;
}

static bool parse_error(char **err, int line, const char *fmt, ...) {
	struct strbuf sb = {0};
	sb_printf(&sb, "line %d: ", line);
	va_list ap;
	va_start(ap, fmt);
	char msg[512];
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	sb_puts(&sb, msg);
	free(*err);
	*err = sb.data;
	return false;
}

/* Parse statements into parent until '}' (nested) or EOF (top level) */
static bool parse_block(struct lexer *lx, struct node *parent, bool nested, char **err) {
	struct token tok;
	struct node *cur = NULL;
	for (;;) {
		if (!lex_next(lx, &tok, err))
			return false;
		switch (tok.type) {
		case TOK_WORD:
			if (!cur) {
				cur = node_push_child(parent);
				cur->line = tok.line;
			}
			node_push_arg(cur, &tok);
			break;
		case TOK_END:
			cur = NULL;
			break;
		case TOK_LBRACE:
			if (!cur)
				return parse_error(err, tok.line, "'{' without a statement name");
			cur->block = true;
			if (!parse_block(lx, cur, true, err))
				return false;
			cur = NULL;
			break;
		case TOK_RBRACE:
			if (!nested)
				return parse_error(err, tok.line, "unexpected '}'");
			return true;
		case TOK_EOF:
			if (nested)
				return parse_error(err, tok.line, "missing '}'");
			return true;
		}
	}
}

static bool parse_source(const char *src, struct node *root, char **err) {
	struct lexer lx = {.src = src, .line = 1};
	*root = (struct node){0};
	return parse_block(&lx, root, false, err);
}

/* Raw source text of args[from..], so quoting survives for spawn/exec */
static char *raw_args(const char *src, struct node *n, size_t from) {
	size_t start = n->arg_start[from];
	struct strbuf sb = {0};
	sb_append(&sb, src + start, n->end - start);
	return sb.data;
}

/* ---- value parsing ---- */

static bool want_args(struct node *n, size_t count, char **err) {
	if (n->nargs - 1 != count)
		return parse_error(err, n->line, "'%s' takes %zu value%s", n->args[0],
			count, count == 1 ? "" : "s");
	return true;
}

static bool parse_int(struct node *n, int min, int max, int *out, char **err) {
	if (!want_args(n, 1, err))
		return false;
	char *end;
	errno = 0;
	long v = strtol(n->args[1], &end, 10);
	if (errno || *end || v < min || v > max)
		return parse_error(err, n->line, "'%s' wants a whole number from %d to %d",
			n->args[0], min, max);
	*out = v;
	return true;
}

static bool parse_float(struct node *n, double min, double max, double *out, char **err) {
	if (!want_args(n, 1, err))
		return false;
	char *end;
	errno = 0;
	double v = strtod(n->args[1], &end);
	if (errno || *end || v < min || v > max)
		return parse_error(err, n->line, "'%s' wants a number from %g to %g",
			n->args[0], min, max);
	*out = v;
	return true;
}

static bool parse_bool_str(const char *s, bool *out) {
	if (!strcmp(s, "on") || !strcmp(s, "yes") || !strcmp(s, "true")) {
		*out = true;
		return true;
	}
	if (!strcmp(s, "off") || !strcmp(s, "no") || !strcmp(s, "false")) {
		*out = false;
		return true;
	}
	return false;
}

static bool parse_bool(struct node *n, bool *out, char **err) {
	if (!want_args(n, 1, err))
		return false;
	if (!parse_bool_str(n->args[1], out))
		return parse_error(err, n->line, "'%s' wants on or off", n->args[0]);
	return true;
}

static bool parse_color_str(const char *s, float out[4]) {
	if (s[0] != '#')
		return false;
	size_t len = strlen(s + 1);
	if (len != 6 && len != 8)
		return false;
	for (size_t i = 1; i <= len; i++)
		if (!isxdigit((unsigned char)s[i]))
			return false;
	unsigned long v = strtoul(s + 1, NULL, 16);
	if (len == 6)
		v = (v << 8) | 0xff;
	out[0] = ((v >> 24) & 0xff) / 255.0f;
	out[1] = ((v >> 16) & 0xff) / 255.0f;
	out[2] = ((v >> 8) & 0xff) / 255.0f;
	out[3] = (v & 0xff) / 255.0f;
	return true;
}

static bool parse_color(struct node *n, float out[4], char **err) {
	if (!want_args(n, 1, err))
		return false;
	if (!parse_color_str(n->args[1], out))
		return parse_error(err, n->line, "'%s' wants a colour like #d79921", n->args[0]);
	return true;
}

static bool parse_string(struct node *n, char **out, char **err) {
	if (!want_args(n, 1, err))
		return false;
	free(*out);
	*out = xstrdup(n->args[1]);
	return true;
}

/* cursor NAME [SIZE]: the pointer's theme, for blisswm and the apps */
static bool parse_cursor(struct bliss_config *c, struct node *n, char **err) {
	if (n->nargs < 2 || n->nargs > 3)
		return parse_error(err, n->line, "cursor wants a theme name, and optionally a size");
	free(c->cursor_theme);
	c->cursor_theme = xstrdup(n->args[1]);
	if (n->nargs == 3) {
		int size = atoi(n->args[2]);
		if (size < 8 || size > 256)
			return parse_error(err, n->line, "cursor size wants 8 to 256, not '%s'", n->args[2]);
		c->cursor_size = size;
	}
	return true;
}

static bool unknown(struct node *n, const char *where, char **err) {
	return parse_error(err, n->line, "unknown %s '%s'", where, n->args[0]);
}

static bool want_block(struct node *n, char **err) {
	if (!n->block)
		return parse_error(err, n->line, "'%s' needs a { } block", n->args[0]);
	return true;
}

/* ---- themes ---- */

static const struct bliss_theme builtin_theme = {
	.name = "gruvbox",
	.bg = {0x28 / 255.0f, 0x28 / 255.0f, 0x28 / 255.0f, 1},
	.surface = {0x32 / 255.0f, 0x30 / 255.0f, 0x2f / 255.0f, 1},
	.border = {0x3c / 255.0f, 0x38 / 255.0f, 0x36 / 255.0f, 1},
	.accent = {0xd7 / 255.0f, 0x99 / 255.0f, 0x21 / 255.0f, 1},
	.text = {0xeb / 255.0f, 0xdb / 255.0f, 0xb2 / 255.0f, 1},
	.muted = {0x92 / 255.0f, 0x83 / 255.0f, 0x74 / 255.0f, 1},
	.urgent = {0xcc / 255.0f, 0x24 / 255.0f, 0x1d / 255.0f, 1},
};

static char *config_dir(void) {
	struct strbuf sb = {0};
	const char *xdg = getenv("XDG_CONFIG_HOME");
	if (xdg && *xdg)
		sb_printf(&sb, "%s/blisswm", xdg);
	else
		sb_printf(&sb, "%s/.config/blisswm", getenv("HOME") ? getenv("HOME") : ".");
	return sb.data;
}

/* User themes, then themes/ beside the binary (running from the repo),
 * then the installed ones */
static char *find_theme(const char *name) {
	if (strchr(name, '/'))
		return access(name, R_OK) == 0 ? xstrdup(name) : NULL;

	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	exe[n > 0 ? n : 0] = '\0';
	char *dir = config_dir();
	const char *bases[] = {dir, n > 0 ? dirname(exe) : NULL, BLISSWM_DATADIR};

	char *found = NULL;
	for (size_t i = 0; i < LENGTH(bases) && !found; i++) {
		if (!bases[i])
			continue;
		struct strbuf sb = {0};
		sb_printf(&sb, "%s/themes/%s.theme", bases[i], name);
		if (access(sb.data, R_OK) == 0)
			found = sb.data;
		else
			sb_free(&sb);
	}
	free(dir);
	return found;
}

/* Theme files are lines of "role #colour". Roles we don't know are left for
 * the suite tools; missing roles keep the built-in value. */
static bool load_theme(const char *name, struct bliss_theme *out, char **path_out, char **err) {
	char *path = find_theme(name);
	if (!path) {
		struct strbuf sb = {0};
		sb_printf(&sb, "theme '%s' not found", name);
		*err = sb.data;
		return false;
	}
	char *src = read_file(path, err);
	if (!src) {
		free(path);
		return false;
	}
	struct node root;
	bool ok = parse_source(src, &root, err);
	*out = builtin_theme;
	snprintf(out->name, sizeof(out->name), "%s", name);
	struct {
		const char *role;
		float *color;
	} roles[] = {
		{"bg", out->bg}, {"surface", out->surface}, {"border", out->border},
		{"accent", out->accent}, {"text", out->text}, {"muted", out->muted},
		{"urgent", out->urgent},
	};
	for (size_t i = 0; ok && i < root.nchildren; i++) {
		struct node *n = &root.children[i];
		for (size_t r = 0; r < LENGTH(roles); r++)
			if (!strcmp(n->args[0], roles[r].role))
				ok = parse_color(n, roles[r].color, err);
	}
	if (!ok) {
		/* Point the error at the theme file, not the config */
		struct strbuf sb = {0};
		sb_printf(&sb, "%s: %s", path, *err);
		free(*err);
		*err = sb.data;
		free(path);
	} else {
		*path_out = path;
	}
	node_free(&root);
	free(src);
	return ok;
}

/* ---- config interpretation ---- */

struct parsed_colors {
	bool has_bg, has_active, has_inactive;
	float bg[4], active[4], inactive[4];
};

static void config_free(struct bliss_config *c) {
	free(c->theme_name);
	free(c->cursor_theme);
	free(c->keyboard.layout);
	free(c->keyboard.variant);
	free(c->keyboard.options);
	free(c->keyboard.model);
	for (size_t i = 0; i < c->nbinds; i++) {
		free(c->binds[i].command);
		free(c->binds[i].keys);
		free(c->binds[i].line_command);
	}
	free(c->binds);
	for (size_t i = 0; i < c->nrules; i++) {
		free(c->rules[i].app_id);
		free(c->rules[i].title);
	}
	free(c->rules);
	for (size_t i = 0; i < c->noutput_rules; i++)
		free(c->output_rules[i].name);
	free(c->output_rules);
	for (size_t i = 0; i < c->nexecs; i++)
		free(c->execs[i]);
	free(c->execs);
	*c = (struct bliss_config){0};
}

static void config_defaults(struct bliss_config *c) {
	*c = (struct bliss_config){
		.border = 2,
		.gaps_inner = 6,
		.gaps_outer = 10,
		.mfact = 0.55f,
		.dim_inactive = 0.08f,
		.nightlight_temperature = 4000,
		.opacity = 1.0f,
		.inactive_opacity = 0.92f,
		.nmaster = 1,
		.focus_follows_mouse = true,
		.blur = true,
		.blur_radius = 5,
		.blur_passes = 3,
		.shadows = true,
		.shadow_blur = 14,
		.shadow_color = {0, 0, 0, 0.45f},
		.animations = true,
		.restore_session = true,
		.learn_habits = true,
		.gamemode = true,
		.theme_apps = true,
		.animation_ms = 180,
		.theme_name = xstrdup("everforest"),
		.keyboard = {.repeat_rate = 35, .repeat_delay = 250},
		.pointer = {.accel_profile = ACCEL_DEFAULT, .tap = true},
	};
}

static bool parse_general(struct bliss_config *c, struct node *b, char **err) {
	for (size_t i = 0; i < b->nchildren; i++) {
		struct node *n = &b->children[i];
		const char *k = n->args[0];
		double f = c->mfact;
		bool ok;
		if (!strcmp(k, "border"))
			ok = parse_int(n, 0, 64, &c->border, err);
		else if (!strcmp(k, "gaps_inner"))
			ok = parse_int(n, 0, 200, &c->gaps_inner, err);
		else if (!strcmp(k, "gaps_outer"))
			ok = parse_int(n, 0, 200, &c->gaps_outer, err);
		else if (!strcmp(k, "master_ratio")) {
			ok = parse_float(n, 0.1, 0.9, &f, err);
			c->mfact = f;
		} else if (!strcmp(k, "dim_inactive")) {
			ok = parse_float(n, 0, 0.6, &f, err);
			c->dim_inactive = f;
		} else if (!strcmp(k, "nightlight_temperature")) {
			ok = parse_int(n, 1000, 6500, &c->nightlight_temperature, err);
		} else if (!strcmp(k, "opacity")) {
			ok = parse_float(n, 0.5, 1, &f, err);
			c->opacity = f;
		} else if (!strcmp(k, "inactive_opacity")) {
			ok = parse_float(n, 0.5, 1, &f, err);
			c->inactive_opacity = f;
		} else if (!strcmp(k, "master_count"))
			ok = parse_int(n, 0, 16, &c->nmaster, err);
		else if (!strcmp(k, "layout")) {
			const char *v = n->nargs == 2 ? n->args[1] : "";
			ok = true;
			if (!strcmp(v, "master"))
				c->layout = LAYOUT_MASTER;
			else if (!strcmp(v, "dwindle"))
				c->layout = LAYOUT_DWINDLE;
			else
				ok = parse_error(err, n->line, "layout wants master or dwindle");
		} else if (!strcmp(k, "focus_follows_mouse"))
			ok = parse_bool(n, &c->focus_follows_mouse, err);
		else if (!strcmp(k, "allow_tearing"))
			ok = parse_bool(n, &c->allow_tearing, err);
		else if (!strcmp(k, "blur"))
			ok = parse_bool(n, &c->blur, err);
		else if (!strcmp(k, "blur_radius"))
			ok = parse_int(n, 1, 32, &c->blur_radius, err);
		else if (!strcmp(k, "blur_passes"))
			ok = parse_int(n, 1, 8, &c->blur_passes, err);
		else if (!strcmp(k, "shadows"))
			ok = parse_bool(n, &c->shadows, err);
		else if (!strcmp(k, "shadow_blur"))
			ok = parse_int(n, 0, 100, &c->shadow_blur, err);
		else if (!strcmp(k, "shadow_color"))
			ok = parse_color(n, c->shadow_color, err);
		else if (!strcmp(k, "animations"))
			ok = parse_bool(n, &c->animations, err);
		else if (!strcmp(k, "restore_session"))
			ok = parse_bool(n, &c->restore_session, err);
		else if (!strcmp(k, "learn_habits"))
			ok = parse_bool(n, &c->learn_habits, err);
		else if (!strcmp(k, "gamemode"))
			ok = parse_bool(n, &c->gamemode, err);
		else if (!strcmp(k, "theme_apps"))
			ok = parse_bool(n, &c->theme_apps, err);
		else if (!strcmp(k, "animation_duration"))
			ok = parse_int(n, 0, 2000, &c->animation_ms, err);
		else
			ok = unknown(n, "general setting", err);
		if (!ok)
			return false;
	}
	return true;
}

static bool parse_colors(struct parsed_colors *pc, struct node *b, char **err) {
	for (size_t i = 0; i < b->nchildren; i++) {
		struct node *n = &b->children[i];
		const char *k = n->args[0];
		bool ok;
		if (!strcmp(k, "background"))
			ok = pc->has_bg = parse_color(n, pc->bg, err);
		else if (!strcmp(k, "border_active"))
			ok = pc->has_active = parse_color(n, pc->active, err);
		else if (!strcmp(k, "border_inactive"))
			ok = pc->has_inactive = parse_color(n, pc->inactive, err);
		else
			ok = unknown(n, "colour", err);
		if (!ok)
			return false;
	}
	return true;
}

static bool parse_keyboard(struct bliss_config *c, struct node *b, char **err) {
	for (size_t i = 0; i < b->nchildren; i++) {
		struct node *n = &b->children[i];
		const char *k = n->args[0];
		bool ok;
		if (!strcmp(k, "layout"))
			ok = parse_string(n, &c->keyboard.layout, err);
		else if (!strcmp(k, "variant"))
			ok = parse_string(n, &c->keyboard.variant, err);
		else if (!strcmp(k, "options"))
			ok = parse_string(n, &c->keyboard.options, err);
		else if (!strcmp(k, "model"))
			ok = parse_string(n, &c->keyboard.model, err);
		else if (!strcmp(k, "repeat_rate"))
			ok = parse_int(n, 0, 200, &c->keyboard.repeat_rate, err);
		else if (!strcmp(k, "repeat_delay"))
			ok = parse_int(n, 0, 5000, &c->keyboard.repeat_delay, err);
		else
			ok = unknown(n, "keyboard setting", err);
		if (!ok)
			return false;
	}
	return true;
}

static bool parse_pointer(struct bliss_config *c, struct node *b, char **err) {
	for (size_t i = 0; i < b->nchildren; i++) {
		struct node *n = &b->children[i];
		const char *k = n->args[0];
		bool ok;
		if (!strcmp(k, "accel_profile")) {
			ok = want_args(n, 1, err);
			if (ok && !strcmp(n->args[1], "flat"))
				c->pointer.accel_profile = ACCEL_FLAT;
			else if (ok && !strcmp(n->args[1], "adaptive"))
				c->pointer.accel_profile = ACCEL_ADAPTIVE;
			else if (ok && !strcmp(n->args[1], "default"))
				c->pointer.accel_profile = ACCEL_DEFAULT;
			else if (ok)
				ok = parse_error(err, n->line, "accel_profile is flat, adaptive or default");
		} else if (!strcmp(k, "speed"))
			ok = parse_float(n, -1, 1, &c->pointer.speed, err);
		else if (!strcmp(k, "natural_scroll"))
			ok = parse_bool(n, &c->pointer.natural_scroll, err);
		else if (!strcmp(k, "tap"))
			ok = parse_bool(n, &c->pointer.tap, err);
		else
			ok = unknown(n, "pointer setting", err);
		if (!ok)
			return false;
	}
	return true;
}

static bool parse_input(struct bliss_config *c, struct node *b, char **err) {
	for (size_t i = 0; i < b->nchildren; i++) {
		struct node *n = &b->children[i];
		bool ok;
		if (!strcmp(n->args[0], "keyboard"))
			ok = want_block(n, err) && parse_keyboard(c, n, err);
		else if (!strcmp(n->args[0], "pointer"))
			ok = want_block(n, err) && parse_pointer(c, n, err);
		else
			ok = unknown(n, "input section", err);
		if (!ok)
			return false;
	}
	return true;
}

static bool parse_mods(const char *name, uint32_t *mods, bool *mod) {
	if (!strcasecmp(name, "Mod"))
		*mod = true;
	else if (!strcasecmp(name, "Super") || !strcasecmp(name, "Logo"))
		*mods |= WLR_MODIFIER_LOGO;
	else if (!strcasecmp(name, "Alt"))
		*mods |= WLR_MODIFIER_ALT;
	else if (!strcasecmp(name, "Ctrl") || !strcasecmp(name, "Control"))
		*mods |= WLR_MODIFIER_CTRL;
	else if (!strcasecmp(name, "Shift"))
		*mods |= WLR_MODIFIER_SHIFT;
	else
		return false;
	return true;
}

/* The modifiers a bind wants once Mod is known: Super, or Alt nested */
static uint32_t bind_mods(const struct bliss_bind *b) {
	uint32_t modkey = server.modkey ? server.modkey : WLR_MODIFIER_LOGO;
	return b->mods | (b->mod ? modkey : 0);
}

static void add_bind(struct bliss_config *c, uint32_t mods, bool mod,
		xkb_keysym_t sym, char *command, int line) {
	struct bliss_bind new = {
		.mods = mods, .mod = mod, .sym = xkb_keysym_to_lower(sym),
		.command = command, .line = line,
	};
	/* The same keys twice: the later line wins, as if the first were gone */
	for (size_t i = 0; i < c->nbinds; i++) {
		struct bliss_bind *old = &c->binds[i];
		if (old->sym == new.sym && bind_mods(old) == bind_mods(&new)) {
			char name[64];
			xkb_keysym_get_name(new.sym, name, sizeof(name));
			wlr_log(WLR_ERROR, "config line %d binds %s again (line %d had it "
				"for '%s'); line %d wins", line, name, old->line, old->command, line);
			old->sym = XKB_KEY_NoSymbol;
		}
	}
	c->binds = realloc(c->binds, (c->nbinds + 1) * sizeof(*c->binds));
	if (!c->binds)
		abort();
	c->binds[c->nbinds++] = new;
}

static char *replace_n(const char *s, char key) {
	struct strbuf sb = {0};
	for (; *s; s++) {
		if (s[0] == '$' && s[1] == 'n') {
			sb_append(&sb, &key, 1);
			s++;
		} else {
			sb_append(&sb, s, 1);
		}
	}
	return sb.data ? sb.data : xstrdup("");
}

static bool parse_bind(struct bliss_config *c, const char *src, struct node *n, char **err) {
	if (n->nargs < 3)
		return parse_error(err, n->line, "bind wants keys and a command");

	char *cmd = raw_args(src, n, 2);
	char *cmd_name = strndup(cmd, strcspn(cmd, " \t"));
	bool known = command_exists(cmd_name);
	free(cmd_name);
	if (!known) {
		free(cmd);
		return parse_error(err, n->line, "unknown command '%s'", n->args[2]);
	}

	/* Split "Mod+Shift+1..9" into modifiers and the key */
	uint32_t mods = 0;
	bool mod = false;
	char *keys = xstrdup(n->args[1]);
	char *key = keys, *plus;
	while ((plus = strchr(key, '+')) && plus[1]) {
		*plus = '\0';
		if (!parse_mods(key, &mods, &mod)) {
			parse_error(err, n->line, "unknown modifier '%s'", key);
			free(keys);
			free(cmd);
			return false;
		}
		key = plus + 1;
	}

	bool ok = true;
	size_t first = c->nbinds;
	if (strlen(key) == 4 && key[1] == '.' && key[2] == '.' && key[0] < key[3]) {
		for (char k = key[0]; k <= key[3]; k++) {
			char name[2] = {k, '\0'};
			xkb_keysym_t sym = xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
			if (sym == XKB_KEY_NoSymbol) {
				ok = parse_error(err, n->line, "unknown key '%s'", name);
				break;
			}
			add_bind(c, mods, mod, sym, replace_n(cmd, k), n->line);
		}
		if (ok && c->nbinds > first)
			c->binds[first].line_command = xstrdup(cmd);
		free(cmd);
	} else {
		xkb_keysym_t sym = xkb_keysym_from_name(key, XKB_KEYSYM_CASE_INSENSITIVE);
		if (sym == XKB_KEY_NoSymbol) {
			ok = parse_error(err, n->line, "unknown key '%s'", key);
			free(cmd);
		} else {
			add_bind(c, mods, mod, sym, cmd, n->line);
		}
	}
	free(keys);
	if (ok && c->nbinds > first)
		c->binds[first].keys = xstrdup(n->args[1]);
	return ok;
}

static bool parse_rule(struct bliss_config *c, struct node *n, char **err) {
	struct bliss_rule r = {.floating = -1, .fullscreen = -1, .workspace = -1, .tearing = -1};
	if (n->nargs < 3 || (n->nargs - 1) % 2)
		return parse_error(err, n->line, "rule wants app_id or title patterns, then a { } block");
	for (size_t i = 1; i + 1 < n->nargs; i += 2) {
		if (!strcmp(n->args[i], "app_id"))
			r.app_id = xstrdup(n->args[i + 1]);
		else if (!strcmp(n->args[i], "title"))
			r.title = xstrdup(n->args[i + 1]);
		else {
			free(r.app_id);
			free(r.title);
			return parse_error(err, n->line, "rules match on app_id or title, not '%s'",
				n->args[i]);
		}
	}

	bool ok = want_block(n, err);
	for (size_t i = 0; ok && i < n->nchildren; i++) {
		struct node *s = &n->children[i];
		bool b;
		if (!strcmp(s->args[0], "float")) {
			ok = parse_bool(s, &b, err);
			r.floating = b;
		} else if (!strcmp(s->args[0], "fullscreen")) {
			ok = parse_bool(s, &b, err);
			r.fullscreen = b;
		} else if (!strcmp(s->args[0], "tearing")) {
			ok = parse_bool(s, &b, err);
			r.tearing = b;
		} else if (!strcmp(s->args[0], "workspace")) {
			int ws;
			ok = parse_int(s, 1, NUM_WORKSPACES, &ws, err);
			r.workspace = ws - 1;
		} else {
			ok = unknown(s, "rule action", err);
		}
	}
	if (!ok) {
		free(r.app_id);
		free(r.title);
		return false;
	}
	c->rules = realloc(c->rules, (c->nrules + 1) * sizeof(*c->rules));
	if (!c->rules)
		abort();
	c->rules[c->nrules++] = r;
	return true;
}

/* 1920x1080, 1920x1080@100, 1920x1080@99.95 */
static bool parse_mode(const char *s, struct bliss_output_rule *r) {
	char *end;
	errno = 0;
	long w = strtol(s, &end, 10);
	if (errno || end == s || *end != 'x' || w < 1 || w > 16384)
		return false;
	s = end + 1;
	long h = strtol(s, &end, 10);
	if (errno || end == s || h < 1 || h > 16384)
		return false;
	double hz = 0;
	if (*end == '@') {
		s = end + 1;
		hz = strtod(s, &end);
		if (errno || end == s || hz <= 0 || hz > 1000)
			return false;
		if (!strcmp(end, "Hz"))
			end += 2;
	}
	if (*end)
		return false;
	r->width = w;
	r->height = h;
	r->refresh = (int)(hz * 1000 + 0.5);
	return true;
}

static bool parse_output(struct bliss_config *c, struct node *b, char **err) {
	if (b->nargs != 2)
		return parse_error(err, b->line, "output wants a name (like DP-1, or *) and a { } block");
	struct bliss_output_rule r = {.transform = -1, .adaptive_sync = -1};
	static const char *const transforms[] = {"normal", "90", "180", "270",
		"flipped", "flipped-90", "flipped-180", "flipped-270"};
	bool ok = want_block(b, err);
	for (size_t i = 0; ok && i < b->nchildren; i++) {
		struct node *n = &b->children[i];
		const char *k = n->args[0];
		if (!strcmp(k, "mode")) {
			ok = want_args(n, 1, err);
			if (ok && !strcmp(n->args[1], "preferred"))
				r.preferred = true;
			else if (ok && strcmp(n->args[1], "highest") && !parse_mode(n->args[1], &r))
				ok = parse_error(err, n->line,
					"mode is WIDTHxHEIGHT, WIDTHxHEIGHT@HZ, preferred or highest");
		} else if (!strcmp(k, "position")) {
			char *e1, *e2;
			ok = want_args(n, 2, err);
			if (ok) {
				r.x = strtol(n->args[1], &e1, 10);
				r.y = strtol(n->args[2], &e2, 10);
				if (*e1 || *e2 || e1 == n->args[1] || e2 == n->args[2])
					ok = parse_error(err, n->line, "position wants X Y, like 1920 0");
				r.has_position = true;
			}
		} else if (!strcmp(k, "scale")) {
			ok = parse_float(n, 0.25, 4, &r.scale, err);
		} else if (!strcmp(k, "transform")) {
			ok = want_args(n, 1, err);
			for (int t = 0; ok && t < (int)LENGTH(transforms); t++)
				if (!strcmp(n->args[1], transforms[t]))
					r.transform = t;
			if (ok && r.transform < 0)
				ok = parse_error(err, n->line, "transform is normal, 90, 180, 270, "
					"flipped, flipped-90, flipped-180 or flipped-270");
		} else if (!strcmp(k, "adaptive_sync") || !strcmp(k, "vrr")) {
			bool v;
			ok = parse_bool(n, &v, err);
			r.adaptive_sync = v;
		} else {
			ok = unknown(n, "output setting", err);
		}
	}
	if (!ok)
		return false;
	r.name = xstrdup(b->args[1]);
	c->output_rules = realloc(c->output_rules, (c->noutput_rules + 1) * sizeof(*c->output_rules));
	if (!c->output_rules)
		abort();
	c->output_rules[c->noutput_rules++] = r;
	return true;
}

static bool parse_config(struct bliss_config *c, const char *src, struct parsed_colors *pc,
		char **err) {
	struct node root;
	bool ok = parse_source(src, &root, err);
	for (size_t i = 0; ok && i < root.nchildren; i++) {
		struct node *n = &root.children[i];
		const char *k = n->args[0];
		if (!strcmp(k, "theme"))
			ok = parse_string(n, &c->theme_name, err);
		else if (!strcmp(k, "cursor"))
			ok = parse_cursor(c, n, err);
		else if (!strcmp(k, "general"))
			ok = want_block(n, err) && parse_general(c, n, err);
		else if (!strcmp(k, "colors") || !strcmp(k, "colours"))
			ok = want_block(n, err) && parse_colors(pc, n, err);
		else if (!strcmp(k, "input"))
			ok = want_block(n, err) && parse_input(c, n, err);
		else if (!strcmp(k, "bind"))
			ok = parse_bind(c, src, n, err);
		else if (!strcmp(k, "rule"))
			ok = parse_rule(c, n, err);
		else if (!strcmp(k, "output"))
			ok = parse_output(c, n, err);
		else if (!strcmp(k, "exec")) {
			if (n->nargs < 2) {
				ok = parse_error(err, n->line, "exec wants a command");
			} else {
				c->execs = realloc(c->execs, (c->nexecs + 1) * sizeof(*c->execs));
				if (!c->execs)
					abort();
				c->execs[c->nexecs++] = raw_args(src, n, 1);
			}
		} else
			ok = unknown(n, "setting", err);
	}
	node_free(&root);
	return ok;
}

static void resolve_colors(struct bliss_config *c, struct parsed_colors *pc) {
	memcpy(c->background, pc->has_bg ? pc->bg : c->theme.bg, sizeof(c->background));
	memcpy(c->border_active, pc->has_active ? pc->active : c->theme.accent,
		sizeof(c->border_active));
	memcpy(c->border_inactive, pc->has_inactive ? pc->inactive : c->theme.border,
		sizeof(c->border_inactive));
}

/* Load a whole config from path (built-in defaults if NULL or missing).
 * On failure *out is untouched and *err says why. */
static bool config_load(struct bliss_config *out, const char *path,
		char **new_theme_path, char **err) {
	struct bliss_config c;
	struct parsed_colors pc = {0};
	config_defaults(&c);

	char *src = NULL;
	const char *origin = "built-in defaults";
	if (path && access(path, F_OK) == 0) {
		src = read_file(path, err);
		if (!src) {
			config_free(&c);
			return false;
		}
		origin = path;
	}

	if (!parse_config(&c, src ? src : default_config, &pc, err)) {
		struct strbuf sb = {0};
		sb_printf(&sb, "%s: %s", origin, *err);
		free(*err);
		*err = sb.data;
		config_free(&c);
		free(src);
		return false;
	}
	free(src);

	/* A config with no binds would leave you with no way out */
	if (c.nbinds == 0) {
		wlr_log(WLR_ERROR, "%s has no binds, using the default ones", origin);
		struct bliss_config d;
		struct parsed_colors dpc = {0};
		config_defaults(&d);
		char *derr = NULL;
		if (parse_config(&d, default_config, &dpc, &derr)) {
			c.binds = d.binds;
			c.nbinds = d.nbinds;
			d.binds = NULL;
			d.nbinds = 0;
		}
		free(derr);
		config_free(&d);
	}

	if (theme_override && strcmp(c.theme_name, theme_override_base) != 0) {
		/* The config's theme line changed: that's the newer wish */
		free(theme_override);
		free(theme_override_base);
		theme_override = theme_override_base = NULL;
	}
	const char *theme_name = theme_override ? theme_override : c.theme_name;

	/* A missing theme isn't worth refusing the whole config over */
	*new_theme_path = NULL;
	char *terr = NULL;
	if (!load_theme(theme_name, &c.theme, new_theme_path, &terr)) {
		wlr_log(WLR_ERROR, "%s, using built-in gruvbox", terr);
		free(terr);
		c.theme = builtin_theme;
	}
	resolve_colors(&c, &pc);

	*out = c;
	return true;
}

/* ---- applying and reloading ---- */

static void notify_error(const char *msg) {
	/* No shell: the message can contain anything from the config */
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		execlp("notify-send", "notify-send", "-a", "blisswm", "-u", "critical",
			"blisswm config error", msg, (char *)NULL);
		_exit(127);
	}
}

static void watch_theme(void) {
	if (inotify_fd < 0)
		return;
	if (wd_theme >= 0 && wd_theme != wd_conf)
		inotify_rm_watch(inotify_fd, wd_theme);
	wd_theme = -1;
	if (!theme_path)
		return;
	char *copy = xstrdup(theme_path);
	wd_theme = inotify_add_watch(inotify_fd, dirname(copy),
		IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
	free(copy);
}

/* The theme reaches your apps too: GTK, Qt/KDE, terminals, rofi, VS Code.
 * `blisstheme apply` writes their colour files; it runs at login and
 * whenever the theme or its file changes. Only for a real login, like the
 * session file: a nested or headless blisswm mustn't restyle your desktop.
 * BLISSWM_THEME_APPS=1 turns it on anywhere (for tests). */
static char applied_theme[128];
static bool theme_apps_ready; /* the IPC socket is up: the tool can ask us */

static void theme_apps_changed(void) {
	if (!theme_apps_ready || !config.theme_apps ||
			(!server.session && !getenv("BLISSWM_THEME_APPS")))
		return;
	struct stat st = {0};
	if (theme_path)
		stat(theme_path, &st);
	char sig[128];
	snprintf(sig, sizeof(sig), "%s:%lld:%02x%02x%02x%02x%02x%02x", config.theme.name,
		(long long)st.st_mtime,
		(int)(config.theme.bg[0] * 255), (int)(config.theme.bg[1] * 255),
		(int)(config.theme.bg[2] * 255), (int)(config.theme.accent[0] * 255),
		(int)(config.theme.accent[1] * 255), (int)(config.theme.accent[2] * 255));
	if (!strcmp(sig, applied_theme))
		return;
	snprintf(applied_theme, sizeof(applied_theme), "%s", sig);
	spawn("blisstheme apply");
}

/* After startup: the first theme goes to the apps now */
void config_theme_apps_start(void) {
	theme_apps_ready = true;
	theme_apps_changed();
}

const char *config_theme_path(void) {
	return theme_path;
}

/* Swap in a freshly loaded config and push it out to everything */
static void config_apply(struct bliss_config *next, char *next_theme_path) {
	struct bliss_config old = config;
	config = *next;
	free(theme_path);
	theme_path = next_theme_path;
	watch_theme();

	/* Keep runtime tweaks to the layout unless the config changed them */
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link) {
		if (old.binds == NULL || old.mfact != config.mfact)
			o->mfact = config.mfact;
		if (old.binds == NULL || old.nmaster != config.nmaster)
			o->nmaster = config.nmaster;
	}
	config_free(&old);

	apply_colors();
	dim_update_all();
	if (nightlight_on())
		nightlight_refresh(); /* the temperature may have changed */
	effects_apply();
	input_apply_config();
	outputs_apply_config();
	arrange_all();
	cursor_theme_apply();
	theme_apps_changed();
}

bool config_reload(char **err) {
	struct bliss_config next;
	char *next_theme_path;
	char *e = NULL;
	if (!config_load(&next, conf_path, &next_theme_path, &e)) {
		wlr_log(WLR_ERROR, "config not reloaded: %s", e);
		notify_error(e);
		ipc_event_reload(false, e);
		if (err)
			*err = e;
		else
			free(e);
		return false;
	}
	config_apply(&next, next_theme_path);
	wlr_log(WLR_INFO, "config reloaded (theme %s)", config.theme.name);
	ipc_event_reload(true, NULL);
	return true;
}

bool config_set_theme(const char *name, char **err) {
	char *path = find_theme(name);
	if (!path) {
		struct strbuf sb = {0};
		sb_printf(&sb, "theme '%s' not found", name);
		*err = sb.data;
		return false;
	}
	free(path);
	char *prev = theme_override, *prev_base = theme_override_base;
	theme_override = xstrdup(name);
	theme_override_base = xstrdup(config.theme_name);
	if (!config_reload(err)) {
		free(theme_override);
		free(theme_override_base);
		theme_override = prev;
		theme_override_base = prev_base;
		return false;
	}
	free(prev);
	free(prev_base);
	return true;
}

/* The picker's choice, for good: the config's `theme` line becomes NAME
 * (added at the top if there's none). Without a config file yet, it starts
 * from the built-in one, so your binds don't go missing. Saving reloads. */
/* Write `key value` into the config file as its first top-level `key` line,
 * or a new one at the top. The reload that follows is the caller's. */
static bool save_top_line(const char *key, const char *value, char **err) {
	char *src = NULL;
	if (access(conf_path, F_OK) == 0 && !(src = read_file(conf_path, err)))
		return false;
	const char *in = src ? src : default_config;

	/* Replace the first top-level `key` line, keeping its indent and any
	 * comment after it */
	struct strbuf out = {0};
	bool replaced = false;
	int depth = 0;
	for (const char *line = in; *line;) {
		const char *end = strchr(line, '\n');
		size_t len = end ? (size_t)(end - line + 1) : strlen(line);
		const char *p = line;
		while (p < line + len && (*p == ' ' || *p == '\t'))
			p++;
		size_t klen = strlen(key);
		bool is_key = !replaced && depth == 0 && !strncmp(p, key, klen) &&
			(p[klen] == ' ' || p[klen] == '\t');
		if (is_key) {
			const char *hash = memchr(p, '#', line + len - p);
			sb_printf(&out, "%.*s%s %s", (int)(p - line), line, key, value);
			if (hash)
				sb_printf(&out, " %.*s", (int)(line + len - hash - (end ? 1 : 0)), hash);
			sb_puts(&out, "\n");
			replaced = true;
		} else {
			sb_printf(&out, "%.*s", (int)len, line);
		}
		/* Track blocks so a `key` inside one is never touched */
		for (const char *q = line; q < line + len && *q != '#'; q++)
			depth += *q == '{' ? 1 : *q == '}' ? -1 : 0;
		line += len;
	}
	if (!replaced) {
		struct strbuf top = {0};
		sb_printf(&top, "%s %s\n%s", key, value, out.data ? out.data : "");
		sb_free(&out);
		out = top;
	}

	char *tmp_path = NULL;
	struct strbuf tp = {0};
	sb_printf(&tp, "%s.tmp", conf_path);
	tmp_path = tp.data;
	FILE *f = fopen(tmp_path, "w");
	bool ok = f && fputs(out.data, f) >= 0;
	if (f && fclose(f) != 0)
		ok = false;
	if (ok && rename(tmp_path, conf_path) != 0)
		ok = false;
	if (!ok) {
		struct strbuf sb = {0};
		sb_printf(&sb, "couldn't write %s: %s", conf_path, strerror(errno));
		*err = sb.data;
		unlink(tmp_path);
	}
	free(tmp_path);
	sb_free(&out);
	free(src);
	return ok;
}

bool config_save_theme(const char *name, char **err) {
	struct bliss_theme probe;
	char *probe_path = NULL;
	if (strchr(name, '/') || strchr(name, '\n') || strchr(name, ' ') ||
			!load_theme(name, &probe, &probe_path, err)) {
		if (!*err) {
			struct strbuf sb = {0};
			sb_printf(&sb, "theme '%s' not found", name);
			*err = sb.data;
		}
		return false;
	}
	free(probe_path);

	if (!save_top_line("theme", name, err))
		return false;
	/* Now the config says it; a live override would only get in the way */
	free(theme_override);
	free(theme_override_base);
	theme_override = theme_override_base = NULL;
	return config_reload(err);
}

/* ---- config set: one setting, written in place ---- */

struct path_part {
	char word[64], arg[128]; /* `output DP-1 {`: word output, arg DP-1 */
};

/* "input/keyboard", "output:DP-1", "." (the top level) */
static int split_block_path(const char *block, struct path_part *parts, int max) {
	if (!strcmp(block, "."))
		return 0;
	int n = 0;
	char copy[256];
	snprintf(copy, sizeof(copy), "%s", block);
	for (char *save = NULL, *c = strtok_r(copy, "/", &save); c && n < max;
			c = strtok_r(NULL, "/", &save)) {
		char *colon = strchr(c, ':');
		if (colon)
			*colon = '\0';
		snprintf(parts[n].word, sizeof(parts[n].word), "%s", c);
		snprintf(parts[n].arg, sizeof(parts[n].arg), "%s", colon ? colon + 1 : "");
		n++;
	}
	return n;
}

/* Does this line open the block `p` (`word {` or `word arg {`)? */
static bool opens_block(const char *p, const char *end, const struct path_part *part) {
	size_t wl = strlen(part->word);
	if ((size_t)(end - p) <= wl || strncmp(p, part->word, wl) || (p[wl] != ' ' && p[wl] != '\t'))
		return false;
	const char *q = p + wl;
	while (q < end && (*q == ' ' || *q == '\t'))
		q++;
	if (part->arg[0]) {
		size_t al = strlen(part->arg);
		bool quoted = *q == '"';
		if (quoted)
			q++;
		if ((size_t)(end - q) < al || strncmp(q, part->arg, al))
			return false;
		q += al;
		if (quoted) {
			if (*q != '"')
				return false;
			q++;
		}
		while (q < end && (*q == ' ' || *q == '\t'))
			q++;
	}
	return q < end && *q == '{';
}

static void indent(struct strbuf *sb, int depth) {
	for (int i = 0; i < depth; i++)
		sb_puts(sb, "    ");
}

/* The blocks from parts[from] down, with `key value` inside, at `depth` */
static void new_blocks(struct strbuf *sb, const struct path_part *parts, int n, int from,
		int depth, const char *key, const char *value) {
	for (int i = from; i < n; i++) {
		indent(sb, depth + i - from);
		if (parts[i].arg[0])
			sb_printf(sb, "%s %s {\n", parts[i].word, parts[i].arg);
		else
			sb_printf(sb, "%s {\n", parts[i].word);
	}
	indent(sb, depth + n - from);
	sb_printf(sb, "%s %s\n", key, value);
	for (int i = n - 1; i >= from; i--) {
		indent(sb, depth + i - from);
		sb_puts(sb, "}\n");
	}
}

/* The config with `key value` set inside the block: the existing line
 * replaced (its indent and comment kept), or added at the end of the block,
 * with the block made if there isn't one. value NULL removes the line. */
static char *config_with(const char *in, const struct path_part *parts, int nparts,
		const char *key, const char *value) {
	struct strbuf out = {0};
	int depth = 0, matched = 0;
	bool done = false;
	size_t klen = strlen(key);
	for (const char *line = in; *line;) {
		const char *end = strchr(line, '\n');
		size_t len = end ? (size_t)(end - line + 1) : strlen(line);
		const char *stop = line + len;
		const char *p = line;
		while (p < stop && (*p == ' ' || *p == '\t'))
			p++;
		int opens = 0, closes = 0;
		for (const char *q = p; q < stop && *q != '#'; q++) {
			if (*q == '"')
				for (q++; q < stop && *q != '"'; q++)
					;
			else if (*q == '{')
				opens++;
			else if (*q == '}')
				closes++;
		}
		bool emitted = false;
		if (!done && depth == matched && matched == nparts && !strncmp(p, key, klen) &&
				(p[klen] == ' ' || p[klen] == '\t' || p[klen] == '\n' || !p[klen])) {
			if (value) {
				const char *hash = memchr(p, '#', stop - p);
				/* The same gap as before, so aligned values stay aligned */
				const char *gap = p + klen, *gap_end = gap;
				while (gap_end < stop && (*gap_end == ' ' || *gap_end == '\t'))
					gap_end++;
				if (gap_end == gap || gap_end >= stop || *gap_end == '\n' || *gap_end == '#')
					gap = " ", gap_end = gap + 1;
				sb_printf(&out, "%.*s%s%.*s%s", (int)(p - line), line, key,
					(int)(gap_end - gap), gap, value);
				if (hash)
					sb_printf(&out, " %.*s",
						(int)(stop - hash - (end ? 1 : 0)), hash);
				sb_puts(&out, "\n");
			}
			emitted = done = true;
		} else if (!done && closes > opens && *p == '}' && depth == matched && matched > 0 &&
				depth - 1 == matched - 1) {
			/* The end of the deepest matched block: add it here */
			if (value)
				new_blocks(&out, parts, nparts, matched, depth, key, value);
			done = true;
		}
		if (!emitted)
			sb_printf(&out, "%.*s", (int)len, line);
		if (!end && !emitted)
			sb_puts(&out, "\n");
		/* Follow the blocks: one of ours opening, or closing */
		if (opens > closes && depth == matched && matched < nparts &&
				opens_block(p, stop, &parts[matched]))
			matched++;
		depth += opens - closes;
		if (depth < 0)
			depth = 0;
		if (matched > depth)
			matched = depth;
		line += len;
	}
	if (!done && value) {
		if (nparts == 0)
			sb_printf(&out, "%s %s\n", key, value);
		else {
			sb_puts(&out, "\n");
			new_blocks(&out, parts, nparts, 0, 0, key, value);
		}
	}
	return out.data ? out.data : xstrdup("");
}

static bool write_config(const char *data, char **err) {
	struct strbuf tp = {0};
	sb_printf(&tp, "%s.tmp", conf_path);
	FILE *f = fopen(tp.data, "w");
	bool ok = f && fputs(data, f) >= 0;
	if (f && fclose(f) != 0)
		ok = false;
	if (ok && rename(tp.data, conf_path) != 0)
		ok = false;
	if (!ok) {
		struct strbuf sb = {0};
		sb_printf(&sb, "couldn't write %s: %s", conf_path, strerror(errno));
		*err = sb.data;
		unlink(tp.data);
	}
	sb_free(&tp);
	return ok;
}

/* Settings from blisssettings: each pair is a key and its value (NULL to
 * remove it), all in one block, written together and checked before
 * anything is written, then reloaded once */
bool config_set(const char *block, const char *const *pairs, int npairs, char **err) {
	struct path_part parts[4];
	int nparts = split_block_path(block, parts, 4);
	for (int i = 0; i < npairs; i++) {
		const char *k = pairs[2 * i], *v = pairs[2 * i + 1];
		if (!*k || strpbrk(k, "\n{}#") || (v && strpbrk(v, "\n{}#"))) {
			*err = xstrdup("a setting can't hold newlines, braces or #");
			return false;
		}
	}
	char *src = NULL;
	if (access(conf_path, F_OK) == 0 && !(src = read_file(conf_path, err)))
		return false;
	char *text = xstrdup(src ? src : default_config);
	free(src);
	for (int i = 0; i < npairs; i++) {
		char *next = config_with(text, parts, nparts, pairs[2 * i], pairs[2 * i + 1]);
		free(text);
		text = next;
	}
	/* Only a config that loads gets written */
	struct bliss_config check;
	struct parsed_colors pc = {0};
	config_defaults(&check);
	bool ok = parse_config(&check, text, &pc, err);
	config_free(&check);
	if (ok)
		ok = write_config(text, err);
	free(text);
	if (!ok)
		return false;
	free(theme_override);
	free(theme_override_base);
	theme_override = theme_override_base = NULL;
	return config_reload(err);
}

static void json_bool(struct strbuf *sb, const char *k, bool v) {
	sb_printf(sb, "\"%s\":%s,", k, v ? "true" : "false");
}

/* `get config`: what the settings app shows */
void config_json(struct strbuf *sb) {
	struct bliss_config *c = &config;
	sb_printf(sb, "{\"border\":%d,\"gaps_inner\":%d,\"gaps_outer\":%d,\"master_ratio\":%.2f,"
		"\"master_count\":%d,\"layout\":\"%s\",\"blur_radius\":%d,\"blur_passes\":%d,"
		"\"shadow_blur\":%d,\"animation_duration\":%d,\"dim_inactive\":%.2f,"
		"\"opacity\":%.2f,\"inactive_opacity\":%.2f,\"nightlight_temperature\":%d,",
		c->border, c->gaps_inner, c->gaps_outer, c->mfact, c->nmaster,
		c->layout == LAYOUT_DWINDLE ? "dwindle" : "master", c->blur_radius, c->blur_passes,
		c->shadow_blur, c->animation_ms, c->dim_inactive, c->opacity, c->inactive_opacity,
		c->nightlight_temperature);
	json_bool(sb, "focus_follows_mouse", c->focus_follows_mouse);
	json_bool(sb, "allow_tearing", c->allow_tearing);
	json_bool(sb, "blur", c->blur);
	json_bool(sb, "shadows", c->shadows);
	json_bool(sb, "animations", c->animations);
	json_bool(sb, "restore_session", c->restore_session);
	json_bool(sb, "learn_habits", c->learn_habits);
	json_bool(sb, "gamemode", c->gamemode);
	json_bool(sb, "theme_apps", c->theme_apps);
	json_bool(sb, "nightlight", nightlight_on());
	sb_puts(sb, "\"theme\":");
	sb_json_str(sb, c->theme_name);
	sb_puts(sb, ",\"cursor\":");
	sb_json_str(sb, server.cursor_mgr && server.cursor_mgr->name ? server.cursor_mgr->name : "");
	sb_printf(sb, ",\"cursor_size\":%u,\"keyboard\":{\"layout\":",
		server.cursor_mgr ? server.cursor_mgr->size : 24);
	sb_json_str(sb, c->keyboard.layout ? c->keyboard.layout : "");
	sb_puts(sb, ",\"variant\":");
	sb_json_str(sb, c->keyboard.variant ? c->keyboard.variant : "");
	sb_puts(sb, ",\"options\":");
	sb_json_str(sb, c->keyboard.options ? c->keyboard.options : "");
	sb_printf(sb, ",\"repeat_rate\":%d,\"repeat_delay\":%d},\"pointer\":{\"accel_profile\":\"%s\","
		"\"speed\":%.2f,\"natural_scroll\":%s,\"tap\":%s},\"terminal\":",
		c->keyboard.repeat_rate, c->keyboard.repeat_delay,
		c->pointer.accel_profile == ACCEL_FLAT ? "flat" :
		c->pointer.accel_profile == ACCEL_ADAPTIVE ? "adaptive" : "default",
		c->pointer.speed, c->pointer.natural_scroll ? "true" : "false",
		c->pointer.tap ? "true" : "false");
	/* The terminal: what Mod+Return spawns */
	const char *term = "";
	for (size_t i = 0; i < c->nbinds; i++)
		if (c->binds[i].keys && c->binds[i].sym != XKB_KEY_NoSymbol &&
				!strcasecmp(c->binds[i].keys, "Mod+Return") &&
				!strncmp(c->binds[i].command, "spawn ", 6))
			term = c->binds[i].command + 6;
	sb_json_str(sb, term);
	sb_puts(sb, "}");
}

/* Is there a cursor theme called `name` where Xcursor looks? */
static bool cursor_theme_exists(const char *name) {
	const char *home = getenv("HOME"), *data = getenv("XDG_DATA_HOME");
	const char *dirs = getenv("XDG_DATA_DIRS");
	char path[PATH_MAX];
	if (home) {
		snprintf(path, sizeof(path), "%s/.icons/%s/cursors", home, name);
		if (access(path, F_OK) == 0)
			return true;
		snprintf(path, sizeof(path), "%s/%s/icons/%s/cursors",
			data && *data ? data : home, data && *data ? "" : ".local/share", name);
		if (access(path, F_OK) == 0)
			return true;
	}
	char *copy = xstrdup(dirs && *dirs ? dirs : "/usr/local/share:/usr/share");
	bool found = false;
	for (char *save = NULL, *d = strtok_r(copy, ":", &save); d && !found;
			d = strtok_r(NULL, ":", &save)) {
		snprintf(path, sizeof(path), "%s/icons/%s/cursors", d, name);
		found = access(path, F_OK) == 0;
	}
	free(copy);
	return found;
}

/* `cursor save NAME [SIZE]`: into the config, so it stays, and on now */
bool config_save_cursor(const char *name, int size, char **err) {
	if (strchr(name, '/') || strchr(name, '\n') || strchr(name, ' ') || !cursor_theme_exists(name)) {
		struct strbuf sb = {0};
		sb_printf(&sb, "cursor theme '%s' not found", name);
		*err = sb.data;
		return false;
	}
	char value[160];
	if (size > 0)
		snprintf(value, sizeof(value), "%s %d", name, size);
	else
		snprintf(value, sizeof(value), "%s", name);
	return save_top_line("cursor", value, err) && config_reload(err);
}

/* Every theme there is, for the picker: the user's first, so one of yours
 * with a built-in's name is the one listed. Title from its first comment. */
void config_list_themes(struct strbuf *sb) {
	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	exe[n > 0 ? n : 0] = '\0';
	char *dir = config_dir();
	const char *bases[] = {dir, n > 0 ? dirname(exe) : NULL, BLISSWM_DATADIR};

	char **seen = NULL;
	size_t nseen = 0;
	sb_puts(sb, "[");
	for (size_t b = 0; b < LENGTH(bases); b++) {
		if (!bases[b])
			continue;
		struct strbuf path = {0};
		sb_printf(&path, "%s/themes", bases[b]);
		struct dirent **list = NULL;
		int count = scandir(path.data, &list, NULL, alphasort);
		for (int i = 0; i < count; i++) {
			const char *file = list[i]->d_name;
			size_t len = strlen(file);
			bool dup = false;
			if (len > 6 && !strcmp(file + len - 6, ".theme")) {
				char name[64];
				snprintf(name, sizeof(name), "%.*s", (int)(len - 6), file);
				for (size_t s = 0; s < nseen; s++)
					dup |= !strcmp(seen[s], name);
				struct bliss_theme th;
				char *tpath = NULL, *err = NULL;
				if (!dup && load_theme(name, &th, &tpath, &err)) {
					seen = realloc(seen, (nseen + 1) * sizeof(*seen));
					if (!seen)
						abort();
					seen[nseen++] = xstrdup(name);
					/* Title: the first line, when it's a comment */
					char title[128] = "";
					FILE *f = fopen(tpath, "r");
					if (f && fgets(title, sizeof(title), f) && title[0] == '#') {
						title[strcspn(title, "\n")] = '\0';
						memmove(title, title + 1 + (title[1] == ' '), strlen(title) + 1);
					} else {
						snprintf(title, sizeof(title), "%s", name);
					}
					if (f)
						fclose(f);
					if (nseen > 1)
						sb_puts(sb, ",");
					sb_puts(sb, "{\"name\":");
					sb_json_str(sb, name);
					sb_puts(sb, ",\"title\":");
					sb_json_str(sb, title);
					sb_printf(sb, ",\"current\":%s,\"mine\":%s",
						!strcmp(name, config.theme.name) ? "true" : "false", b == 0 ? "true" : "false");
					json_theme_colors(sb, &th);
					sb_puts(sb, "}");
					free(tpath);
				}
				free(err);
			}
			free(list[i]);
		}
		free(list);
		sb_free(&path);
	}
	sb_puts(sb, "]");
	for (size_t s = 0; s < nseen; s++)
		free(seen[s]);
	free(seen);
	free(dir);
}

static int reload_timer_fired(void *data) {
	config_reload(NULL);
	return 0;
}

static int handle_inotify(int fd, uint32_t mask, void *data) {
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	char *conf_copy = xstrdup(conf_path);
	const char *conf_name = basename(conf_copy);
	char *theme_copy = theme_path ? xstrdup(theme_path) : NULL;
	const char *theme_name = theme_copy ? basename(theme_copy) : NULL;
	bool relevant = false;

	ssize_t len;
	while ((len = read(fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + len;) {
			struct inotify_event *ev = (struct inotify_event *)p;
			if (ev->len && ((ev->wd == wd_conf && !strcmp(ev->name, conf_name)) ||
					(ev->wd == wd_theme && theme_name && !strcmp(ev->name, theme_name))))
				relevant = true;
			p += sizeof(*ev) + ev->len;
		}
	}
	free(conf_copy);
	free(theme_copy);

	/* Editors save in bursts (write, rename, chmod); wait for it to settle */
	if (relevant)
		wl_event_source_timer_update(reload_timer, 100);
	return 0;
}

const char *config_path(void) {
	return conf_path;
}

void config_init(const char *path) {
	char *dir = config_dir();
	if (path) {
		conf_path = xstrdup(path);
	} else {
		struct strbuf sb = {0};
		sb_printf(&sb, "%s/blisswm.conf", dir);
		conf_path = sb.data;
		/* So there's something to watch for the file appearing */
		mkdir(dir, 0755);
	}
	free(dir);

	char *err = NULL, *tpath = NULL;
	struct bliss_config c;
	if (!config_load(&c, conf_path, &tpath, &err)) {
		wlr_log(WLR_ERROR, "%s; falling back to built-in defaults", err);
		notify_error(err);
		free(err);
		err = NULL;
		/* The built-in config always parses */
		config_load(&c, NULL, &tpath, &err);
		free(err);
	}
	config_apply(&c, tpath);
	wlr_log(WLR_INFO, "config: %s (theme %s)", conf_path, config.theme.name);

	inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (inotify_fd >= 0) {
		char *copy = xstrdup(conf_path);
		wd_conf = inotify_add_watch(inotify_fd, dirname(copy),
			IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE);
		free(copy);
		watch_theme();
		inotify_source = wl_event_loop_add_fd(server.event_loop, inotify_fd,
			WL_EVENT_READABLE, handle_inotify, NULL);
		reload_timer = wl_event_loop_add_timer(server.event_loop, reload_timer_fired, NULL);
	} else {
		wlr_log_errno(WLR_ERROR, "inotify unavailable, no hot reload");
	}

}

/* A nested blisswm (one in a window, for trying a build) starts only the
 * suite's own bar and wallpaper: a second notification daemon, idle daemon or
 * polkit agent would fight the real session's, or lock it */
static bool runs_nested(const char *cmd) {
	const char *keep[] = {"blissbar", "blisswall"};
	const char *base = strrchr(cmd, '/');
	base = base ? base + 1 : cmd;
	for (size_t i = 0; i < LENGTH(keep); i++) {
		size_t n = strlen(keep[i]);
		if (!strncmp(base, keep[i], n) && (base[n] == '\0' || base[n] == ' '))
			return true;
	}
	return false;
}

/* exec lines run once per session, not on reload, and come back if they crash */
void config_run_execs(void) {
	for (size_t i = 0; i < config.nexecs; i++)
		if (!server.nested || runs_nested(config.execs[i]))
			supervise_spawn(config.execs[i]);
}

void config_finish(void) {
	if (inotify_source)
		wl_event_source_remove(inotify_source);
	if (reload_timer)
		wl_event_source_remove(reload_timer);
	if (inotify_fd >= 0)
		close(inotify_fd);
	config_free(&config);
	free(conf_path);
	free(theme_path);
	free(theme_override);
	free(theme_override_base);
}

/* Does any rule speak about this window? */
bool rules_match(struct bliss_toplevel *t) {
	const char *app_id = toplevel_app_id(t) ? toplevel_app_id(t) : "";
	const char *title = toplevel_title(t) ? toplevel_title(t) : "";
	for (size_t i = 0; i < config.nrules; i++) {
		struct bliss_rule *r = &config.rules[i];
		if ((!r->app_id || fnmatch(r->app_id, app_id, 0) == 0) &&
				(!r->title || fnmatch(r->title, title, 0) == 0))
			return true;
	}
	return false;
}

void apply_rules(struct bliss_toplevel *t) {
	const char *app_id = toplevel_app_id(t) ? toplevel_app_id(t) : "";
	const char *title = toplevel_title(t) ? toplevel_title(t) : "";
	for (size_t i = 0; i < config.nrules; i++) {
		struct bliss_rule *r = &config.rules[i];
		if (r->app_id && fnmatch(r->app_id, app_id, 0) != 0)
			continue;
		if (r->title && fnmatch(r->title, title, 0) != 0)
			continue;
		if (r->floating >= 0)
			t->floating = r->floating;
		if (r->fullscreen >= 0)
			t->fullscreen = r->fullscreen;
		if (r->workspace >= 0)
			t->workspace = r->workspace;
		if (r->tearing >= 0)
			t->tearing = r->tearing;
	}
}
