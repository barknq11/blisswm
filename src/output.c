#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/backend/wayland.h>
#include <wlr/types/wlr_output_management_v1.h>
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
	if (o->gamma_dirty) {
		/* Night light switched: the monitor's gamma ramp changes with this
		 * frame, and stays until it switches again */
		o->gamma_dirty = false;
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		if (wlr_scene_output_build_state(o->scene_output, &state, NULL)) {
			wlr_output_state_set_color_transform(&state,
				nightlight_transform(wlr_output_get_gamma_size(o->wlr_output)));
			if (!wlr_output_commit_state(o->wlr_output, &state))
				wlr_log(WLR_ERROR, "%s won't take a gamma ramp (%zu long), so no night light there",
					o->wlr_output->name, wlr_output_get_gamma_size(o->wlr_output));
		}
		wlr_output_state_finish(&state);
	} else if (!output_wants_tearing(o)) {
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

static void manager_update(void);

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
			/* A slid-away drop-down stays out of sight */
			if (fallback && t->workspace != SCRATCH_HIDDEN)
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
	manager_update();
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

/* ---- monitor settings: `output NAME { }` blocks ---- */

/* Every * block in order, then every block naming this output */
static struct bliss_output_rule rule_for(struct wlr_output *wlr_output) {
	struct bliss_output_rule r = {.transform = -1, .adaptive_sync = -1};
	for (int pass = 0; pass < 2; pass++) {
		for (size_t i = 0; i < config.noutput_rules; i++) {
			struct bliss_output_rule *c = &config.output_rules[i];
			bool any = !strcmp(c->name, "*");
			if (pass == 0 ? !any : any || strcmp(c->name, wlr_output->name))
				continue;
			if (c->width || c->preferred) {
				r.width = c->width;
				r.height = c->height;
				r.refresh = c->refresh;
				r.preferred = c->preferred;
			}
			if (c->has_position) {
				r.has_position = true;
				r.x = c->x;
				r.y = c->y;
			}
			if (c->scale > 0)
				r.scale = c->scale;
			if (c->transform >= 0)
				r.transform = c->transform;
			if (c->adaptive_sync >= 0)
				r.adaptive_sync = c->adaptive_sync;
		}
	}
	return r;
}

/* The mode a rule asks for: that size at the refresh nearest the one
 * named, or the fastest if it names none */
static struct wlr_output_mode *rule_mode(struct wlr_output *wlr_output,
		struct bliss_output_rule *r) {
	if (r->preferred)
		return wlr_output_preferred_mode(wlr_output);
	struct wlr_output_mode *mode, *best = NULL;
	wl_list_for_each(mode, &wlr_output->modes, link) {
		if (mode->width != r->width || mode->height != r->height)
			continue;
		if (!best)
			best = mode;
		else if (r->refresh ? abs(mode->refresh - r->refresh) < abs(best->refresh - r->refresh) :
				mode->refresh > best->refresh)
			best = mode;
	}
	return best;
}

/* Put what the rule asks for (and the output doesn't have yet) in state.
 * `initial`: a new output, which gets its fastest mode unless told. */
static void rule_state(struct wlr_output *wlr_output, struct bliss_output_rule *r,
		bool initial, struct wlr_output_state *state, bool with_sync) {
	struct wlr_output_mode *mode = NULL;
	if (r->width || r->preferred) {
		mode = rule_mode(wlr_output, r);
		if (!mode && r->width && wl_list_empty(&wlr_output->modes)) {
			/* Nested or headless: any size will do */
			if (wlr_output->width != r->width || wlr_output->height != r->height)
				wlr_output_state_set_custom_mode(state, r->width, r->height, r->refresh);
		} else if (!mode) {
			wlr_log(WLR_ERROR, "%s has no %dx%d mode, keeping its own", wlr_output->name,
				r->width, r->height);
		}
	}
	if (!mode && initial)
		mode = best_mode(wlr_output);
	if (mode && mode != wlr_output->current_mode)
		wlr_output_state_set_mode(state, mode);
	if (r->scale > 0 && r->scale != wlr_output->scale)
		wlr_output_state_set_scale(state, r->scale);
	if (r->transform >= 0 && r->transform != (int)wlr_output->transform)
		wlr_output_state_set_transform(state, r->transform);
	if (with_sync && r->adaptive_sync >= 0 &&
			r->adaptive_sync != (wlr_output->adaptive_sync_status ==
				WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED))
		wlr_output_state_set_adaptive_sync_enabled(state, r->adaptive_sync);
}

/* Commit a rule; without adaptive sync if the monitor can't, and back to
 * the preferred mode if the one asked for doesn't work */
static void apply_rule(struct wlr_output *wlr_output, struct bliss_output_rule *r, bool initial) {
	for (int attempt = 0; attempt < 3; attempt++) {
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		if (initial)
			wlr_output_state_set_enabled(&state, true);
		struct bliss_output_rule fallback = *r;
		if (attempt == 2) {
			fallback.width = 0;
			fallback.preferred = true;
		}
		rule_state(wlr_output, &fallback, initial, &state, attempt == 0);
		bool ok = !state.committed || wlr_output_commit_state(wlr_output, &state);
		wlr_output_state_finish(&state);
		if (ok)
			return;
		wlr_log(WLR_ERROR, "%s: %s", wlr_output->name, attempt == 0 ?
			"settings refused, trying without adaptive sync" :
			attempt == 1 ? "mode refused, trying the preferred one" : "giving up");
	}
}

static void remember_mode(struct bliss_output *o) {
	/* To come back in it after the monitor sleeps */
	o->mode = o->wlr_output->current_mode;
	o->mode_width = o->wlr_output->width;
	o->mode_height = o->wlr_output->height;
	o->mode_refresh = o->wlr_output->refresh;
}

/* After a reload: settings that changed apply at once */
void outputs_apply_config(void) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link) {
		struct bliss_output_rule r = rule_for(o->wlr_output);
		if (o->powered) {
			apply_rule(o->wlr_output, &r, false);
			remember_mode(o);
		}
		if (r.has_position && (r.x != o->box.x || r.y != o->box.y))
			wlr_output_layout_add(server.output_layout, o->wlr_output, r.x, r.y);
	}
}

