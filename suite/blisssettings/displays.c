#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "settings.h"

/* Displays: your monitors side by side as you arrange them (drag one to
 * move it; it snaps to the others' edges), and for the chosen one its
 * resolution and refresh rate, scale, rotation and adaptive sync. Apply
 * writes `output NAME { }` blocks; if you don't say Keep within 15 seconds
 * it goes back, so a mode your screen can't show undoes itself.
 *
 * Below: the monitor's brightness (DDC/CI, through ddcutil) and night
 * light. */

#define MAX_OUTPUTS 8
#define MAX_MODES 64
#define CANVAS_H 230
#define REVERT_S 15
#define SNAP 48 /* logical pixels */

struct disp {
	char name[32], desc[128];
	int x, y;
	char modes[MAX_MODES][24];
	char titles[MAX_MODES][40];
	const char *titles_p[MAX_MODES];
	int nmodes, mode;
	char cur_mode[24];
	double scale;
	int transform;
	bool vrr;
	/* What blisswm has now, to compare and to go back to */
	char was_mode[24];
	int was_x, was_y, was_transform;
	double was_scale;
	bool was_vrr;
};

static struct disp outs[MAX_OUTPUTS];
static int nouts, selected;
static int seen_generation = -1;
static bool edited;

static struct {
	bool pending;
	uint64_t deadline;
	struct disp before[MAX_OUTPUTS];
	int n;
} confirm;

static const char *const scales[] = {"1", "1.25", "1.5", "1.75", "2", "2.5", "3"};
static const char *const scale_titles[] = {"100%", "125%", "150%", "175%", "200%", "250%",
	"300%"};
#define NSCALES 7
static const char *const rotations[] = {"Normal", "90°", "180°", "270°"};
static const char *const transform_names[] = {"normal", "90", "180", "270"};

/* ---- brightness ---- */

static struct {
	bool known, available, busy;
	double value, max;
	char key[16];
} bright = {.max = 100};

static void bright_read(char *out, void *data) {
	bright.busy = false;
	bright.known = true;
	int cur, max;
	/* "VCP 10 C 50 100" */
	if (sscanf(out, "VCP %*s C %d %d", &cur, &max) == 2 && max > 0) {
		bright.available = true;
		bright.value = cur;
		bright.max = max;
	} else {
		bright.available = false;
	}
}

/* ---- the monitors ---- */

static void mode_title(const char *mode, char *out, size_t len) {
	int w, h;
	double hz;
	if (sscanf(mode, "%dx%d@%lf", &w, &h, &hz) == 3)
		snprintf(out, len, "%d × %d   %.0f Hz", w, h, hz);
	else
		snprintf(out, len, "%s", mode);
}

static void load_outputs(void) {
	struct json *list = bliss_get("outputs");
	nouts = 0;
	for (size_t i = 0; i < json_len(list) && nouts < MAX_OUTPUTS; i++) {
		struct json *o = json_at(list, i);
		struct disp *d = &outs[nouts++];
		memset(d, 0, sizeof(*d));
		snprintf(d->name, sizeof(d->name), "%s", json_str(json_get(o, "name"), "?"));
		snprintf(d->desc, sizeof(d->desc), "%s", json_str(json_get(o, "description"), ""));
		d->x = (int)json_num(json_get(o, "x"), 0);
		d->y = (int)json_num(json_get(o, "y"), 0);
		d->scale = json_num(json_get(o, "scale"), 1);
		d->transform = (int)json_num(json_get(o, "transform"), 0) & 3;
		d->vrr = json_bool(json_get(o, "adaptive_sync"), false);
		snprintf(d->cur_mode, sizeof(d->cur_mode), "%s", json_str(json_get(o, "mode"), ""));
		struct json *modes = json_get(o, "modes");
		d->mode = -1;
		for (size_t m = 0; m < json_len(modes) && d->nmodes < MAX_MODES; m++) {
			const char *ms = json_str(json_at(modes, m), "");
			bool dup = false;
			for (int k = 0; k < d->nmodes; k++)
				dup |= !strcmp(d->modes[k], ms);
			if (dup)
				continue;
			snprintf(d->modes[d->nmodes], sizeof(d->modes[0]), "%s", ms);
			mode_title(ms, d->titles[d->nmodes], sizeof(d->titles[0]));
			d->titles_p[d->nmodes] = d->titles[d->nmodes];
			if (!strcmp(ms, d->cur_mode))
				d->mode = d->nmodes;
			d->nmodes++;
		}
		memcpy(d->was_mode, d->cur_mode, sizeof(d->was_mode));
		d->was_x = d->x;
		d->was_y = d->y;
		d->was_scale = d->scale;
		d->was_transform = d->transform;
		d->was_vrr = d->vrr;
	}
	json_free(list);
	if (selected >= nouts)
		selected = 0;
	edited = false;
}

