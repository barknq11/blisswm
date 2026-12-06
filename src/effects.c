#include <wlr/types/wlr_layer_shell_v1.h>

#include "blisswm.h"

/* Blur, through SceneFX.
 *
 * Each output has one optimized blur node in LAYER_BLUR: SceneFX renders
 * everything below it (wallpaper, desktop-level layer surfaces) blurred once
 * and caches it. Windows and bars get a blur node behind their surface that
 * only shows that cached layer, so a transparent terminal costs a texture
 * copy per frame, not a fresh blur. Opaque windows simply cover theirs. */

static bool layer_blurs(struct bliss_layer *l) {
	/* Background and bottom layers are what gets blurred, not blurred over */
	enum zwlr_layer_shell_v1_layer layer = l->surface->current.layer;
	return layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP ||
		layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
}

void effects_apply(void) {
	struct blur_data data = blur_data_get_default();
	wlr_scene_set_blur_data(server.scene, config.blur_passes, config.blur_radius,
		data.noise, data.brightness, data.contrast, data.saturation);

	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link) {
		wlr_scene_node_set_enabled(&o->blur->node, config.blur);
		wlr_scene_optimized_blur_mark_dirty(o->blur);
		struct bliss_layer *l;
		wl_list_for_each(l, &o->layers, link)
			effects_layer_update(l);
	}
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		effects_toplevel_update(t);
}

void effects_output_create(struct bliss_output *o) {
	o->blur = wlr_scene_optimized_blur_create(server.layers[LAYER_BLUR], 0, 0);
	wlr_scene_node_set_enabled(&o->blur->node, config.blur);
}

void effects_output_update(struct bliss_output *o) {
	wlr_scene_node_set_position(&o->blur->node, o->box.x, o->box.y);
	wlr_scene_optimized_blur_set_size(o->blur, o->box.width, o->box.height);
}

/* What's under the windows changed (wallpaper, background colour) */
void effects_background_changed(struct bliss_output *o) {
	if (o && config.blur)
		wlr_scene_optimized_blur_mark_dirty(o->blur);
}

void effects_toplevel_create(struct bliss_toplevel *t) {
	t->blur = wlr_scene_blur_create(t->scene, 0, 0);
	wlr_scene_blur_set_should_only_blur_bottom_layer(t->blur, true);
	wlr_scene_node_set_enabled(&t->blur->node, false);

	/* Under the borders and everything else in the window */
	float none[4] = {0};
	t->shadow = wlr_scene_shadow_create(t->scene, 0, 0, 0, config.shadow_blur, none);
	wlr_scene_node_lower_to_bottom(&t->shadow->node);
	wlr_scene_node_set_enabled(&t->shadow->node, false);
}

/* A soft shadow, a little lower than the window, as if lit from above.
 * It's clipped to outside the window, so nothing is drawn under it. */
#define SHADOW_DROP 3

static void shadow_update(struct bliss_toplevel *t) {
	bool on = config.shadows && config.shadow_blur > 0 && !t->fullscreen && !t->unmanaged;
	wlr_scene_node_set_enabled(&t->shadow->node, on);
	if (!on)
		return;
	int s = config.shadow_blur;
	struct wlr_box w = t->shown;
	wlr_scene_shadow_set_blur_sigma(t->shadow, s);
	wlr_scene_shadow_set_size(t->shadow, w.width + 2 * s, w.height + 2 * s);
	wlr_scene_node_set_position(&t->shadow->node, -s, -s + SHADOW_DROP);
	wlr_scene_shadow_set_clipped_region(t->shadow, (struct clipped_region){
		.area = {s, s - SHADOW_DROP, w.width, w.height},
		.corners = corner_radii_none(),
	});
	float c[4];
	for (int i = 0; i < 3; i++)
		c[i] = config.shadow_color[i] * config.shadow_color[3] * t->alpha;
	c[3] = config.shadow_color[3] * t->alpha;
	wlr_scene_shadow_set_color(t->shadow, c);
}

void effects_toplevel_update(struct bliss_toplevel *t) {
	if (!t->blur)
		return;
	shadow_update(t);
	int bw = toplevel_border(t);
	/* Fullscreen games and videos are opaque; skip it so nothing stands in
	 * the way of direct scanout */
	bool on = config.blur && !t->fullscreen && !t->unmanaged;
	wlr_scene_node_set_enabled(&t->blur->node, on);
	if (!on)
		return;
	wlr_scene_node_set_position(&t->blur->node, bw, bw);
	int w = t->shown.width - 2 * bw, h = t->shown.height - 2 * bw;
	wlr_scene_blur_set_size(t->blur, w > 0 ? w : 0, h > 0 ? h : 0);
}

void effects_layer_create(struct bliss_layer *l) {
	l->blur = wlr_scene_blur_create(l->scene->tree, 0, 0);
	wlr_scene_blur_set_should_only_blur_bottom_layer(l->blur, true);
	wlr_scene_node_lower_to_bottom(&l->blur->node);
	wlr_scene_node_set_enabled(&l->blur->node, false);
}

static void find_main_buffer(struct wlr_scene_buffer *buffer, int sx, int sy, void *data) {
	struct bliss_layer *l = data;
	struct wlr_scene_surface *s = wlr_scene_surface_try_from_buffer(buffer);
	if (s && s->surface == l->surface->surface)
		wlr_scene_blur_set_transparency_mask_source(l->blur, buffer);
}

void effects_layer_update(struct bliss_layer *l) {
	if (!l->blur)
		return;
	bool on = config.blur && layer_blurs(l);
	wlr_scene_node_set_enabled(&l->blur->node, on);
	if (on) {
		wlr_scene_blur_set_size(l->blur, l->surface->surface->current.width,
			l->surface->surface->current.height);
		/* Blur only where it draws: a notification stack's gaps, or a
		 * launcher's transparent corners, show what's really behind */
		if (!wlr_scene_blur_get_transparency_mask_source(l->blur))
			wlr_scene_node_for_each_buffer(&l->scene->tree->node, find_main_buffer, l);
	}
	else if (l->mapped)
		/* Wallpapers and desktop widgets are part of the blurred layer */
		effects_background_changed(l->output);
}
