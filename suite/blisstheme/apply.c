#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../common/ipc.h"
#include "../common/theme.h"

/* `blisstheme apply`: the current theme, out to your apps. blisswm runs it
 * at login and whenever the theme changes. Each app gets its own colour file,
 * imported from its config (the import is added once, or an old one from
 * the Hyprland "tide" script is pointed here instead), and is told to reload
 * where it can:
 *
 *   GTK 3 and 4    ~/.config/gtk-{3,4}.0/bliss.css   libadwaita's named colours,
 *                  and dark or light from the theme's background
 *   Qt and KDE     a KDE colour scheme, applied with plasma-apply-colorscheme
 *                  (a custom KDE accent is dropped: the scheme carries the
 *                  theme's); KDE apps' own scheme choices are cleared so they
 *                  follow it
 *   Flatpak apps   allowed to read the GTK and KDE colours
 *   Alacritty      ~/.config/alacritty/bliss-colors.toml
 *   kitty          ~/.config/kitty/bliss.conf
 *   foot           ~/.config/foot/bliss-colors.ini
 *   rofi           ~/.config/rofi/bliss-colors.rasi and themes/bliss.rasi
 *   Luciole        ~/.config/luciole/colors.toml (Noctalia's file manager)
 *   VS Code        workbench.colorCustomizations in settings.json
 *
 * Terminals get 16 colours: the theme's color0..color15 if it has them,
 * else a palette made from its own colours. */

struct palette {
	char name[64];
	struct color bg, surface, border, accent, text, muted, urgent;
	struct color ansi[16];
	bool light;
};

static char home[1024];
static int changed; /* files written, for the summary */

/* ---- colours ---- */

static bool parse_hex(const char *s, struct color *c) {
	unsigned r, g, b;
	if (!s || sscanf(s, "#%02x%02x%02x", &r, &g, &b) != 3)
		return false;
	*c = (struct color){r / 255.0, g / 255.0, b / 255.0};
	return true;
}

static const char *hex(struct color c) {
	/* A few at a time in one printf: rotate through buffers */
	static char bufs[16][8];
	static int next;
	char *out = bufs[next++ % 16];
	snprintf(out, 8, "#%02x%02x%02x", (int)lround(c.r * 255), (int)lround(c.g * 255),
		(int)lround(c.b * 255));
	return out;
}

/* "r,g,b", as KDE writes them */
static const char *kde(struct color c) {
	static char bufs[16][16];
	static int next;
	char *out = bufs[next++ % 16];
	snprintf(out, 16, "%d,%d,%d", (int)lround(c.r * 255), (int)lround(c.g * 255),
		(int)lround(c.b * 255));
	return out;
}

