#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>

#include "settings.h"

/* Rows bound to one line of the config */

/* A slider being dragged keeps its own value until it's let go */
static struct {
	char key[64];
	double value;
} live;

bool setting_save(const char *block, const char *key, const char *value) {
	bool ok = bliss("config set %s %s %s", block, key, value);
	config_refresh();
	return ok;
}

enum change setting_toggle(const char *label, const char *desc, const char *block,
		const char *key, const char *cfg_key) {
	bool v = cfg_bool(cfg_key, false);
	enum change ch = ui_toggle(label, desc, &v);
	if (ch == UI_SET)
		setting_save(block, key, v ? "on" : "off");
	return ch;
}

enum change setting_slider(const char *label, const char *desc, const char *block,
		const char *key, const char *cfg_key, double min, double max, double step,
		const char *fmt) {
	bool mine = !strcmp(live.key, cfg_key);
	double v = mine ? live.value : cfg_num(cfg_key, min);
	enum change ch = ui_slider(label, desc, &v, min, max, step, fmt);
	if (ch == UI_LIVE) {
		snprintf(live.key, sizeof(live.key), "%s", cfg_key);
		live.value = v;
	} else if (ch == UI_SET) {
		live.key[0] = '\0';
		char value[32];
		/* Whole numbers for whole steps */
		if (step >= 1)
			snprintf(value, sizeof(value), "%d", (int)(v + 0.5));
		else
			snprintf(value, sizeof(value), "%.2f", v);
		setting_save(block, key, value);
	}
	return ch;
}

enum change setting_choice(const char *label, const char *desc, const char *block,
		const char *key, const char *cfg_key, const char *const *values,
		const char *const *titles, int n) {
	const char *cur = cfg_str(cfg_key, "");
	int sel = -1;
	for (int i = 0; i < n; i++)
		if (!strcmp(values[i], cur))
			sel = i;
	enum change ch = ui_combo(label, desc, titles, n, &sel);
	if (ch == UI_SET && sel >= 0)
		setting_save(block, key, values[sel]);
	return ch;
}
