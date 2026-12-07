/*
 * Drop-downs: `scratchpad NAME COMMAND` shows the window called NAME, sliding
 * it down from the top of the screen onto whatever workspace you're on, and
 * the same bind slides it back up out of sight. The first press starts
 * COMMAND; the window it opens becomes NAME (recognised by its process, or by
 * an app_id equal to NAME). Close the window and the next press starts a new
 * one.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "blisswm.h"

#define MAX_PENDING 8
#define PENDING_SECONDS 10 /* how long a started command may take to open */

static struct {
	char name[SCRATCH_NAME_MAX];
	pid_t pid;
	time_t started;
} pending[MAX_PENDING];

static time_t now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static pid_t parent_of(pid_t pid) {
	char path[64], buf[512];
	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	/* "pid (comm) state ppid ...": comm may hold spaces and parentheses */
	char *p = strrchr(buf, ')');
	int ppid = 0;
	if (!p || sscanf(p + 1, " %*c %d", &ppid) != 1)
		return 0;
	return ppid;
}

/* `pid` is `ancestor` or was started by it (sh -c, a launcher script...) */
static bool descends_from(pid_t pid, pid_t ancestor) {
	for (int i = 0; i < 6 && pid > 1; i++) {
		if (pid == ancestor)
			return true;
		pid = parent_of(pid);
	}
	return false;
}

static struct bliss_toplevel *find(const char *name) {
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->mapped && !strcmp(t->scratch, name))
			return t;
	return NULL;
}

/* Across the top of the usable area, below the bar */
static void place(struct bliss_toplevel *t, struct bliss_output *o) {
	if (t->float_set && t->output == o)
		return; /* you moved or resized it: keep that */
	struct wlr_box u = o->usable;
	int gap = config.gaps_outer;
	t->float_geom = (struct wlr_box){
		.width = u.width * 7 / 10,
		.height = u.height * 45 / 100,
	};
	t->float_geom.x = u.x + (u.width - t->float_geom.width) / 2;
	t->float_geom.y = u.y + gap;
}

static void show(struct bliss_toplevel *t, struct bliss_output *o) {
	place(t, o);
	t->output = o;
	t->workspace = o->workspace;
	if (!t->floating)
		toplevel_set_floating(t, true);
	arrange(o);
	anim_drop(t, true);
	focus(t);
	ipc_event_window("window_move", t);
}

static void hide(struct bliss_toplevel *t) {
	struct bliss_output *o = t->output;
	bool was_focused = focused_toplevel() == t;
	t->workspace = SCRATCH_HIDDEN;
	anim_drop(t, false);
	arrange(o);
	if (was_focused)
		focus(focus_top(o));
	ipc_event_window("window_move", t);
}

void scratchpad_show(struct bliss_toplevel *t) {
	struct bliss_output *o = output_focused();
	if (o)
		show(t, o);
}

bool scratchpad_toggle(const char *name, const char *cmd) {
	struct bliss_output *o = output_focused();
	if (!o)
		return false;
	struct bliss_toplevel *t = find(name);
	if (t) {
		if (!toplevel_visible(t) || t->output != o)
			show(t, o);
		else if (focused_toplevel() != t)
			focus(t);
		else
			hide(t);
		return true;
	}

	/* Not open yet: start it, unless it's already on its way, or isn't
	 * installed (that gets a notification) */
	if (command_missing(cmd))
		return true;
	int slot = -1;
	for (int i = 0; i < MAX_PENDING; i++) {
		if (pending[i].name[0] && now() - pending[i].started >= PENDING_SECONDS)
			pending[i].name[0] = '\0';
		if (pending[i].name[0] && !strcmp(pending[i].name, name))
			return true;
		if (!pending[i].name[0] && slot < 0)
			slot = i;
	}
	if (slot < 0)
		slot = 0;
	snprintf(pending[slot].name, sizeof(pending[slot].name), "%s", name);
	pending[slot].pid = spawn(cmd);
	pending[slot].started = now();
	return true;
}

/* A new window: is it a drop-down someone asked for? Then it becomes one,
 * floating at the top of the focused output. */
bool scratchpad_claim(struct bliss_toplevel *t) {
	const char *app = toplevel_app_id(t);
	pid_t pid = toplevel_pid(t);
	for (int i = 0; i < MAX_PENDING; i++) {
		if (!pending[i].name[0])
			continue;
		bool ours = (pid > 0 && pending[i].pid > 0 && descends_from(pid, pending[i].pid)) ||
			(app && !strcmp(app, pending[i].name));
		if (!ours)
			continue;
		memcpy(t->scratch, pending[i].name, sizeof(t->scratch));
		pending[i].name[0] = '\0';
		if (t->output)
			place(t, t->output);
		return true;
	}
	return false;
}