static struct color mix(struct color a, struct color b, double t) {
	return (struct color){a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

static double luminance(struct color c) {
	return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
}

static void hsv(struct color c, double *h, double *s) {
	double max = fmax(c.r, fmax(c.g, c.b)), min = fmin(c.r, fmin(c.g, c.b)), d = max - min;
	*s = max > 0 ? d / max : 0;
	if (d == 0)
		*h = 0;
	else if (max == c.r)
		*h = 60 * fmod((c.g - c.b) / d + 6, 6);
	else if (max == c.g)
		*h = 60 * ((c.b - c.r) / d + 2);
	else
		*h = 60 * ((c.r - c.g) / d + 4);
}

static const struct color WHITE = {1, 1, 1}, BLACK = {0, 0, 0};

/* Text that reads on c: the theme's background or text, whichever contrasts */
static struct color on(const struct palette *p, struct color c) {
	return fabs(luminance(c) - luminance(p->bg)) > fabs(luminance(c) - luminance(p->text)) ?
		p->bg : p->text;
}

/* A theme without terminal colours: well-known hues for its brightness, red
 * from its urgent colour, the one nearest its accent swapped for the accent,
 * and the greys from its own */
static void derive_ansi(struct palette *p) {
	static const char *const dark[] = {"#98c379", "#e5c07b", "#61afef", "#c678dd", "#56b6c2"};
	static const char *const lite[] = {"#2e7d32", "#9a6700", "#0550ae", "#8250df", "#1b7c83"};
	struct color *a = p->ansi;
	a[1] = p->urgent;
	for (int i = 0; i < 5; i++)
		parse_hex((p->light ? lite : dark)[i], &a[2 + i]);

	double ah, as;
	hsv(p->accent, &ah, &as);
	if (as > 0.3) {
		int best = -1;
		double best_d = 40;
		for (int i = 1; i <= 6; i++) {
			double h, s;
			hsv(a[i], &h, &s);
			double d = fabs(h - ah);
			d = d > 180 ? 360 - d : d;
			if (d < best_d) {
				best_d = d;
				best = i;
			}
		}
		if (best > 0)
			a[best] = p->accent;
	}
	for (int i = 1; i <= 6; i++)
		a[8 + i] = p->light ? mix(a[i], BLACK, 0.15) : mix(a[i], WHITE, 0.2);
	if (p->light) {
		a[0] = p->text;
		a[7] = p->border;
		a[8] = p->muted;
		a[15] = p->surface;
	} else {
		a[0] = p->border;
		a[7] = mix(p->text, p->muted, 0.4);
		a[8] = p->muted;
		a[15] = p->text;
	}
}

/* The theme from blisswm, and its file for the extra colours */
static bool load_palette(struct palette *p) {
	struct json *reply = bliss_request("get theme");
	struct json *t = json_get(reply, "result");
	if (!t) {
		json_free(reply);
		return false;
	}
	snprintf(p->name, sizeof(p->name), "%s", json_str(json_get(t, "name"), "blisswm"));
	parse_hex(json_str(json_get(t, "bg"), NULL), &p->bg);
	parse_hex(json_str(json_get(t, "surface"), NULL), &p->surface);
	parse_hex(json_str(json_get(t, "border"), NULL), &p->border);
	parse_hex(json_str(json_get(t, "accent"), NULL), &p->accent);
	parse_hex(json_str(json_get(t, "text"), NULL), &p->text);
	parse_hex(json_str(json_get(t, "muted"), NULL), &p->muted);
	parse_hex(json_str(json_get(t, "urgent"), NULL), &p->urgent);
	p->light = luminance(p->bg) > 0.5;
	derive_ansi(p);

	/* color0..color15 from the file override the made-up ones */
	FILE *f = fopen(json_str(json_get(t, "path"), ""), "r");
	json_free(reply);
	if (f) {
		char line[256], hexs[16];
		int n;
		while (fgets(line, sizeof(line), f))
			if (sscanf(line, " color%d %15s", &n, hexs) == 2 && n >= 0 && n < 16)
				parse_hex(hexs, &p->ansi[n]);
		fclose(f);
	}
	return true;
}

/* ---- files ---- */

static void mkdirs(const char *path) {
	char dir[2700];
	snprintf(dir, sizeof(dir), "%s", path);
	for (char *s = dir + 1; *s; s++) {
		if (*s == '/') {
			*s = '\0';
			mkdir(dir, 0755);
			*s = '/';
		}
	}
}

static char *path(const char *fmt, ...) {
	static char bufs[8][2600];
	static int next;
	char rel[1536];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(rel, sizeof(rel), fmt, ap);
	va_end(ap);
	char *out = bufs[next++ % 8];
	snprintf(out, 2600, "%s/%s", home, rel);
	return out;
}

static char *read_file(const char *p) {
	FILE *f = fopen(p, "r");
	if (!f)
		return NULL;
	char *buf = NULL;
	size_t len = 0;
	FILE *mem = open_memstream(&buf, &len);
	char chunk[4096];
	size_t n;
	while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0)
		fwrite(chunk, 1, n, mem);
	fclose(mem);
	fclose(f);
	return buf;
}

/* Whole, or not at all: written beside it, then renamed over it */
static bool write_file(const char *p, const char *text) {
	mkdirs(p);
	char tmp[2700];
	snprintf(tmp, sizeof(tmp), "%s.bliss-tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		fprintf(stderr, "blisstheme: %s: %s\n", p, strerror(errno));
		return false;
	}
	bool ok = fputs(text, f) >= 0;
	ok = fclose(f) == 0 && ok;
	if (!ok || rename(tmp, p) != 0) {
		fprintf(stderr, "blisstheme: %s: %s\n", p, strerror(errno));
		unlink(tmp);
		return false;
	}
	changed++;
	return true;
}

/* Replace every `from` with `to` */
static char *replace(const char *text, const char *from, const char *to) {
	char *out = NULL;
	size_t len = 0;
	FILE *mem = open_memstream(&out, &len);
	size_t fl = strlen(from);
	for (const char *s = text; *s;) {
		const char *hit = strstr(s, from);
		if (!hit) {
			fputs(s, mem);
			break;
		}
		fwrite(s, 1, hit - s, mem);
		fputs(to, mem);
		s = hit + fl;
	}
	fclose(mem);
	return out;
}

/* A config's include of our colour file: the Hyprland script's one becomes
 * ours; without either, `add` goes at the top (or the end) */
static void ensure_include(const char *config, const char *old, const char *ours,
		const char *add, bool at_top, bool create) {
	char *cur = read_file(config);
	if (!cur && !create)
		return;
	if (!cur)
		cur = strdup("");
	char *next = NULL;
	if (strstr(cur, ours)) {
		free(cur);
		return;
	}
	if (old && strstr(cur, old))
		next = replace(cur, old, ours);
	else if (at_top)
		asprintf(&next, "%s\n%s", add, cur);
	else
		asprintf(&next, "%s%s%s\n", cur, *cur && cur[strlen(cur) - 1] != '\n' ? "\n" : "", add);
	write_file(config, next);
	free(next);
	free(cur);
}

static void run(const char *cmd) {
	int status = system(cmd);
	(void)status;
}

static bool have(const char *program) {
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", program);
	return system(cmd) == 0;
}

/* ---- GTK 3 and 4 ---- */

static void apply_gtk(const struct palette *p) {
	char *css = NULL;
	asprintf(&css,
		"/* blisswm theme %s: written by `blisstheme apply`, don't edit */\n"
		"@define-color accent_color %s;\n"
		"@define-color accent_bg_color %s;\n"
		"@define-color accent_fg_color %s;\n"
		"@define-color window_bg_color %s;\n"
		"@define-color window_fg_color %s;\n"
		"@define-color view_bg_color %s;\n"
		"@define-color view_fg_color %s;\n"
		"@define-color headerbar_bg_color %s;\n"
		"@define-color headerbar_fg_color %s;\n"
		"@define-color headerbar_backdrop_color %s;\n"
		"@define-color sidebar_bg_color %s;\n"
		"@define-color sidebar_fg_color %s;\n"
		"@define-color secondary_sidebar_bg_color %s;\n"
		"@define-color card_bg_color %s;\n"
		"@define-color card_fg_color %s;\n"
		"@define-color popover_bg_color %s;\n"
		"@define-color popover_fg_color %s;\n"
		"@define-color dialog_bg_color %s;\n"
		"@define-color dialog_fg_color %s;\n"
		"@define-color borders %s;\n"
		"@define-color destructive_bg_color %s;\n"
		"@define-color destructive_color %s;\n"
		"@define-color success_color %s;\n"
		"@define-color warning_color %s;\n"
		"@define-color error_color %s;\n",
		p->name, hex(p->accent), hex(p->accent), hex(on(p, p->accent)),
		hex(p->bg), hex(p->text), hex(p->bg), hex(p->text),
		hex(p->surface), hex(p->text), hex(p->bg),
		hex(p->surface), hex(p->text), hex(p->bg),
		hex(p->surface), hex(p->text), hex(p->surface), hex(p->text),
		hex(p->surface), hex(p->text), hex(p->border),
		hex(p->urgent), hex(p->urgent), hex(p->ansi[2]), hex(p->ansi[3]), hex(p->urgent));
	for (int v = 3; v <= 4; v++) {
		write_file(path(".config/gtk-%d.0/bliss.css", v), css);
		/* gtk.css itself is rewritten every time: GTK watches it, not its
		 * imports, so this is what restyles open GTK 4 apps */
		char *main_css = path(".config/gtk-%d.0/gtk.css", v);
		char *cur = read_file(main_css);
		char *next;
		if (!cur)
			next = strdup("@import 'bliss.css';\n");
		else if (strstr(cur, "bliss.css"))
			next = strdup(cur);
		else if (strstr(cur, "@import 'tide.css';"))
			next = replace(cur, "@import 'tide.css';", "@import 'bliss.css';");
		else
			asprintf(&next, "%s%s@import 'bliss.css';\n", cur,
				*cur && cur[strlen(cur) - 1] != '\n' ? "\n" : "");
		write_file(main_css, next);
		free(cur);
		free(next);
	}
	free(css);

	if (!have("gsettings"))
		return;
	char cmd[512];
	snprintf(cmd, sizeof(cmd), "gsettings set org.gnome.desktop.interface color-scheme %s",
		p->light ? "prefer-light" : "prefer-dark");
	run(cmd);
	/* adw-gtk3 is libadwaita's look for GTK 3, and reads the same colours;
	 * switching away and back makes open GTK 3 apps take them */
	const char *gtk3 = p->light ? "adw-gtk3" : "adw-gtk3-dark";
	char *local = path(".local/share/themes/%s", gtk3), sys[256];
	snprintf(sys, sizeof(sys), "/usr/share/themes/%s", gtk3);
	if (access(local, F_OK) == 0 || access(sys, F_OK) == 0) {
		snprintf(cmd, sizeof(cmd), "gsettings set org.gnome.desktop.interface gtk-theme Adwaita; "
			"gsettings set org.gnome.desktop.interface gtk-theme %s", gtk3);
		run(cmd);
	}
}

/* ---- Qt and KDE ---- */

static void kde_group(FILE *f, const char *group, const struct palette *p, struct color bg,
		struct color alt, struct color fg) {
	fprintf(f, "[Colors:%s]\n", group);
	fprintf(f, "BackgroundAlternate=%s\n", kde(alt));
	fprintf(f, "BackgroundNormal=%s\n", kde(bg));
	fprintf(f, "DecorationFocus=%s\n", kde(p->accent));
	fprintf(f, "DecorationHover=%s\n", kde(p->accent));
	fprintf(f, "ForegroundActive=%s\n", kde(p->accent));
	fprintf(f, "ForegroundInactive=%s\n", kde(mix(fg, bg, 0.4)));
	fprintf(f, "ForegroundLink=%s\n", kde(p->ansi[4]));
	fprintf(f, "ForegroundNegative=%s\n", kde(p->urgent));
	fprintf(f, "ForegroundNeutral=%s\n", kde(p->ansi[3]));
	fprintf(f, "ForegroundNormal=%s\n", kde(fg));
	fprintf(f, "ForegroundPositive=%s\n", kde(p->ansi[2]));
	fprintf(f, "ForegroundVisited=%s\n\n", kde(p->ansi[5]));
}

static void apply_kde(const struct palette *p) {
	/* A new name for each theme: plasma-apply-colorscheme won't re-apply the
	 * scheme that's already set */
	char scheme[96], title[96];
	snprintf(scheme, sizeof(scheme), "BlissWM%c%s", p->name[0] & ~0x20, p->name + 1);
	for (char *s = scheme; *s; s++)
		if (*s == '-')
			*s = '_';
	snprintf(title, sizeof(title), "blisswm (%s)", p->name);

	char *text = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&text, &len);
	fprintf(f, "# blisswm theme %s: written by `blisstheme apply`, don't edit\n", p->name);
	fprintf(f, "[General]\nColorScheme=%s\nName=%s\nshadeSortColumn=true\n\n", scheme, title);
	fprintf(f, "[KDE]\ncontrast=4\n\n");
	struct color button = mix(p->surface, p->border, 0.5);
	kde_group(f, "Button", p, button, p->surface, p->text);
	kde_group(f, "Complementary", p, p->surface, p->bg, p->text);
	kde_group(f, "Header", p, p->surface, p->bg, p->text);
	kde_group(f, "Selection", p, p->accent, mix(p->accent, p->bg, 0.2), on(p, p->accent));
	kde_group(f, "Tooltip", p, p->surface, p->bg, p->text);
	kde_group(f, "View", p, p->bg, mix(p->bg, p->surface, 0.5), p->text);
	kde_group(f, "Window", p, p->bg, p->surface, p->text);
	fprintf(f, "[WM]\nactiveBackground=%s\nactiveBlend=%s\nactiveForeground=%s\n"
		"inactiveBackground=%s\ninactiveBlend=%s\ninactiveForeground=%s\n",
		kde(p->surface), kde(p->surface), kde(p->text),
		kde(p->bg), kde(p->bg), kde(p->muted));
	fclose(f);

