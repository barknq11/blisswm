#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blisswm.h"

/* Where floating windows go. A window floated for the first time opens
 * centred, at its own size if that's sensible, else at a comfortable share
 * of the screen. Once you move or resize a floating window, its app
 * remembers that place and size (relative to the screen's usable area),
 * kept in ~/.local/state/blisswm/floating, so it comes back there next
 * time, after a restart too. Dialogs aren't remembered: they belong to
 * their parent. */

#define MAX_MEMORY 128

struct memory {
	char *app_id;
	struct wlr_box box; /* relative to the output's usable area */
};

static struct memory memories[MAX_MEMORY];
static int nmemories;
static bool loaded;

static void file_path(char *out, size_t len) {
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/floating", state);
	else
		snprintf(out, len, "%s/.local/state/blisswm/floating", home ? home : "/tmp");
}

static void load(void) {
	loaded = true;
	char path[1024], app[512];
	file_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	struct wlr_box b;
	while (nmemories < MAX_MEMORY &&
			fscanf(f, "%d %d %d %d %511s", &b.x, &b.y, &b.width, &b.height, app) == 5) {
		memories[nmemories++] = (struct memory){xstrdup(app), b};
	}
	fclose(f);
}

static void save(void) {
	char path[1024], tmp[1100];
	file_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	for (int i = 0; i < nmemories; i++)
		fprintf(f, "%d %d %d %d %s\n", memories[i].box.x, memories[i].box.y,
			memories[i].box.width, memories[i].box.height, memories[i].app_id);
	fclose(f);
	rename(tmp, path);
}

static struct memory *find(const char *app_id) {
	if (!loaded)
		load();
	if (!app_id || !*app_id)
		return NULL;
	for (int i = 0; i < nmemories; i++)
		if (!strcmp(memories[i].app_id, app_id))
			return &memories[i];
	return NULL;
}

/* Keep a box on its output's usable area: size first, then position */
static struct wlr_box fit(struct wlr_box b, struct wlr_box u) {
	if (b.width > u.width)
		b.width = u.width;
	if (b.height > u.height)
		b.height = u.height;
	if (b.x < u.x)
		b.x = u.x;
	if (b.y < u.y)
		b.y = u.y;
	if (b.x + b.width > u.x + u.width)
		b.x = u.x + u.width - b.width;
	if (b.y + b.height > u.y + u.height)
		b.y = u.y + u.height - b.height;
	return b;
}

/* Centred: the app's own size when it's between a quarter and most of the
 * screen, otherwise 60% by 70% */
static struct wlr_box comfortable(struct bliss_toplevel *t, struct wlr_box u) {
	int w = t->natural_width, h = t->natural_height;
	bool sensible = w >= u.width / 4 && h >= u.height / 4 &&
		w <= u.width * 85 / 100 && h <= u.height * 85 / 100;
	if (!sensible) {
		w = u.width * 60 / 100;
		h = u.height * 70 / 100;
	}
	return (struct wlr_box){u.x + (u.width - w) / 2, u.y + (u.height - h) / 2, w, h};
}

/* Where a window goes when it starts floating */
void float_place(struct bliss_toplevel *t) {
	if (!t->output)
		return;
	struct wlr_box u = t->output->usable;
	if (t->float_set) {
		/* Floated before, in this run: back where you left it */
		t->float_geom = fit(t->float_geom, u);
		return;
	}
	struct memory *m = toplevel_is_transient(t) ? NULL : find(toplevel_app_id(t));
	if (m) {
		struct wlr_box b = m->box;
		b.x += u.x;
		b.y += u.y;
		t->float_geom = fit(b, u);
	} else {
		t->float_geom = comfortable(t, u);
	}
}

/* You placed it: remember that for the app */
void float_remember(struct bliss_toplevel *t) {
	t->float_set = true;
	if (!t->output || toplevel_is_transient(t))
		return;
	const char *app = toplevel_app_id(t);
	if (!app || !*app || strchr(app, ' ') || strchr(app, '\n'))
		return;
	struct wlr_box b = t->float_geom;
	b.x -= t->output->usable.x;
	b.y -= t->output->usable.y;
	struct memory *m = find(app);
	if (!m) {
		if (nmemories == MAX_MEMORY) {
			/* Forget the oldest */
			free(memories[0].app_id);
			memmove(&memories[0], &memories[1], (MAX_MEMORY - 1) * sizeof(memories[0]));
			nmemories--;
		}
		m = &memories[nmemories++];
		m->app_id = xstrdup(app);
	}
	if (wlr_box_equal(&m->box, &b))
		return;
	m->box = b;
	save();
}

/* A window opening floating (a rule, or one the app asked for) */
void float_place_new(struct bliss_toplevel *t) {
	struct memory *m = toplevel_is_transient(t) ? NULL : find(toplevel_app_id(t));
	if (m && t->output) {
		struct wlr_box u = t->output->usable, b = m->box;
		b.x += u.x;
		b.y += u.y;
		t->float_geom = fit(b, u);
	}
}
