#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "../common/json.h"
#include "bar.h"

/* The sound panel, from the volume icon: your speakers or headphones, your
 * microphone, and every app playing sound right now, each with a mute
 * button and a slider. Click on a slider or drag it, scroll over a row to
 * move it 5% at a time. Everything goes through pactl, so it works on
 * PipeWire and PulseAudio alike, and follows changes made elsewhere. */

#define WIDTH 340
#define PAD 14
#define SECTION 24  /* "Output", "Microphone", "Apps" */
#define ROW 44      /* a name line and a slider */
#define MUTE_W 30
#define PCT_W 44
#define MAX_APPS 8

enum kind { ROW_OUTPUT, ROW_MIC, ROW_APP };

struct row {
	enum kind kind;
	int index; /* sink input, for apps */
	char name[128];
	int volume; /* percent */
	bool muted, present;
	int y; /* top, as drawn */
};

static struct {
	struct row output, mic;
	struct row apps[MAX_APPS];
	int napps;
	int room; /* app rows the panel was sized for */
	int hover_row, hover_part; /* part: 0 mute, 1 slider */
	int drag_row;          /* a slider held down, or -1 */
	uint64_t last_apply;   /* ms: dragging sends at most every DRAG_MS */
} sp = {.hover_row = -1, .drag_row = -1};

#define DRAG_MS 40

/* ---- reading pactl ---- */

static struct json *pactl_json(const char *args) {
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "pactl -f json %s 2>/dev/null", args);
	FILE *f = popen(cmd, "r");
	if (!f)
		return NULL;
	size_t cap = 65536, len = 0;
	char *buf = malloc(cap);
	size_t n;
	while (buf && (n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
		len += n;
		if (len + 1 >= cap) {
			char *grown = realloc(buf, cap *= 2);
			if (!grown) {
				free(buf);
				buf = NULL;
			}
			buf = grown;
		}
	}
	pclose(f);
	if (!buf)
		return NULL;
	buf[len] = '\0';
	struct json *j = json_parse(buf);
	free(buf);
	return j;
}

static void default_name(const char *what, char *out, size_t len) {
	char cmd[64];
	snprintf(cmd, sizeof(cmd), "pactl %s 2>/dev/null", what);
	FILE *f = popen(cmd, "r");
	out[0] = '\0';
	if (f) {
		if (fgets(out, len, f))
			out[strcspn(out, "\n")] = '\0';
		pclose(f);
	}
}

/* The first channel's "60%" */
static int volume_of(struct json *item) {
	struct json *vol = json_get(item, "volume");
	struct json *first = json_at(vol, 0);
	const char *pct = json_str(json_get(first, "value_percent"), "0%");
	return atoi(pct);
}

static void read_device(const char *list, const char *def_cmd, struct row *r) {
	char def[256];
	default_name(def_cmd, def, sizeof(def));
	struct json *j = pactl_json(list);
	r->present = false;
	for (size_t i = 0; i < json_len(j); i++) {
		struct json *d = json_at(j, i);
		if (strcmp(json_str(json_get(d, "name"), ""), def))
			continue;
		r->present = true;
		r->volume = volume_of(d);
		r->muted = json_bool(json_get(d, "mute"), false);
		/* "Headphones", "Rear Microphone": the port in use says it best */
		const char *name = json_str(json_get(d, "description"), def);
		const char *port = json_str(json_get(d, "active_port"), NULL);
		struct json *ports = json_get(d, "ports");
		for (size_t k = 0; port && k < json_len(ports); k++)
			if (!strcmp(json_str(json_get(json_at(ports, k), "name"), ""), port))
				name = json_str(json_get(json_at(ports, k), "description"), name);
		snprintf(r->name, sizeof(r->name), "%s", name);
	}
	json_free(j);
}

static void read_apps(void) {
	struct json *j = pactl_json("list sink-inputs");
	sp.napps = 0;
	for (size_t i = 0; i < json_len(j) && sp.napps < MAX_APPS; i++) {
		struct json *s = json_at(j, i);
		struct json *props = json_get(s, "properties");
		const char *name = json_str(json_get(props, "application.name"), NULL);
		if (!name)
			name = json_str(json_get(props, "media.name"), "Unknown");
		struct row *r = &sp.apps[sp.napps++];
		*r = (struct row){.kind = ROW_APP, .present = true,
			.index = (int)json_num(json_get(s, "index"), -1),
			.volume = volume_of(s), .muted = json_bool(json_get(s, "mute"), false)};
		snprintf(r->name, sizeof(r->name), "%s", name);
	}
	json_free(j);
}

static void reload(void) {
	sp.output.kind = ROW_OUTPUT;
	sp.mic.kind = ROW_MIC;
	read_device("list sinks", "get-default-sink", &sp.output);
	read_device("list sources", "get-default-source", &sp.mic);
	read_apps();
}