	/* Old ones of ours go, so the list in KDE's settings stays short */
	char *dir = path(".local/share/color-schemes");
	DIR *d = opendir(dir);
	struct dirent *e;
	char keep[128];
	snprintf(keep, sizeof(keep), "%s.colors", scheme);
	while (d && (e = readdir(d)))
		if (!strncmp(e->d_name, "BlissWM", 7) && strcmp(e->d_name, keep)) {
			char old[2700];
			snprintf(old, sizeof(old), "%s/%s", dir, e->d_name);
			unlink(old);
		}
	if (d)
		closedir(d);
	write_file(path(".local/share/color-schemes/%s.colors", scheme), text);
	free(text);

	/* A custom accent in KDE's settings would win over the scheme's: drop
	 * it, so the scheme's selection and focus colours (the theme's accent)
	 * are used */
	char *globals = path(".config/kdeglobals");
	char *cur = read_file(globals);
	if (cur) {
		char *out = NULL;
		size_t olen = 0;
		FILE *mem = open_memstream(&out, &olen);
		bool in_general = false, edited = false;
		for (char *line = cur; *line;) {
			char *end = strchr(line, '\n');
			size_t l = end ? (size_t)(end - line + 1) : strlen(line);
			if (*line == '[')
				in_general = !strncmp(line, "[General]", 9);
			if (in_general && (!strncmp(line, "AccentColor=", 12) ||
					!strncmp(line, "accentColorFromWallpaper=", 25)))
				edited = true;
			else
				fwrite(line, 1, l, mem);
			line += l;
		}
		fclose(mem);
		if (edited)
			write_file(globals, out);
		free(out);
		free(cur);
	}
	if (have("plasma-apply-colorscheme")) {
		char cmd[256];
		snprintf(cmd, sizeof(cmd), "plasma-apply-colorscheme %s >/dev/null 2>&1", scheme);
		run(cmd);
	}
}

