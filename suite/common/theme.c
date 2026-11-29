#include <stdio.h>

#include "ipc.h"
#include "theme.h"

static const struct theme everforest = {
	.bg = {0x2d / 255.0, 0x35 / 255.0, 0x3b / 255.0},
	.surface = {0x34 / 255.0, 0x3f / 255.0, 0x44 / 255.0},
	.border = {0x47 / 255.0, 0x52 / 255.0, 0x58 / 255.0},
	.accent = {0xa7 / 255.0, 0xc0 / 255.0, 0x80 / 255.0},
	.text = {0xd3 / 255.0, 0xc6 / 255.0, 0xaa / 255.0},
	.muted = {0x85 / 255.0, 0x92 / 255.0, 0x89 / 255.0},
	.urgent = {0xe6 / 255.0, 0x7e / 255.0, 0x80 / 255.0},
};

static void parse(struct json *theme, const char *key, struct color *c) {
	const char *hex = json_str(json_get(theme, key), NULL);
	unsigned int r, g, b;
	if (hex && sscanf(hex, "#%02x%02x%02x", &r, &g, &b) == 3)
		*c = (struct color){r / 255.0, g / 255.0, b / 255.0};
}

void theme_load(struct theme *out) {
	*out = everforest;
	struct json *reply = bliss_request("get theme");
	struct json *t = json_get(reply, "result");
	parse(t, "bg", &out->bg);
	parse(t, "surface", &out->surface);
	parse(t, "border", &out->border);
	parse(t, "accent", &out->accent);
	parse(t, "text", &out->text);
	parse(t, "muted", &out->muted);
	parse(t, "urgent", &out->urgent);
	json_free(reply);
}

void theme_set_color(cairo_t *cr, struct color c) {
	cairo_set_source_rgb(cr, c.r, c.g, c.b);
}