static void displays_open(void) {
	load_outputs();
	seen_generation = cfg_generation;
	if (!bright.known && !bright.busy) {
		bright.busy = job_run("ddcutil getvcp 10 --brief 2>/dev/null", bright_read, NULL);
	}
}

/* The size it takes on the desktop: the mode, scaled, turned */
static void logical_size(const struct disp *d, double *w, double *h) {
	int mw = 1920, mh = 1080;
	const char *mode = d->mode >= 0 ? d->modes[d->mode] : d->cur_mode;
	sscanf(mode, "%dx%d", &mw, &mh);
	double s = d->scale > 0 ? d->scale : 1;
	*w = mw / s;
	*h = mh / s;
	if (d->transform & 1) {
		double t = *w;
		*w = *h;
		*h = t;
	}
}

static bool changed(const struct disp *d) {
	const char *mode = d->mode >= 0 ? d->modes[d->mode] : d->cur_mode;
	return strcmp(mode, d->was_mode) || d->x != d->was_x || d->y != d->was_y ||
		fabs(d->scale - d->was_scale) > 0.001 || d->transform != d->was_transform ||
		d->vrr != d->was_vrr;
}

/* Write one monitor's block */
static bool save_output(const struct disp *d, const char *mode_in, int x, int y, double scale,
		int transform, bool vrr) {
	/* No refresh rate known (a virtual screen): just the size */
	char mode[24];
	snprintf(mode, sizeof(mode), "%s", mode_in);
	char *at = strchr(mode, '@');
	if (at && atof(at + 1) <= 0)
		*at = '\0';
	return bliss("config set output:%s mode %s -- position %d %d -- scale %.2f -- "
		"transform %s -- adaptive_sync %s", d->name, mode, x, y, scale,
		transform_names[transform & 3], vrr ? "on" : "off");
}

static void apply(void) {
	confirm.n = nouts;
	memcpy(confirm.before, outs, sizeof(outs));
	bool ok = true;
	for (int i = 0; i < nouts; i++) {
		struct disp *d = &outs[i];
		if (!changed(d))
			continue;
		const char *mode = d->mode >= 0 ? d->modes[d->mode] : d->cur_mode;
		ok &= save_output(d, mode, d->x, d->y, d->scale, d->transform, d->vrr);
	}
	if (ok) {
		confirm.pending = true;
		confirm.deadline = now_ms() + REVERT_S * 1000;
	}
	config_refresh();
	load_outputs();
	seen_generation = cfg_generation;
}

static void revert(void) {
	confirm.pending = false;
	for (int i = 0; i < confirm.n; i++) {
		struct disp *d = &confirm.before[i];
		if (!changed(d))
			continue;
		save_output(d, d->was_mode, d->was_x, d->was_y, d->was_scale, d->was_transform,
			d->was_vrr);
	}
	config_refresh();
	load_outputs();
	seen_generation = cfg_generation;
}

/* Line up with the others: beside them, or edge to edge */
static void snap(struct disp *d) {
	double w, h;
	logical_size(d, &w, &h);
	int best_dx = SNAP + 1, best_dy = SNAP + 1, sx = d->x, sy = d->y;
	for (int i = 0; i < nouts; i++) {
		struct disp *o = &outs[i];
		if (o == d)
			continue;
		double ow, oh;
		logical_size(o, &ow, &oh);
		int xs[] = {o->x - (int)w, o->x + (int)ow, o->x, o->x + (int)ow - (int)w};
		int ys[] = {o->y - (int)h, o->y + (int)oh, o->y, o->y + (int)oh - (int)h};
		for (int k = 0; k < 4; k++) {
			if (abs(xs[k] - d->x) < best_dx) {
				best_dx = abs(xs[k] - d->x);
				sx = xs[k];
			}
			if (abs(ys[k] - d->y) < best_dy) {
				best_dy = abs(ys[k] - d->y);
				sy = ys[k];
			}
		}
	}
	d->x = sx;
	d->y = sy;
}