/* KDE apps can pick a scheme of their own (Dolphin's Settings, Window Color
 * Scheme), which beats the system's: back to following it */
static void follow_system_scheme(void) {
	DIR *d = opendir(path(".config"));
	struct dirent *e;
	while (d && (e = readdir(d))) {
		size_t n = strlen(e->d_name);
		if (n < 3 || strcmp(e->d_name + n - 2, "rc") || !strcmp(e->d_name, "kdeglobals"))
			continue;
		char *file = path(".config/%s", e->d_name);
		char *cur = read_file(file);
		if (!cur || !strstr(cur, "[UiSettings]")) {
			free(cur);
			continue;
		}
		char *out = NULL;
		size_t len = 0;
		FILE *mem = open_memstream(&out, &len);
		bool in_ui = false, edited = false;
		for (char *line = cur; *line;) {
			char *end = strchr(line, '\n');
			size_t l = end ? (size_t)(end - line + 1) : strlen(line);
			if (*line == '[')
				in_ui = !strncmp(line, "[UiSettings]", 12);
			if (in_ui && !strncmp(line, "ColorScheme=", 12) && line[12] != '\n' && line[12]) {
				fputs("ColorScheme=\n", mem);
				edited = true;
			} else {
				fwrite(line, 1, l, mem);
			}
			line += l;
		}
		fclose(mem);
		if (edited)
			write_file(file, out);
		free(out);
		free(cur);
	}
	if (d)
		closedir(d);
}

/* Flatpak apps can't see ~/.config: let them read the GTK and KDE colours
 * (once; flatpak remembers it) */
