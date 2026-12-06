#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "settings.h"

/* Keyboard and mouse: your layouts (add from every layout xkb knows,
 * remove with ×), the key that switches between them, key repeat, and the
 * pointer's speed, acceleration, scrolling direction and tap to click. */

#define MAX_LAYOUTS 400
#define MAX_MINE 8

struct known_layout {
	char code[16], title[96];
};
static struct known_layout known[MAX_LAYOUTS];
static const char *known_titles[MAX_LAYOUTS];
static int nknown;

static const char *const switch_opts[] = {
	"grp:alt_shift_toggle", "grp:win_space_toggle", "grp:ctrl_shift_toggle",
	"grp:caps_toggle", "grp:alt_space_toggle", "",
};
static const char *const switch_titles[] = {
	"Alt+Shift", "Super+Space", "Ctrl+Shift", "Caps Lock", "Alt+Space", "No key (the bar only)",
};
#define NSWITCH 6

static const char *const accels[] = {"flat", "adaptive", "default"};
static const char *const accel_titles[] = {
	"Flat: the same speed always", "Adaptive: faster when you move fast",
	"The device's own default",
};

/* "! layout" in evdev.lst: "  us              English (US)" */
static void load_known(void) {
	if (nknown)
		return;
	FILE *f = fopen("/usr/share/X11/xkb/rules/evdev.lst", "r");
	if (!f)
		return;
	char line[256];
	bool in_layouts = false;
	while (fgets(line, sizeof(line), f) && nknown < MAX_LAYOUTS) {
		if (line[0] == '!') {
			in_layouts = !strncmp(line, "! layout", 8);
			continue;
		}
		if (!in_layouts)
			continue;
		char code[16];
		int off = 0;
		if (sscanf(line, " %15s %n", code, &off) != 1 || !off)
			continue;
		if (!strcmp(code, "custom"))
			continue; /* xkb's placeholder for a layout of your own */
		char *title = line + off;
		title[strcspn(title, "\n")] = '\0';
		snprintf(known[nknown].code, sizeof(known[0].code), "%s", code);
		snprintf(known[nknown].title, sizeof(known[0].title), "%.95s", title);
		nknown++;
	}
	fclose(f);
	/* By name, so it's easy to find one */
	for (int i = 1; i < nknown; i++)
		for (int j = i; j > 0 && strcasecmp(known[j - 1].title, known[j].title) > 0; j--) {
			struct known_layout t = known[j];
			known[j] = known[j - 1];
			known[j - 1] = t;
		}
	for (int i = 0; i < nknown; i++)
		known_titles[i] = known[i].title;
}

static const char *title_of(const char *code) {
	for (int i = 0; i < nknown; i++)
		if (!strcmp(known[i].code, code))
			return known[i].title;
	return code;
}

static int split(const char *s, char out[][32], int max) {
	int n = 0;
	char copy[256];
	snprintf(copy, sizeof(copy), "%s", s);
	char *p = copy;
	/* Empty fields count: variants line up with layouts by position */
	while (n < max) {
		char *comma = strchr(p, ',');
		if (comma)
			*comma = '\0';
		snprintf(out[n++], 32, "%.31s", p);
		if (!comma)
			break;
		p = comma + 1;
	}
	return s[0] ? n : 0;
}

static void join(char out[][32], int n, char *buf, size_t len) {
	size_t used = 0;
	buf[0] = '\0';
	for (int i = 0; i < n; i++)
		used += snprintf(buf + used, len - used, "%s%s", i ? "," : "", out[i]);
}

static void save_layouts(char layouts[][32], char variants[][32], int n, bool has_variants) {
	char l[256], v[256];
	join(layouts, n, l, sizeof(l));
	join(variants, n, v, sizeof(v));
	bool any_variant = false;
	for (int i = 0; i < n; i++)
		any_variant |= variants[i][0] != '\0';
	if (has_variants || any_variant)
		bliss("config set input/keyboard layout %s -- variant %s", l, any_variant ? v : "-");
	else
		bliss("config set input/keyboard layout %s", l);
	config_refresh();
}

