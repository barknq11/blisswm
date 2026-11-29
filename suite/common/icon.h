#ifndef BLISS_ICON_H
#define BLISS_ICON_H

#include <cairo.h>
#include <stdbool.h>
#include <stdint.h>

/* A named icon from the app's path or the user's icon theme, as size x size */
cairo_surface_t *icon_load_name(const char *name, const char *theme_path, int size);
/* Raw ARGB32 in network byte order (StatusNotifierItem pixmaps) */
cairo_surface_t *icon_load_pixmap(int width, int height, const uint8_t *argb, int size);
/* RGB or RGBA rows (freedesktop notifications' image-data) */
cairo_surface_t *icon_load_rgba(int width, int height, int rowstride, bool alpha,
	const uint8_t *data, int size);

#endif
