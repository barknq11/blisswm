#include <stdlib.h>
#include <time.h>
#include <wlr/backend/wayland.h>
#include <wlr/util/log.h>

#include "blisswm.h"

static void output_update_geometry(struct bliss_output *o) {
	wlr_output_layout_get_box(server.output_layout, o->wlr_output, &o->box);
	/* Bars carve their space back out of usable */
	o->usable = o->box;
	wlr_scene_node_set_position(&o->background->node, o->box.x, o->box.y);
	wlr_scene_rect_set_size(o->background, o->box.width, o->box.height);
	wlr_scene_node_set_position(&o->lock_bg->node, o->box.x, o->box.y);
	wlr_scene_rect_set_size(o->lock_bg, o->box.width, o->box.height);
	effects_output_update(o);
	arrange_layers(o);
	arrange(o);
}

static void output_frame(struct wl_listener *listener, void *data) {
	struct bliss_output *o = wl_container_of(listener, o, frame);

	/* Step animations to this frame's time */
	anim_tick();
	overview_tick();

	/* The scene only renders when something is damaged, so an idle desktop
	 * costs nothing here */
	if (!output_wants_tearing(o)) {
		wlr_scene_output_commit(o->scene_output, NULL);
	} else if (wlr_scene_output_needs_frame(o->scene_output)) {
		/* A fullscreen game asked to flip immediately instead of waiting
		 * for vblank; fall back quietly if the driver can't */
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		if (wlr_scene_output_build_state(o->scene_output, &state, NULL)) {
			state.tearing_page_flip = true;
			if (!wlr_output_test_state(o->wlr_output, &state))
				state.tearing_page_flip = false;
			wlr_output_commit_state(o->wlr_output, &state);
		}
		wlr_output_state_finish(&state);
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(o->scene_output, &now);
	/* Keep frames coming until everything has arrived, then stop */
	if (anim_running())
		wlr_output_schedule_frame(o->wlr_output);
}

static void output_request_state(struct wl_listener *listener, void *data) {
	/* The nested backends ask for this when the host window is resized */
	struct bliss_output *o = wl_container_of(listener, o, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(o->wlr_output, event->state);
	output_update_geometry(o);
}

static void output_destroy(struct wl_listener *listener, void *data) {
	struct bliss_output *o = wl_container_of(listener, o, destroy);

	layers_destroy_output(o);
	dwindle_output_destroy(o);
	overview_output_gone(o);
	wl_list_remove(&o->frame.link);
	wl_list_remove(&o->request_state.link);
	wl_list_remove(&o->destroy.link);
	wl_list_remove(&o->link);
	wlr_scene_node_destroy(&o->background->node);
	wlr_scene_node_destroy(&o->lock_bg->node);
	wlr_scene_node_destroy(&o->blur->node);

	/* Hand orphaned windows to whatever output is left */
	struct bliss_output *fallback = wl_list_empty(&server.outputs) ? NULL :
		wl_container_of(server.outputs.next, fallback, link);
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (t->output == o) {
			t->output = fallback;
			if (fallback)
				t->workspace = fallback->workspace;
		}
	}
	free(o);

	/* Nested, our last window was closed: nothing left to show, so quit
	 * instead of lingering invisibly (and holding up the host's logout) */
	if (server.nested && !fallback) {
		wl_display_terminate(server.display);
		return;
	}
	arrange_all();
	focus(focus_top(output_focused()));
}

/* The preferred mode is often 60Hz even on faster panels, so take the
 * highest refresh rate available at the preferred resolution */
static struct wlr_output_mode *best_mode(struct wlr_output *wlr_output) {
	struct wlr_output_mode *preferred = wlr_output_preferred_mode(wlr_output);
	if (!preferred)
		return NULL;
	struct wlr_output_mode *mode, *best = preferred;
	wl_list_for_each(mode, &wlr_output->modes, link) {
		if (mode->width == preferred->width && mode->height == preferred->height &&
				mode->refresh > best->refresh)
			best = mode;
	}
	return best;
}

void output_new(struct wl_listener *listener, void *data) {
	struct wlr_output *wlr_output = data;

	if (!wlr_output_init_render(wlr_output, server.allocator, server.renderer)) {
		wlr_log(WLR_ERROR, "failed to init rendering on %s", wlr_output->name);
		return;
	}

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	struct wlr_output_mode *mode = best_mode(wlr_output);
	if (mode)
		wlr_output_state_set_mode(&state, mode);
	if (!wlr_output_commit_state(wlr_output, &state) && mode) {
		/* Fall back to whatever the preferred mode is */
		wlr_output_state_set_mode(&state, wlr_output_preferred_mode(wlr_output));
		wlr_output_commit_state(wlr_output, &state);
	}
	wlr_output_state_finish(&state);

	struct bliss_output *o = calloc(1, sizeof(*o));
	if (!o)
		return;
	o->wlr_output = wlr_output;
	o->powered = true;
	/* Remember the mode, to come back in it after the monitor sleeps */
	o->mode = wlr_output->current_mode;
	o->mode_width = wlr_output->width;
	o->mode_height = wlr_output->height;
	o->mode_refresh = wlr_output->refresh;
	wl_list_init(&o->layers);
	o->workspace = 0;
	o->mfact = config.mfact;
	o->nmaster = config.nmaster;
	wlr_output->data = o;

	o->frame.notify = output_frame;
	wl_signal_add(&wlr_output->events.frame, &o->frame);
	o->request_state.notify = output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &o->request_state);
	o->destroy.notify = output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &o->destroy);
	wl_list_insert(server.outputs.prev, &o->link);

	/* Name the window when nested so the host's taskbar knows what it is */
	if (wlr_output_is_wl(wlr_output)) {
		wlr_wl_output_set_app_id(wlr_output, "blisswm");
		wlr_wl_output_set_title(wlr_output, "blisswm");
	}

	o->background = wlr_scene_rect_create(server.layers[LAYER_BG], 0, 0, config.background);
	effects_output_create(o);
	lock_output_added(o);

	struct wlr_output_layout_output *l_output =
		wlr_output_layout_add_auto(server.output_layout, wlr_output);
	o->scene_output = wlr_scene_output_create(server.scene, wlr_output);
	wlr_scene_output_layout_add_output(server.scene_layout, l_output, o->scene_output);

	wlr_log(WLR_INFO, "output %s: %dx%d@%.2fHz", wlr_output->name,
		wlr_output->width, wlr_output->height, wlr_output->refresh / 1000.0);
	output_update_geometry(o);
}