static void layouts_section(void) {
	struct theme *th = &U.th;
	char layouts[MAX_MINE][32], variants[MAX_MINE][32] = {{0}};
	const char *lstr = cfg_str("keyboard.layout", "");
	const char *vstr = cfg_str("keyboard.variant", "");
	int n = split(lstr[0] ? lstr : "us", layouts, MAX_MINE);
	split(vstr, variants, MAX_MINE);
	bool has_variants = vstr[0] != '\0';

	ui_section("Keyboard layouts");
	for (int i = 0; i < n; i++) {
		double y = ui_take(44);
		ui_fill(U.x, y + 4, U.w, 36, th->surface);
		char label[160];
		snprintf(label, sizeof(label), "%.95s%s%.31s", title_of(layouts[i]),
			variants[i][0] ? " · " : "", variants[i]);
		ui_text(F_BOLD, layouts[i], U.x + 14, y + 13, th->accent, 60);
		ui_text(F_TEXT, label, U.x + 80, y + 13, th->text, U.w - 160);
		if (i == 0)
			ui_text(F_SMALL, "first", U.x + U.w - 96, y + 14, th->muted, 50);
		if (n > 1 && ui_button(ui_id("remove-layout", i), U.x + U.w - 40, y + 8, 30, 28, "×",
				false)) {
			for (int k = i; k < n - 1; k++) {
				memcpy(layouts[k], layouts[k + 1], 32);
				memcpy(variants[k], variants[k + 1], 32);
			}
			save_layouts(layouts, variants, n - 1, has_variants);
			return;
		}
	}
	load_known();
	int add = -1;
	if (n < MAX_MINE && ui_combo("Add a layout", NULL, known_titles, nknown, &add) == UI_SET &&
			add >= 0) {
		snprintf(layouts[n], 32, "%s", known[add].code);
		variants[n][0] = '\0';
		save_layouts(layouts, variants, n + 1, has_variants);
	}

	/* The switching key lives among the xkb options; the others stay */
	const char *opts = cfg_str("keyboard.options", "");
	int sel = NSWITCH - 1;
	for (int i = 0; i < NSWITCH - 1; i++)
		if (strstr(opts, switch_opts[i]))
			sel = i;
	if (n > 1 && ui_combo("Switch layouts with", "The bar shows the new one for a moment",
			switch_titles, NSWITCH, &sel) == UI_SET) {
		char rest[256] = "", parts[8][32];
		int np = split(opts, parts, 8);
		size_t used = 0;
		for (int i = 0; i < np; i++)
			if (strncmp(parts[i], "grp:", 4) && parts[i][0])
				used += snprintf(rest + used, sizeof(rest) - used, "%s%s",
					used ? "," : "", parts[i]);
		if (switch_opts[sel][0])
			used += snprintf(rest + used, sizeof(rest) - used, "%s%s", used ? "," : "",
				switch_opts[sel]);
		bliss("config set input/keyboard options %s", rest[0] ? rest : "-");
		config_refresh();
	}
}

static void input_open(void) {
	load_known();
}

static void input_draw(void) {
	ui_title("Keyboard and mouse", "Layouts, key repeat and the pointer. Saved in the input "
		"block of your config.");
	layouts_section();

	ui_section("Typing");
	setting_slider("Repeat delay", "How long a held key waits before repeating",
		"input/keyboard", "repeat_delay", "keyboard.repeat_delay", 150, 1000, 10, "%.0f ms");
	setting_slider("Repeat rate", "Characters a second while it repeats", "input/keyboard",
		"repeat_rate", "keyboard.repeat_rate", 10, 80, 1, "%.0f");

	ui_section("Mouse and touchpad");
	setting_slider("Pointer speed", "0 is the device's own speed", "input/pointer", "speed",
		"pointer.speed", -1, 1, 0.05, "%+.2f");
	setting_choice("Acceleration", NULL, "input/pointer", "accel_profile",
		"pointer.accel_profile", accels, accel_titles, 3);
	setting_toggle("Natural scrolling", "Content follows your fingers, like on a phone",
		"input/pointer", "natural_scroll", "pointer.natural_scroll");
	setting_toggle("Tap to click", "On touchpads", "input/pointer", "tap", "pointer.tap");
	ui_space(12);
}

const struct page input_page = {
	.name = "Keyboard & mouse",
	.icon = "\xee\x8c\x92", /* keyboard */
	.open = input_open,
	.draw = input_draw,
};
