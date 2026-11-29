#ifndef BLISS_THEME_H
#define BLISS_THEME_H

#include <cairo.h>

struct color {
	double r, g, b;
};

/* The seven colour roles every blisswm theme has */
struct theme {
	struct color bg, surface, border, accent, text, muted, urgent;
};

/* blisswm's current theme, or Everforest (the default) if it can't say */
void theme_load(struct theme *out);
void theme_set_color(cairo_t *cr, struct color c);

#endif