struct bliss_output *output_at(double lx, double ly) {
	struct wlr_output *wlr_output = wlr_output_layout_output_at(server.output_layout, lx, ly);
	return wlr_output ? wlr_output->data : NULL;
}

/* The output under the cursor is the one keybinds act on */
struct bliss_output *output_focused(void) {
	struct bliss_output *o = output_at(server.cursor->x, server.cursor->y);
	if (o)
		return o;
	return wl_list_empty(&server.outputs) ? NULL :
		wl_container_of(server.outputs.next, o, link);
}

/* The monitor off (DPMS) or back on. Off, it keeps its place in the layout
 * and its windows; on, it comes back in the mode it had and draws everything
 * again, since what it showed before is gone. */
void output_set_power(struct bliss_output *o, bool on) {
	if (o->powered == on)
		return;
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, on);
	if (on) {
		if (o->mode)
			wlr_output_state_set_mode(&state, o->mode);
		else if (o->mode_width > 0)
			wlr_output_state_set_custom_mode(&state, o->mode_width, o->mode_height,
				o->mode_refresh);
	}
	bool ok = wlr_output_commit_state(o->wlr_output, &state);
	wlr_output_state_finish(&state);
	if (!ok) {
		wlr_log(WLR_ERROR, "couldn't turn %s %s", o->wlr_output->name, on ? "on" : "off");
		return;
	}
	o->powered = on;
	if (on) {
		wlr_damage_ring_add_whole(&o->scene_output->damage_ring);
		wlr_output_schedule_frame(o->wlr_output);
	}
	ipc_event_output_power(o);
}

/* Any key or pointer movement brings sleeping monitors back, so a crashed
 * idle daemon can't leave you in the dark */
void outputs_wake(void) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		if (!o->powered)
			output_set_power(o, true);
}
