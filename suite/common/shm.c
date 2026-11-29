#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>

#include "shm.h"

static void buffer_release(void *data, struct wl_buffer *wl_buffer) {
	struct buffer *b = data;
	b->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

void buffer_destroy(struct buffer *b) {
	if (b->cairo)
		cairo_surface_destroy(b->cairo);
	if (b->wl_buffer)
		wl_buffer_destroy(b->wl_buffer);
	if (b->data)
		munmap(b->data, b->size);
	*b = (struct buffer){0};
}

bool buffer_create(struct buffer *b, struct wl_shm *shm, int width, int height) {
	int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
	size_t size = (size_t)stride * height;
	int fd = memfd_create("bliss-buffer", MFD_CLOEXEC);
	if (fd < 0)
		return false;
	if (ftruncate(fd, size) < 0) {
		close(fd);
		return false;
	}
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return false;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	b->wl_buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
		WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_buffer_add_listener(b->wl_buffer, &buffer_listener, b);
	b->data = data;
	b->size = size;
	b->width = width;
	b->height = height;
	b->cairo = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32,
		width, height, stride);
	return true;
}

struct buffer *buffer_pick(struct wl_shm *shm, struct buffer buffers[2], int width, int height) {
	for (int i = 0; i < 2; i++) {
		struct buffer *b = &buffers[i];
		if (b->busy)
			continue;
		if (b->width != width || b->height != height) {
			buffer_destroy(b);
			if (!buffer_create(b, shm, width, height))
				return NULL;
		}
		return b;
	}
	return NULL;
}