static void let_flatpaks_see(void) {
	if (!have("flatpak"))
		return;
	char *global = read_file(path(".local/share/flatpak/overrides/global"));
	bool done = global && strstr(global, "xdg-config/gtk-4.0") &&
		strstr(global, "xdg-config/kdeglobals");
	free(global);
	if (!done)
		run("flatpak override --user --filesystem=xdg-config/gtk-3.0:ro "
			"--filesystem=xdg-config/gtk-4.0:ro --filesystem=xdg-config/kdeglobals:ro "
			">/dev/null 2>&1");
}

/* ---- terminals ---- */

static void apply_alacritty(const struct palette *p) {
	static const char *const names[] = {"black", "red", "green", "yellow", "blue", "magenta",
		"cyan", "white"};
	char *text = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&text, &len);
	fprintf(f, "# blisswm theme %s: written by `blisstheme apply`, don't edit\n", p->name);
	fprintf(f, "[colors.primary]\nbackground = \"%s\"\nforeground = \"%s\"\n",
		hex(p->bg), hex(p->text));
	fprintf(f, "[colors.cursor]\ntext = \"%s\"\ncursor = \"%s\"\n", hex(p->bg), hex(p->accent));
	fprintf(f, "[colors.selection]\ntext = \"CellForeground\"\nbackground = \"%s\"\n",
		hex(mix(p->bg, p->accent, 0.3)));
	fprintf(f, "[colors.normal]\n");
	for (int i = 0; i < 8; i++)
		fprintf(f, "%s = \"%s\"\n", names[i], hex(p->ansi[i]));
	fprintf(f, "[colors.bright]\n");
	for (int i = 0; i < 8; i++)
		fprintf(f, "%s = \"%s\"\n", names[i], hex(p->ansi[8 + i]));
	fclose(f);
	write_file(path(".config/alacritty/bliss-colors.toml"), text);
	free(text);

	/* Imported from alacritty.toml; it reloads by itself */
	char *conf = path(".config/alacritty/alacritty.toml");
	char *cur = read_file(conf);
	const char *ours = "~/.config/alacritty/bliss-colors.toml";
	if (cur && !strstr(cur, "bliss-colors.toml")) {
		char *next = NULL;
		if (strstr(cur, "tide-colors.toml"))
			next = replace(cur, "~/.config/alacritty/tide-colors.toml", ours);
		else if (strstr(cur, "import = ["))
			next = replace(cur, "import = [", "import = [\"~/.config/alacritty/bliss-colors.toml\", ");
		else if (strstr(cur, "[general]\n"))
			next = replace(cur, "[general]\n",
				"[general]\nimport = [\"~/.config/alacritty/bliss-colors.toml\"]\n");
		else
			asprintf(&next, "[general]\nimport = [\"%s\"]\n\n%s", ours, cur);
		if (next && strstr(next, "bliss-colors.toml"))
			write_file(conf, next);
		free(next);
	} else if (!cur && have("alacritty")) {
		char *text2 = NULL;
		asprintf(&text2, "[general]\nimport = [\"%s\"]\n", ours);
		write_file(conf, text2);
		free(text2);
	}
	free(cur);
}

static void apply_kitty(const struct palette *p) {
	char *text = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&text, &len);
	fprintf(f, "# blisswm theme %s: written by `blisstheme apply`, don't edit\n", p->name);
	fprintf(f, "background %s\nforeground %s\n", hex(p->bg), hex(p->text));
	fprintf(f, "selection_background %s\nselection_foreground %s\n",
		hex(mix(p->bg, p->accent, 0.3)), hex(p->text));
	fprintf(f, "cursor %s\ncursor_text_color %s\nurl_color %s\n",
		hex(p->accent), hex(p->bg), hex(p->ansi[4]));
	fprintf(f, "active_border_color %s\ninactive_border_color %s\n",
		hex(p->accent), hex(p->border));
	fprintf(f, "active_tab_background %s\nactive_tab_foreground %s\n",
		hex(p->accent), hex(on(p, p->accent)));
	fprintf(f, "inactive_tab_background %s\ninactive_tab_foreground %s\n",
		hex(p->surface), hex(p->muted));
	fprintf(f, "tab_bar_background %s\n", hex(p->bg));
	for (int i = 0; i < 16; i++)
		fprintf(f, "color%d %s\n", i, hex(p->ansi[i]));
	fclose(f);
	write_file(path(".config/kitty/bliss.conf"), text);
	free(text);
	if (have("kitty"))
		ensure_include(path(".config/kitty/kitty.conf"), "include tide.conf",
			"include bliss.conf", "include bliss.conf", false, true);
	run("pkill -USR1 -x kitty >/dev/null 2>&1");
}

static void foot_colors(FILE *f, const char *section, const struct palette *p) {
	fprintf(f, "[%s]\nbackground=%s\nforeground=%s\n", section, hex(p->bg) + 1, hex(p->text) + 1);
	fprintf(f, "selection-background=%s\nselection-foreground=%s\n",
		hex(mix(p->bg, p->accent, 0.3)) + 1, hex(p->text) + 1);
	fprintf(f, "cursor=%s %s\n", hex(p->bg) + 1, hex(p->accent) + 1);
	for (int i = 0; i < 8; i++)
		fprintf(f, "regular%d=%s\n", i, hex(p->ansi[i]) + 1);
	for (int i = 0; i < 8; i++)
		fprintf(f, "bright%d=%s\n", i, hex(p->ansi[8 + i]) + 1);
}