/* An app's stream, by its name ("Spotify"), for scrolling over the song;
 * -1 if it isn't playing sound */
int sound_stream_of(const char *name) {
	struct json *j = pactl_json("list sink-inputs");
	int found = -1;
	for (size_t i = 0; i < json_len(j) && found < 0; i++) {
		struct json *s = json_at(j, i);
		struct json *props = json_get(s, "properties");
		const char *app = json_str(json_get(props, "application.name"), "");
		const char *bin = json_str(json_get(props, "application.process.binary"), "");
		if (!strcasecmp(app, name) || !strcasecmp(bin, name))
			found = (int)json_num(json_get(s, "index"), -1);
	}
	json_free(j);
	return found;
}

/* Something changed in the sound server (audio.c hears it) */
void sound_changed(void) {
	/* Not mid-drag: our own changes coming back would make it jump */
	if (panel_open_id() != PANEL_SOUND || sp.drag_row >= 0)
		return;
	reload();
	panel_redraw();
}

/* ---- acting ---- */

static void apply_volume(struct row *r, int pct) {
	pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
	r->volume = pct;
	char arg[16], idx[16];
	snprintf(arg, sizeof(arg), "%d%%", pct);
	if (r->kind == ROW_OUTPUT) {
		audio_set_volume(pct); /* the bar and the OSD know too */
		r->muted = false;
	} else if (r->kind == ROW_MIC) {
		spawn((const char *const[]){"pactl", "set-source-volume", "@DEFAULT_SOURCE@", arg, NULL});
	} else {
		snprintf(idx, sizeof(idx), "%d", r->index);
		spawn((const char *const[]){"pactl", "set-sink-input-volume", idx, arg, NULL});
	}
}

static void toggle_mute(struct row *r) {
	char idx[16];
	r->muted = !r->muted;
	if (r->kind == ROW_OUTPUT) {
		audio_toggle_mute(); /* the bar's icon flips with it */
	} else if (r->kind == ROW_MIC) {
		spawn((const char *const[]){"pactl", "set-source-mute", "@DEFAULT_SOURCE@", "toggle", NULL});
	} else {
		snprintf(idx, sizeof(idx), "%d", r->index);
		spawn((const char *const[]){"pactl", "set-sink-input-mute", idx, "toggle", NULL});
	}
}

/* ---- layout and drawing ---- */

#define ICON_SPEAKER "\xee\x81\x90"     /* volume_up */
#define ICON_SPEAKER_OFF "\xee\x81\x8f" /* volume_off */
#define ICON_MIC "\xee\x80\xa9"
#define ICON_MIC_OFF "\xee\x80\xab"
#define ICON_APP "\xee\x90\x85"          /* music_note */

/* Rows in order: output, mic, then apps; NULL past the end */
static struct row *row_at_index(int i) {
	if (i == 0)
		return &sp.output;
	if (i == 1)
		return &sp.mic;
	i -= 2;
	return i < sp.napps && i < sp.room ? &sp.apps[i] : NULL;
}

static void sound_open(void) {
	reload();
	sp.room = sp.napps > 0 ? sp.napps : 1;
	sp.hover_row = -1;
}

static void sound_size(int *width, int *height) {
	*width = WIDTH;
	*height = PAD + 3 * SECTION + 2 * ROW + sp.room * ROW + PAD / 2;
}

static int slider_x(void) { return PAD + MUTE_W; }
static int slider_w(void) { return WIDTH - PAD - MUTE_W - PCT_W - PAD; }

static void draw_row(cairo_t *cr, struct row *r, int y, int i, const char *icon,
		const char *icon_off) {
	struct theme *th = &bar.theme;
	r->y = y;
	bool lit_mute = sp.hover_row == i && sp.hover_part == 0;
	bool lit_slider = sp.hover_row == i && sp.hover_part == 1;
	/* The name over the slider */
	panel_text(cr, PF_SMALL, r->name, slider_x(), y + 2, r->muted ? th->muted : th->text,
		slider_w() + PCT_W, 1, false);
	int sy = y + 26;
	/* Mute button */
	if (lit_mute)
		panel_fill(cr, PAD - 4, sy - 11, MUTE_W - 2, 22, th->surface);
	panel_text_centred(cr, PF_ICON, r->muted ? icon_off : icon, PAD - 4, sy - 11, MUTE_W - 2, 22,
		r->muted ? th->urgent : th->accent);
	/* Slider: a track, the level in the accent, a square knob */
	int x = slider_x(), w = slider_w();
	double frac = r->volume / 100.0;
	if (frac > 1)
		frac = 1;
	panel_fill(cr, x, sy - 2, w, 4, th->surface);
	panel_fill(cr, x, sy - 2, w * frac, 4, r->muted ? th->muted : th->accent);
	int knob = lit_slider ? 12 : 10;
	panel_fill(cr, x + w * frac - knob / 2.0, sy - knob / 2.0, knob, knob,
		r->muted ? th->muted : th->accent);
	char pct[16];
	snprintf(pct, sizeof(pct), "%d%%", r->volume);
	int tw, thh;
	panel_text_size(cr, PF_SMALL, pct, 0, 0, false, &tw, &thh);
	panel_text(cr, PF_SMALL, pct, WIDTH - PAD - tw, sy - thh / 2.0, th->muted, 0, 0, false);
}