/* The top-left one at 0, 0 */
static void normalise(void) {
	int minx = 1 << 30, miny = 1 << 30;
	for (int i = 0; i < nouts; i++) {
		minx = outs[i].x < minx ? outs[i].x : minx;
		miny = outs[i].y < miny ? outs[i].y : miny;
	}
	for (int i = 0; i < nouts; i++) {
		outs[i].x -= minx;
		outs[i].y -= miny;
	}
}

static struct {
	int index;
	double grab_x, grab_y; /* logical, from the monitor's corner */
} drag = {.index = -1};

static void draw_canvas(void) {
	struct theme *th = &U.th;
	double top = ui_take(CANVAS_H + 12);
	double cx = U.x, cw = U.w, ch = CANVAS_H;
	ui_fill(cx, top, cw, ch, th->surface);
	ui_frame(cx, top, cw, ch, th->border);
	if (!nouts) {
		ui_text_centred(F_TEXT, "blisswm didn't list any monitors", cx, top, cw, ch, th->muted);
		return;
	}
	/* Fit everything in, with room around it */
	double minx = 1e9, miny = 1e9, maxx = -1e9, maxy = -1e9;
	for (int i = 0; i < nouts; i++) {
		double w, h;
		logical_size(&outs[i], &w, &h);
		minx = fmin(minx, outs[i].x);
		miny = fmin(miny, outs[i].y);
		maxx = fmax(maxx, outs[i].x + w);
		maxy = fmax(maxy, outs[i].y + h);
	}
	double bw = maxx - minx, bh = maxy - miny;
	double k = fmin((cw - 80) / bw, (ch - 50) / bh);
	k = fmin(k, 0.12);
	double ox = cx + (cw - bw * k) / 2 - minx * k, oy = top + (ch - bh * k) / 2 - miny * k;

	for (int i = 0; i < nouts; i++) {
		struct disp *d = &outs[i];
		double w, h;
		logical_size(d, &w, &h);
		double rx = ox + d->x * k, ry = oy + d->y * k, rw = w * k, rh = h * k;
		unsigned id = ui_id(d->name, 20);
		bool dragging = ui_dragging(id, rx, ry, rw, rh);
		if (dragging && U.pressed) {
			selected = i;
			drag.index = i;
			drag.grab_x = (U.mx - rx) / k;
			drag.grab_y = (U.my - ry) / k;
		}
		if (dragging && drag.index == i && nouts > 1) {
			d->x = (int)((U.mx - ox) / k - drag.grab_x);
			d->y = (int)((U.my - oy) / k - drag.grab_y);
			if (U.released) {
				snap(d);
				normalise();
				drag.index = -1;
				edited = true;
			}
			rx = ox + d->x * k;
			ry = oy + d->y * k;
		} else if (dragging && U.released) {
			drag.index = -1;
		}
		bool sel = i == selected;
		ui_fill(rx, ry, rw, rh, sel ? th->bg : th->border);
		ui_frame(rx, ry, rw, rh, sel ? th->accent : th->muted);
		if (sel)
			ui_frame(rx + 1, ry + 1, rw - 2, rh - 2, th->accent);
		char label[8];
		snprintf(label, sizeof(label), "%d", i + 1);
		ui_text_centred(F_TITLE, label, rx, ry, rw, rh * 0.7, sel ? th->accent : th->text);
		ui_text_centred(F_SMALL, d->name, rx + 4, ry + rh * 0.45, rw - 8, rh * 0.5, th->muted);
	}
}