static void apply_foot(const struct palette *p) {
	char *text = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&text, &len);
	fprintf(f, "# blisswm theme %s: written by `blisstheme apply`, don't edit\n", p->name);
	/* Both of foot's schemes, so whichever it starts in is ours */
	foot_colors(f, "colors-dark", p);
	fputs("\n", f);
	foot_colors(f, "colors-light", p);
	fclose(f);
	write_file(path(".config/foot/bliss-colors.ini"), text);
	free(text);
	/* An include belongs in [main]: at the very top */
	if (have("foot"))
		ensure_include(path(".config/foot/foot.ini"), NULL, "bliss-colors.ini",
			"include=~/.config/foot/bliss-colors.ini", true, true);
}

/* ---- rofi ---- */

/* The theme used when there's no tide.rasi to start from */
static const char *const rofi_theme =
	"/* blisswm: a square card in the theme's colours */\n"
	"@import \"~/.config/rofi/bliss-colors.rasi\"\n\n"
	"* {\n    background-color: transparent;\n    text-color: @text;\n"
	"    font: \"JetBrainsMono Nerd Font 11\";\n}\n"
	"window {\n    width: 560px;\n    background-color: @base;\n"
	"    border: 1px;\n    border-color: @accent;\n    padding: 14px;\n}\n"
	"inputbar {\n    padding: 8px 10px;\n    background-color: @surface;\n"
	"    children: [prompt, entry];\n    spacing: 10px;\n}\n"
	"prompt {\n    text-color: @accent;\n}\n"
	"listview {\n    lines: 8;\n    margin: 10px 0 0 0;\n    spacing: 2px;\n}\n"
	"element {\n    padding: 6px 10px;\n    spacing: 10px;\n}\n"
	"element selected {\n    background-color: @accent;\n    text-color: @base;\n}\n"
	"element-text, element-icon {\n    text-color: inherit;\n}\n"
	"element-icon {\n    size: 20px;\n}\n";

static void apply_rofi(const struct palette *p) {
	if (!have("rofi"))
		return;
	char *text = NULL;
	asprintf(&text,
		"/* blisswm theme %s: written by `blisstheme apply`, don't edit */\n* {\n"
		"    base:    %sf2;\n    surface: %s;\n    overlay: %s;\n    text:    %s;\n"
		"    subtext: %s;\n    muted:   %s;\n    accent:  %s;\n    accent2: %s;\n}\n",
		p->name, hex(p->bg), hex(p->surface), hex(p->border), hex(p->text),
		hex(mix(p->text, p->muted, 0.5)), hex(p->muted), hex(p->accent), hex(p->ansi[5]));
	write_file(path(".config/rofi/bliss-colors.rasi"), text);
	free(text);

	/* The theme: the tide one with our colours, or a plain one */
	char *theme = path(".config/rofi/themes/bliss.rasi");
	if (access(theme, F_OK) != 0) {
		char *tide = read_file(path(".config/rofi/themes/tide.rasi"));
		char *next = tide ? replace(tide, "tide-colors.rasi", "bliss-colors.rasi") : NULL;
		write_file(theme, next ? next : rofi_theme);
		free(next);
		free(tide);
	}
	char *conf = path(".config/rofi/config.rasi");
	char *cur = read_file(conf);
	if (cur && strstr(cur, "@theme \"tide\"")) {
		char *next = replace(cur, "@theme \"tide\"", "@theme \"bliss\"");
		write_file(conf, next);
		free(next);
	} else if (!cur || !strstr(cur, "@theme")) {
		ensure_include(conf, NULL, "@theme \"bliss\"", "@theme \"bliss\"", false, true);
	}
	free(cur);
}

/* ---- Luciole, Noctalia's file manager ---- */

/* Its palette is Material's roles, in colors.toml, which it watches. The
 * surface containers climb from the background towards the border colour, so
 * raised panels read as raised in every theme */