static void section(cairo_t *cr, const char *title, int y) {
	panel_text(cr, PF_BOLD, title, PAD, y + 4, bar.theme.text, 0, 0, false);
}

static void sound_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	int y = PAD;
	section(cr, "Output", y);
	y += SECTION;
	if (sp.output.present)
		draw_row(cr, &sp.output, y, 0, ICON_SPEAKER, ICON_SPEAKER_OFF);
	else
		panel_text(cr, PF_SMALL, "No output device", slider_x(), y + 12, th->muted, 0, 0, false);
	y += ROW;
	section(cr, "Microphone", y);
	y += SECTION;
	if (sp.mic.present)
		draw_row(cr, &sp.mic, y, 1, ICON_MIC, ICON_MIC_OFF);
	else
		panel_text(cr, PF_SMALL, "No microphone", slider_x(), y + 12, th->muted, 0, 0, false);
	y += ROW;
	section(cr, "Apps", y);
	y += SECTION;
	if (!sp.napps)
		panel_text(cr, PF_SMALL, "Nothing is playing sound", slider_x(), y + 12, th->muted,
			0, 0, false);
	for (int i = 0; i < sp.napps && i < sp.room; i++, y += ROW)
		draw_row(cr, &sp.apps[i], y, i + 2, ICON_APP, ICON_SPEAKER_OFF);
}

/* Which row and part is at x, y: part 0 the mute button, 1 the slider */
static int hit(double x, double y, int *part) {
	for (int i = 0;; i++) {
		struct row *r = row_at_index(i);
		if (i >= 2 && !r)
			return -1;
		if (!r || !r->present)
			continue;
		if (y < r->y || y >= r->y + ROW)
			continue;
		*part = x < slider_x() - 2 ? 0 : 1;
		return i;
	}
}

static bool sound_motion(double x, double y) {
	int part = 0, row = x < 0 ? -1 : hit(x, y, &part);
	if (row == sp.hover_row && part == sp.hover_part)
		return false;
	sp.hover_row = row;
	sp.hover_part = part;
	return true;
}

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int level_at(double x) {
	double frac = (x - slider_x()) / slider_w();
	frac = frac < 0 ? 0 : frac > 1 ? 1 : frac;
	return (int)(frac * 100 + 0.5);
}

/* Held down on a slider: it follows the pointer, the sound with it */
static void sound_down(double x, double y, uint32_t button) {
	int part, i = hit(x, y, &part);
	if (i < 0 || part != 1 || button != 0x110)
		return;
	sp.drag_row = i;
	sp.last_apply = now_ms();
	apply_volume(row_at_index(i), level_at(x));
}

static void sound_drag(double x, double y) {
	struct row *r = sp.drag_row >= 0 ? row_at_index(sp.drag_row) : NULL;
	if (!r)
		return;
	int level = level_at(x);
	if (level == r->volume)
		return;
	/* Draw every move; tell the sound server a few times a second */
	if (now_ms() - sp.last_apply >= DRAG_MS) {
		sp.last_apply = now_ms();
		apply_volume(r, level);
	} else {
		r->volume = level;
	}
}

static void sound_press(double x, double y, uint32_t button) {
	/* The end of a drag: where it was let go is where it stays */
	if (sp.drag_row >= 0) {
		struct row *r = row_at_index(sp.drag_row);
		sp.drag_row = -1;
		if (r)
			apply_volume(r, level_at(x));
		return;
	}
	int part, i = hit(x, y, &part);
	struct row *r = i >= 0 ? row_at_index(i) : NULL;
	if (!r)
		return;
	if (part == 0 || button == 0x112) {
		toggle_mute(r);
		return;
	}
	double frac = (x - slider_x()) / slider_w();
	frac = frac < 0 ? 0 : frac > 1 ? 1 : frac;
	apply_volume(r, (int)(frac * 100 + 0.5));
}

/* The wheel over a row: 5% a notch, up is louder */
static void sound_scroll(int steps) {
	struct row *r = sp.hover_row >= 0 ? row_at_index(sp.hover_row) : NULL;
	if (r)
		apply_volume(r, r->volume - 5 * steps);
}

const struct panel_kind sound_panel = {
	.open = sound_open,
	.size = sound_size,
	.draw = sound_draw,
	.motion = sound_motion,
	.press = sound_press,
	.scroll = sound_scroll,
	.down = sound_down,
	.drag = sound_drag,
};
