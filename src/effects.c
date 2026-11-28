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
}

void effects_toplevel_update(struct bliss_toplevel *t) {
	if (!t->blur)
		return;
	int bw = toplevel_border(t);
	/* Fullscreen games and videos are opaque; skip it so nothing stands in
	 * the way of direct scanout */
	bool on = config.blur && !t->fullscreen && !t->unmanaged;
	wlr_scene_node_set_enabled(&t->blur->node, on);
	if (!on)
		return;
	wlr_scene_node_set_position(&t->blur->node, bw, bw);
	wlr_scene_blur_set_size(t->blur, t->geom.width - 2 * bw, t->geom.height - 2 * bw);
}

void effects_layer_create(struct bliss_layer *l) {
	l->blur = wlr_scene_blur_create(l->scene->tree, 0, 0);
	wlr_scene_blur_set_should_only_blur_bottom_layer(l->blur, true);
	wlr_scene_node_lower_to_bottom(&l->blur->node);
	wlr_scene_node_set_enabled(&l->blur->node, false);
}

void effects_layer_update(struct bliss_layer *l) {
	if (!l->blur)
		return;
	bool on = config.blur && layer_blurs(l);
	wlr_scene_node_set_enabled(&l->blur->node, on);
	if (on)
		wlr_scene_blur_set_size(l->blur, l->surface->surface->current.width,
			l->surface->surface->current.height);
	else if (l->mapped)
		/* Wallpapers and desktop widgets are part of the blurred layer */
		effects_background_changed(l->output);
}