static void apply_luciole(const struct palette *p) {
	if (!have("luciole") && access(path(".config/luciole"), F_OK) != 0)
		return;
	struct color sec = p->ansi[4], ter = p->ansi[6];
	struct {
		const char *role;
		struct color c;
	} roles[] = {
		{"primary", p->accent}, {"on_primary", on(p, p->accent)},
		{"primary_container", mix(p->bg, p->accent, 0.25)}, {"on_primary_container", p->accent},
		{"secondary", sec}, {"on_secondary", on(p, sec)},
		{"secondary_container", mix(p->bg, sec, 0.25)}, {"on_secondary_container", sec},
		{"tertiary", ter}, {"on_tertiary", on(p, ter)},
		{"tertiary_container", mix(p->bg, ter, 0.25)}, {"on_tertiary_container", ter},
		{"error", p->urgent}, {"on_error", on(p, p->urgent)},
		{"error_container", mix(p->bg, p->urgent, 0.25)}, {"on_error_container", p->urgent},
		{"surface", p->bg}, {"on_surface", p->text}, {"on_surface_variant", p->muted},
		{"surface_container_low", mix(p->bg, p->border, 0.2)},
		{"surface_container", mix(p->bg, p->border, 0.35)},
		{"surface_container_high", mix(p->bg, p->border, 0.55)},
		{"surface_container_highest", mix(p->bg, p->border, 0.75)},
		{"outline_variant", p->border},
		{"shadow", mix(p->bg, BLACK, 0.6)}, {"scrim", BLACK},
		{"hover", p->accent}, {"on_hover", on(p, p->accent)},
	};
	char *text = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&text, &len);
	fprintf(f, "# blisswm theme %s: written by `blisstheme apply`, don't edit\n", p->name);
	/* [colors] for its "auto" setting, and the same for "dark" and "light" */
	static const char *const tables[] = {"colors", "dark", "light"};
	for (int t = 0; t < 3; t++) {
		fprintf(f, "%s[%s]\n", t ? "\n" : "", tables[t]);
		for (size_t i = 0; i < sizeof(roles) / sizeof(roles[0]); i++)
			fprintf(f, "%s = \"%s\"\n", roles[i].role, hex(roles[i].c));
	}
	fclose(f);
	write_file(path(".config/luciole/colors.toml"), text);
	free(text);
}

/* ---- VS Code ---- */

/* The span of a top-level key's value in a settings.json (JSON with
 * comments): from its first character to just past its end */
static bool json_value_span(const char *s, const char *key, const char **start, const char **end) {
	int depth = 0;
	size_t kl = strlen(key);
	for (const char *c = s; *c; c++) {
		if (c[0] == '/' && c[1] == '/') {
			c = strchr(c, '\n');
			if (!c)
				return false;
			continue;
		}
		if (c[0] == '/' && c[1] == '*') {
			c = strstr(c + 2, "*/");
			if (!c)
				return false;
			c++;
			continue;
		}
		if (*c == '"') {
			const char *q = c + 1;
			while (*q && *q != '"')
				q += *q == '\\' && q[1] ? 2 : 1;
			if (!*q)
				return false;
			if (depth == 1 && (size_t)(q - c - 1) == kl && !strncmp(c + 1, key, kl)) {
				const char *v = q + 1;
				while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')
					v++;
				if (*v != ':')
					return false;
				v++;
				while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')
					v++;
				*start = v;
				/* To the end of the value: a nested object, a string, or a word */
				int d = 0;
				const char *e = v;
				for (; *e; e++) {
					if (*e == '"') {
						e++;
						while (*e && *e != '"')
							e += *e == '\\' && e[1] ? 2 : 1;
						if (!*e)
							return false;
						if (d == 0) {
							e++;
							break;
						}
						continue;
					}
					if (*e == '{' || *e == '[')
						d++;
					else if (*e == '}' || *e == ']') {
						if (d == 0)
							break;
						if (--d == 0) {
							e++;
							break;
						}
					} else if (d == 0 && (*e == ',' || *e == '\n'))
						break;
				}
				*end = e;
				return true;
			}
			c = q;
			continue;
		}
		if (*c == '{' || *c == '[')
			depth++;
		else if (*c == '}' || *c == ']')
			depth--;
	}
	return false;
}

/* Set a top-level key, replacing its value or adding it before the last } */
static char *json_set(const char *s, const char *key, const char *value) {
	const char *a, *b;
	char *out = NULL;
	if (json_value_span(s, key, &a, &b)) {
		asprintf(&out, "%.*s%s%s", (int)(a - s), s, value, b);
		return out;
	}
	const char *close = strrchr(s, '}');
	if (!close)
		return NULL;
	/* A comma after the last value, unless the object's empty */
	const char *prev = close - 1;
	while (prev > s && strchr(" \t\r\n", *prev))
		prev--;
	bool empty = *prev == '{';
	bool comma = !empty && *prev != ',';
	asprintf(&out, "%.*s%s\n    \"%s\": %s\n%s", (int)(prev - s + 1), s, comma ? "," : "",
		key, value, close);
	return out;
}