/* ---- wlr-output-management: wlr-randr, wdisplays, nwg-displays ---- */

static struct wlr_output_manager_v1 *output_manager;
static struct wl_listener manager_apply, manager_test, layout_change;

static void manager_update(void) {
	if (!output_manager)
		return;
	struct wlr_output_configuration_v1 *cfg = wlr_output_configuration_v1_create();
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(cfg, o->wlr_output);
		if (!head)
			continue;
		head->state.x = o->box.x;
		head->state.y = o->box.y;
		/* A sleeping monitor is still part of the desktop */
		head->state.enabled = true;
	}
	wlr_output_manager_v1_set_configuration(output_manager, cfg);
}

/* One output at a time; turning one off isn't something we do (that
 * would orphan its workspaces), so a config that asks fails */
static bool manager_heads(struct wlr_output_configuration_v1 *cfg, bool test) {
	struct wlr_output_configuration_head_v1 *head;
	wl_list_for_each(head, &cfg->heads, link) {
		struct wlr_output *wlr_output = head->state.output;
		struct bliss_output *o = wlr_output->data;
		if (!o || !head->state.enabled)
			return false;
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_head_v1_state_apply(&head->state, &state);
		bool ok = test ? wlr_output_test_state(wlr_output, &state) :
			wlr_output_commit_state(wlr_output, &state);
		wlr_output_state_finish(&state);
		if (!ok)
			return false;
		if (!test) {
			o->powered = true;
			remember_mode(o);
			wlr_output_layout_add(server.output_layout, wlr_output,
				head->state.x, head->state.y);
		}
	}
	return true;
}

static void manager_handle(struct wlr_output_configuration_v1 *cfg, bool test) {
	if (manager_heads(cfg, test))
		wlr_output_configuration_v1_send_succeeded(cfg);
	else
		wlr_output_configuration_v1_send_failed(cfg);
	wlr_output_configuration_v1_destroy(cfg);
	manager_update();
}

static void handle_manager_apply(struct wl_listener *listener, void *data) {
	manager_handle(data, false);
}

static void handle_manager_test(struct wl_listener *listener, void *data) {
	manager_handle(data, true);
}

/* Outputs moved, or changed mode, scale or transform */
static void handle_layout_change(struct wl_listener *listener, void *data) {
	struct bliss_output *o;
	wl_list_for_each(o, &server.outputs, link)
		if (o->scene_output)
			output_update_geometry(o);
	manager_update();
}

void outputs_init(void) {
	output_manager = wlr_output_manager_v1_create(server.display);
	manager_apply.notify = handle_manager_apply;
	wl_signal_add(&output_manager->events.apply, &manager_apply);
	manager_test.notify = handle_manager_test;
	wl_signal_add(&output_manager->events.test, &manager_test);
	layout_change.notify = handle_layout_change;
	wl_signal_add(&server.output_layout->events.change, &layout_change);
}

void outputs_finish(void) {
	if (!output_manager)
		return;
	wl_list_remove(&manager_apply.link);
	wl_list_remove(&manager_test.link);
	wl_list_remove(&layout_change.link);
	output_manager = NULL;
}

void output_new(struct wl_listener *listener, void *data) {
	struct wlr_output *wlr_output = data;

	if (!wlr_output_init_render(wlr_output, server.allocator, server.renderer)) {
		wlr_log(WLR_ERROR, "failed to init rendering on %s", wlr_output->name);
		return;
	}

	struct bliss_output_rule rule = rule_for(wlr_output);
	apply_rule(wlr_output, &rule, true);

	struct bliss_output *o = calloc(1, sizeof(*o));
	if (!o)
		return;
	o->wlr_output = wlr_output;
	o->powered = true;
	remember_mode(o);
	wl_list_init(&o->layers);
	o->workspace = 0;
	o->mfact = config.mfact;
	o->nmaster = config.nmaster;
	wlr_output->data = o;

	/* A monitor plugged in at night starts warm too */
	o->gamma_dirty = nightlight_on();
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

	struct wlr_output_layout_output *l_output = rule.has_position ?
		wlr_output_layout_add(server.output_layout, wlr_output, rule.x, rule.y) :
		wlr_output_layout_add_auto(server.output_layout, wlr_output);
	o->scene_output = wlr_scene_output_create(server.scene, wlr_output);
	wlr_scene_output_layout_add_output(server.scene_layout, l_output, o->scene_output);

	wlr_log(WLR_INFO, "output %s: %dx%d@%.2fHz scale %.2f%s", wlr_output->name,
		wlr_output->width, wlr_output->height, wlr_output->refresh / 1000.0,
		wlr_output->scale, wlr_output->adaptive_sync_status ==
			WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED ? ", adaptive sync" : "");
	output_update_geometry(o);
	manager_update();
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
