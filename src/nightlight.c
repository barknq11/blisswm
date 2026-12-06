/*
 * Night light: `nightlight` (or a bind) warms the screen to
 * nightlight_temperature (4000K by default) through each monitor's gamma
 * ramp, and the same command turns it back off. The bar shows a brief note;
 * nothing stays on screen.
 */
#include <math.h>
#include <stdlib.h>
#include <wlr/render/color.h>
#include <wlr/util/log.h>

#include "blisswm.h"

static bool on;

bool nightlight_on(void) {
	return on;
}

/* The warm ramp, built at the size a monitor wants (the DRM backend takes
 * only a ramp as long as the card's), and kept for the next frame */
static struct wlr_color_transform *transform;
static size_t transform_size;
static int transform_kelvin;

static void build(size_t n);

struct wlr_color_transform *nightlight_transform(size_t n) {
	if (!on)
		return NULL;
	if (n == 0)
		n = 256;
	if (!transform || transform_size != n || transform_kelvin != config.nightlight_temperature)
		build(n);
	return transform;
}

/* The colour of a black body at `kelvin`, as multipliers for red, green and
 * blue (Tanner Helland's fit, good from 1000K to 40000K) */
static void whitepoint(int kelvin, double rgb[3]) {
	double t = kelvin / 100.0;
	double r, g, b;
	if (t <= 66) {
		r = 255;
		g = 99.4708025861 * log(t) - 161.1195681661;
		b = t <= 19 ? 0 : 138.5177312231 * log(t - 10) - 305.0447927307;
	} else {
		r = 329.698727446 * pow(t - 60, -0.1332047592);
		g = 288.1221695283 * pow(t - 60, -0.0755148492);
		b = 255;
	}
	double c[3] = {r, g, b};
	for (int i = 0; i < 3; i++)
		rgb[i] = c[i] < 0 ? 0 : c[i] > 255 ? 1 : c[i] / 255;
}

static void build(size_t n) {
	if (transform)
		wlr_color_transform_unref(transform);
	transform = NULL;
	uint16_t *lut = malloc(3 * n * sizeof(*lut));
	if (!lut)
		return;
	double rgb[3];
	whitepoint(config.nightlight_temperature, rgb);
	for (int c = 0; c < 3; c++)
		for (size_t i = 0; i < n; i++)
			lut[c * n + i] = (uint16_t)(65535.0 * i / (n - 1) * rgb[c] + 0.5);
	transform = wlr_color_transform_init_lut_3x1d(n, lut, lut + n, lut + 2 * n);
	free(lut);
	transform_size = n;
	transform_kelvin = config.nightlight_temperature;
	if (!transform)
		wlr_log(WLR_ERROR, "couldn't make the night light colour transform");
}

/* Every monitor takes the warm ramp, or drops it, on its next frame */
void nightlight_refresh(void) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link) {
		o->gamma_dirty = true;
		wlr_output_schedule_frame(o->wlr_output);
	}
}

void nightlight_set(bool enable) {
	if (on == enable)
		return;
	on = enable;
	nightlight_refresh();
	ipc_event_nightlight();
}

void nightlight_finish(void) {
	if (transform)
		wlr_color_transform_unref(transform);
	transform = NULL;
}
