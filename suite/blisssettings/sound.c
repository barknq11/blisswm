#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "settings.h"

/* Sound: which speakers or headphones and which microphone, their volume
 * and mute, and the alert sound. Through pactl, so PipeWire and PulseAudio
 * both work; it reads again every couple of seconds, so changes made
 * elsewhere show. */

#define MAX_DEVICES 16
#define REREAD_MS 2000
#define LIVE_MS 50

struct device {
	char name[160], title[160];
	int volume;
	bool muted;
};

struct kind {
	struct device dev[MAX_DEVICES];
	const char *titles[MAX_DEVICES];
	int n, current;
	/* A slider held down */
	bool dragging;
	double live;
	uint64_t sent_at;
};

static struct kind outs, ins;
static uint64_t read_at;
static bool have_pactl = true, have_mixer;

static void read_kind(struct kind *k, const char *list, const char *def_cmd, bool sources) {
	char cmd[96];
	snprintf(cmd, sizeof(cmd), "pactl %s 2>/dev/null", def_cmd);
	char *def = capture(cmd);
	if (def)
		def[strcspn(def, "\n")] = '\0';
	snprintf(cmd, sizeof(cmd), "pactl -f json list %s 2>/dev/null", list);
	char *text = capture(cmd);
	struct json *j = text ? json_parse(text) : NULL;
	free(text);
	if (!j)
		have_pactl = false;
	k->n = 0;
	k->current = -1;
	for (size_t i = 0; i < json_len(j) && k->n < MAX_DEVICES; i++) {
		struct json *d = json_at(j, i);
		const char *name = json_str(json_get(d, "name"), "");
		/* A sink's monitor isn't a microphone */
		if (sources && (strstr(name, ".monitor") ||
				json_str(json_get(d, "monitor_of_sink"), NULL)))
			continue;
		struct device *dev = &k->dev[k->n];
		snprintf(dev->name, sizeof(dev->name), "%s", name);
		const char *title = json_str(json_get(d, "description"), name);
		/* With the port in use: "Speakers · Family 17h HD Audio" */
		const char *port = json_str(json_get(d, "active_port"), NULL);
		struct json *ports = json_get(d, "ports");
		const char *pdesc = NULL;
		for (size_t p = 0; port && p < json_len(ports); p++)
			if (!strcmp(json_str(json_get(json_at(ports, p), "name"), ""), port))
				pdesc = json_str(json_get(json_at(ports, p), "description"), NULL);
		if (pdesc && !strstr(title, pdesc))
			snprintf(dev->title, sizeof(dev->title), "%s · %s", pdesc, title);
		else
			snprintf(dev->title, sizeof(dev->title), "%s", title);
		struct json *first = json_at(json_get(d, "volume"), 0);
		dev->volume = atoi(json_str(json_get(first, "value_percent"), "0"));
		dev->muted = json_bool(json_get(d, "mute"), false);
		k->titles[k->n] = dev->title;
		if (def && !strcmp(name, def))
			k->current = k->n;
		k->n++;
	}
	json_free(j);
	free(def);
}

static void reread(void) {
	read_at = now_ms();
	have_pactl = true;
	if (!outs.dragging)
		read_kind(&outs, "sinks", "get-default-sink", false);
	if (!ins.dragging)
		read_kind(&ins, "sources", "get-default-source", true);
}

static void sound_open(void) {
	have_mixer = access("/usr/bin/pavucontrol", X_OK) == 0 ||
		access("/usr/local/bin/pavucontrol", X_OK) == 0;
	reread();
}

static void set_volume(const char *what, const char *dev, int pct) {
	char arg[16];
	snprintf(arg, sizeof(arg), "%d%%", pct);
	run((const char *const[]){"pactl", what, dev, arg, NULL});
}

/* A device picker, its volume and mute */
static void device_rows(struct kind *k, const char *label, const char *none,
		const char *set_default, const char *set_volume_cmd, const char *set_mute) {
	if (!k->n) {
		ui_note(none);
		return;
	}
	int sel = k->current;
	if (ui_combo(label, NULL, k->titles, k->n, &sel) == UI_SET && sel >= 0) {
		run((const char *const[]){"pactl", set_default, k->dev[sel].name, NULL});
		k->current = sel;
		read_at = now_ms() - REREAD_MS + 300; /* look again in a moment */
	}
	if (k->current < 0)
		return;
	struct device *d = &k->dev[k->current];
	double v = k->dragging ? k->live : d->volume;
	enum change ch = ui_slider("Volume", NULL, &v, 0, 100, 1, "%.0f%%");
	if (ch == UI_LIVE) {
		k->dragging = true;
		k->live = v;
		/* The sound follows the slider, a few times a second */
		if (now_ms() - k->sent_at >= LIVE_MS) {
			k->sent_at = now_ms();
			set_volume(set_volume_cmd, d->name, (int)v);
		}
	} else if (ch == UI_SET) {
		k->dragging = false;
		d->volume = (int)v;
		set_volume(set_volume_cmd, d->name, (int)v);
	}
	bool muted = d->muted;
	if (ui_toggle("Mute", NULL, &muted) == UI_SET) {
		d->muted = muted;
		run((const char *const[]){"pactl", set_mute, d->name, muted ? "1" : "0", NULL});
	}
}

static void sound_draw(void) {
	if (now_ms() - read_at > REREAD_MS)
		reread();
	settings_wake_in(REREAD_MS + 100);
	ui_title("Sound", "Your speakers or headphones and your microphone.");
	if (!have_pactl) {
		ui_note("pactl isn't answering: is PipeWire (with pipewire-pulse) or PulseAudio "
			"running?");
		return;
	}
	ui_section("Output");
	device_rows(&outs, "Play sound through", "No speakers or headphones found",
		"set-default-sink", "set-sink-volume", "set-sink-mute");
	ui_section("Microphone");
	device_rows(&ins, "Record from", "No microphone found", "set-default-source",
		"set-source-volume", "set-source-mute");
	ui_section("More");
	if (have_mixer && ui_button_row("Each app's volume, and device profiles", "In "
			"pavucontrol; the bar's sound panel has the apps too", "Open mixer"))
		run((const char *const[]){"pavucontrol", NULL});
	ui_space(12);
}

const struct page sound_page = {
	.name = "Sound",
	.icon = "\xee\x81\x90", /* volume_up */
	.open = sound_open,
	.draw = sound_draw,
};