static void apply_vscode(const struct palette *p) {
	static const char *const dirs[] = {".config/Code/User", ".config/VSCodium/User",
		".config/Code - OSS/User"};
	static const char *const ansi[] = {"Black", "Red", "Green", "Yellow", "Blue", "Magenta",
		"Cyan", "White"};
	char *custom = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&custom, &len);
	struct color sel = mix(p->bg, p->accent, 0.3), hover = mix(p->bg, p->surface, 0.7);
	struct {
		const char *key;
		struct color c;
	} keys[] = {
		{"editor.background", p->bg}, {"editor.foreground", p->text},
		{"editorGutter.background", p->bg}, {"editorLineNumber.foreground", p->muted},
		{"editorLineNumber.activeForeground", p->text}, {"editorCursor.foreground", p->accent},
		{"editor.selectionBackground", sel}, {"editor.lineHighlightBackground", p->surface},
		{"editorWidget.background", p->surface}, {"editorSuggestWidget.background", p->surface},
		{"editorHoverWidget.background", p->surface}, {"editorGroupHeader.tabsBackground", p->surface},
		{"editorGroup.border", p->border}, {"tab.activeBackground", p->bg},
		{"tab.activeForeground", p->text}, {"tab.inactiveBackground", p->surface},
		{"tab.inactiveForeground", p->muted}, {"tab.activeBorderTop", p->accent},
		{"tab.border", p->border}, {"sideBar.background", p->surface},
		{"sideBar.foreground", p->text}, {"sideBar.border", p->border},
		{"sideBarSectionHeader.background", p->surface}, {"sideBarTitle.foreground", p->text},
		{"activityBar.background", p->surface}, {"activityBar.foreground", p->text},
		{"activityBar.inactiveForeground", p->muted}, {"activityBar.border", p->border},
		{"activityBarBadge.background", p->accent}, {"activityBarBadge.foreground", on(p, p->accent)},
		{"titleBar.activeBackground", p->surface}, {"titleBar.activeForeground", p->text},
		{"titleBar.inactiveBackground", p->bg}, {"titleBar.inactiveForeground", p->muted},
		{"statusBar.background", p->surface}, {"statusBar.foreground", p->text},
		{"statusBar.border", p->border}, {"statusBarItem.remoteBackground", p->accent},
		{"statusBarItem.remoteForeground", on(p, p->accent)},
		{"panel.background", p->bg}, {"panel.border", p->border},
		{"terminal.background", p->bg}, {"terminal.foreground", p->text},
		{"terminalCursor.foreground", p->accent},
		{"focusBorder", p->accent}, {"button.background", p->accent},
		{"button.foreground", on(p, p->accent)}, {"badge.background", p->accent},
		{"badge.foreground", on(p, p->accent)}, {"input.background", p->surface},
		{"input.border", p->border}, {"dropdown.background", p->surface},
		{"dropdown.border", p->border}, {"list.activeSelectionBackground", sel},
		{"list.activeSelectionForeground", p->text}, {"list.inactiveSelectionBackground", hover},
		{"list.hoverBackground", hover}, {"list.highlightForeground", p->accent},
		{"menu.background", p->surface}, {"menu.foreground", p->text},
		{"menu.selectionBackground", p->accent}, {"menu.selectionForeground", on(p, p->accent)},
		{"quickInput.background", p->surface}, {"notifications.background", p->surface},
		{"textLink.foreground", p->accent}, {"progressBar.background", p->accent},
		{"errorForeground", p->urgent}, {"minimap.background", p->bg},
		{"breadcrumb.background", p->bg}, {"widget.border", p->border},
		{"scrollbarSlider.background", mix(p->bg, p->border, 0.8)},
		{"scrollbarSlider.hoverBackground", p->border},
	};
	fprintf(f, "{\n");
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		fprintf(f, "        \"%s\": \"%s\",\n", keys[i].key, hex(keys[i].c));
	for (int i = 0; i < 16; i++)
		fprintf(f, "        \"terminal.ansi%s%s\": \"%s\"%s\n", i >= 8 ? "Bright" : "",
			ansi[i % 8], hex(p->ansi[i]), i == 15 ? "" : ",");
	fprintf(f, "    }");
	fclose(f);

	for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
		char *settings = path("%s/settings.json", dirs[d]);
		char *cur = read_file(settings);
		if (!cur)
			continue;
		char *next = json_set(cur, "workbench.colorCustomizations", custom);
		/* Syntax colours from a dark or a light theme, following the system:
		 * your own theme stays the dark one */
		const char *a, *b;
		char *tmp;
		if (next && !json_value_span(next, "workbench.preferredDarkColorTheme", &a, &b)) {
			char dark[256] = "\"Default Dark Modern\"";
			if (json_value_span(next, "workbench.colorTheme", &a, &b) && b - a < 250)
				snprintf(dark, sizeof(dark), "%.*s", (int)(b - a), a);
			tmp = json_set(next, "workbench.preferredDarkColorTheme", dark);
			free(next);
			next = tmp;
		}
		if (next && !json_value_span(next, "workbench.preferredLightColorTheme", &a, &b)) {
			tmp = json_set(next, "workbench.preferredLightColorTheme", "\"Default Light Modern\"");
			free(next);
			next = tmp;
		}
		if (next) {
			tmp = json_set(next, "window.autoDetectColorScheme", "true");
			free(next);
			next = tmp;
		}
		if (next && strcmp(next, cur))
			write_file(settings, next);
		free(next);
		free(cur);
	}
	free(custom);
}

int apply_main(void) {
	const char *h = getenv("HOME");
	if (!h || !*h) {
		fprintf(stderr, "blisstheme: no $HOME\n");
		return 1;
	}
	snprintf(home, sizeof(home), "%s", h);
	struct palette p;
	if (!load_palette(&p)) {
		fprintf(stderr, "blisstheme: blisswm isn't running\n");
		return 1;
	}
	apply_gtk(&p);
	apply_kde(&p);
	follow_system_scheme();
	let_flatpaks_see();
	apply_alacritty(&p);
	apply_kitty(&p);
	apply_foot(&p);
	apply_rofi(&p);
	apply_luciole(&p);
	apply_vscode(&p);
	printf("blisstheme: %s applied (%s), %d files\n", p.name, p.light ? "light" : "dark", changed);
	return 0;
}