static void displays_draw(void) {
	struct theme *th = &U.th;
	/* blisswm changed under us (a reload, a monitor plugged in) */
	if (seen_generation != cfg_generation && !edited && drag.index < 0) {
		load_outputs();
		seen_generation = cfg_generation;
	}
	ui_title("Displays", "Drag the monitors to match your desk. Apply saves them as output "
		"blocks in your config.");

	/* Keep them? Counting down to going back */
	if (confirm.pending) {
		int left = (int)((confirm.deadline - (int64_t)now_ms()) / 1000);
		if ((int64_t)confirm.deadline <= (int64_t)now_ms()) {
			revert();
		} else {
			double y = ui_take(60);
			ui_fill(U.x, y, U.w, 50, th->surface);
			ui_fill(U.x, y, 3, 50, th->accent);
			char msg[96];
			snprintf(msg, sizeof(msg), "Keep these display settings? Going back in %d s", left + 1);
			ui_text(F_BOLD, msg, U.x + 16, y + 16, th->text, U.w - 260);
			if (ui_button(ui_id("keep", 0), U.x + U.w - 228, y + 9, 100, 32, "Keep", true))
				confirm.pending = false;
			if (ui_button(ui_id("revert", 0), U.x + U.w - 118, y + 9, 106, 32, "Go back", false))
				revert();
			settings_wake_in(250);
		}
	}

	draw_canvas();
	if (nouts) {
		struct disp *d = &outs[selected];
		ui_section(d->desc[0] ? d->desc : d->name);
		if (d->nmodes) {
			if (ui_combo("Resolution and refresh rate", NULL, d->titles_p, d->nmodes,
					&d->mode) == UI_SET)
				edited = true;
		} else {
			char t[40];
			mode_title(d->cur_mode, t, sizeof(t));
			ui_value_row("Resolution and refresh rate", t);
		}
		int si = 0;
		double best = 1e9;
		for (int i = 0; i < NSCALES; i++)
			if (fabs(atof(scales[i]) - d->scale) < best) {
				best = fabs(atof(scales[i]) - d->scale);
				si = i;
			}
		if (ui_combo("Scale", "Bigger text and windows on a sharp screen", scale_titles,
				NSCALES, &si) == UI_SET) {
			d->scale = atof(scales[si]);
			edited = true;
		}
		int ri = d->transform & 3;
		if (ui_combo("Rotation", NULL, rotations, 4, &ri) == UI_SET) {
			d->transform = ri;
			edited = true;
		}
		bool vrr = d->vrr;
		if (ui_toggle("Adaptive sync (FreeSync, G-Sync)", "Smoother games when the frame rate "
				"drops; the screen must support it", &vrr) == UI_SET) {
			d->vrr = vrr;
			edited = true;
		}
		bool any = false;
		for (int i = 0; i < nouts; i++)
			any |= changed(&outs[i]);
		double y = ui_take(56);
		if (any) {
			if (ui_button(ui_id("apply", 0), U.x + U.w - 120, y + 12, 120, 34, "Apply", true))
				apply();
			if (ui_button(ui_id("reset", 0), U.x + U.w - 250, y + 12, 120, 34, "Undo changes",
					false))
				load_outputs();
		} else {
			ui_text(F_SMALL, "Change something above, then Apply", U.x, y + 20, th->muted,
				U.w);
		}
	}

	ui_section("Brightness");
	if (!bright.known) {
		ui_note("Asking the monitor…");
	} else if (!bright.available) {
		ui_note("The monitor didn't answer: brightness needs ddcutil and DDC/CI turned on in "
			"its menu");
	} else {
		double v = bright.value / bright.max * 100;
		enum change ch = ui_slider("Monitor brightness", "Set on the monitor itself, over "
			"DDC/CI", &v, 0, 100, 1, "%.0f%%");
		if (ch != UI_SAME)
			bright.value = v / 100 * bright.max;
		if (ch == UI_SET) {
			char num[16];
			snprintf(num, sizeof(num), "%d", (int)(bright.value + 0.5));
			run((const char *const[]){"ddcutil", "setvcp", "10", num, NULL});
		}
	}

	ui_section("Night light");
	bool on = cfg_bool("nightlight", false);
	if (ui_toggle("Night light", "Warmer colours for the evening (Mod+F3)", &on) == UI_SET) {
		bliss("nightlight %s", on ? "on" : "off");
		config_refresh();
	}
	setting_slider("Warmth", "Lower is warmer", "general", "nightlight_temperature",
		"nightlight_temperature", 1000, 6500, 100, "%.0f K");
	ui_space(12);
}

static void displays_close(void) {
	/* Leaving the page doesn't leave a mode on that nobody confirmed */
	if (confirm.pending)
		revert();
}

const struct page displays_page = {
	.name = "Displays",
	.icon = "\xee\x8c\x8c", /* desktop_windows */
	.open = displays_open,
	.draw = displays_draw,
	.close = displays_close,
};
