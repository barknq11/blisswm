#ifndef BLISS_SHM_H
#define BLISS_SHM_H

#include <cairo.h>
#include <stdbool.h>
#include <stddef.h>
#include <wayland-client.h>

/* Shared-memory buffers to draw into with cairo, double-buffered: one can be
 * on screen while the other is drawn */

struct buffer {
	struct wl_buffer *wl_buffer;
	void *data;
	size_t size;
	int width, height; /* pixels */
	cairo_surface_t *cairo;
	bool busy; /* the compositor still has it */
};

bool buffer_create(struct buffer *b, struct wl_shm *shm, int width, int height);
void buffer_destroy(struct buffer *b);
/* A free buffer of this size from the pair, (re)made as needed, or NULL
 * while both are on screen */
struct buffer *buffer_pick(struct wl_shm *shm, struct buffer buffers[2], int width, int height);

#endif
