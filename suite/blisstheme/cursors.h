#ifndef BLISSTHEME_CURSORS_H
#define BLISSTHEME_CURSORS_H

#include <cairo.h>
#include <stdbool.h>

#define CURSOR_SHAPES 4 /* arrow, hand, text, busy */

struct cursor_theme {
	char *name, *title, *dir;
	cairo_surface_t *shapes[CURSOR_SHAPES]; /* NULL where the theme has none */
	bool loaded;
};

int cursors_load(void);
int cursors_count(void);
struct cursor_theme *cursors_get(int i);
void cursors_preview(struct cursor_theme *t, int size);
void cursors_apply_apps(const char *name, int size);
void cursors_free(void);

#endif
