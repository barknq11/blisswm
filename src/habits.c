/*
 * Habits: blisswm notices where you keep each app and starts opening it
 * there, so you don't set things up again every time.
 *
 * When a window closes (or you log out with it open), its app gets a
 * sample: the workspace it ended on, whether it was floating or
 * fullscreen, and what it would have done by itself. Once the same outcome
 * wins three of the last five, that's a habit, and the app opens that way
 * from then on. One notification says so, with Undo.
 *
 * What's learned:
 *   workspace   if you moved it there, rather than just opening it there
 *   floating    if you changed it from what the app does by itself
 *   fullscreen  likewise
 * Floating windows already come back where you left them (floatmem.c).
 *
 * Left alone: apps a config rule matches (rules win), apps that ever had
 * two windows open at once (no telling which is which), dialogs,
 * drop-downs, and windows restored from the last session.
 *
 * Kept in ~/.local/state/blisswm/habits; `blissctl habits forget APP|all`
 * starts an app (or everything) over, `habits list` shows what's learned.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <wlr/util/log.h>

#include "blisswm.h"

#define MAX_APPS 256
#define SAMPLES 5
#define MAJORITY 3
#define LAUNCH_WINDOW_MS 15000 /* a window this soon after you launch something is yours */

struct sample {
	int ws, open_ws;             /* where it ended, where you were when it opened */
	bool floating, def_floating; /* how it ended, what the app does by itself */
	bool fullscreen, def_fullscreen;
};

struct app {
	char *app_id;
	bool multi; /* ever two windows at once: never learned */
	struct sample samples[SAMPLES];
	int nsamples; /* newest last */
	char announced[32]; /* the habit last told about, so it's said once */
};

struct habit {
	int ws, floating, fullscreen; /* -1: nothing learned */
};

static struct app apps[MAX_APPS];
static int napps;
static bool loaded, stopping;
static uint32_t last_launch;

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- the file ---- */

static void file_path(char *out, size_t len) {
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/habits", state);
	else
		snprintf(out, len, "%s/.local/state/blisswm/habits", home ? home : "/tmp");
}

static void save(void) {
	char path[1024], tmp[1100];
	file_path(path, sizeof(path));
	char dir[1024];
	snprintf(dir, sizeof(dir), "%s", path);
	char *slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		mkdir(dir, 0755);
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "# blisswm habits: app, multi-window, announced, samples (ws:open:float:"
		"default:full:default)\n");
	for (int i = 0; i < napps; i++) {
		struct app *a = &apps[i];
		fprintf(f, "%s\t%d\t%s\t", a->app_id, a->multi, a->announced[0] ? a->announced : "-");
		for (int s = 0; s < a->nsamples; s++) {
			struct sample *x = &a->samples[s];
			fprintf(f, "%s%d:%d:%d:%d:%d:%d", s ? " " : "", x->ws, x->open_ws,
				x->floating, x->def_floating, x->fullscreen, x->def_fullscreen);
		}
		fputc('\n', f);
	}
	if (fclose(f) == 0)
		rename(tmp, path);
}

static void load(void) {
	loaded = true;
	char path[1024], line[1024];
	file_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	while (napps < MAX_APPS && fgets(line, sizeof(line), f)) {
		if (line[0] == '#')
			continue;
		line[strcspn(line, "\n")] = '\0';
		char *save_ptr = NULL;
		char *id = strtok_r(line, "\t", &save_ptr);
		char *multi = strtok_r(NULL, "\t", &save_ptr);
		char *announced = strtok_r(NULL, "\t", &save_ptr);
		char *samples = strtok_r(NULL, "\t", &save_ptr);
		if (!id || !multi || !announced)
			continue;
		struct app *a = &apps[napps++];
		*a = (struct app){.app_id = strdup(id), .multi = atoi(multi)};
		if (strcmp(announced, "-"))
			snprintf(a->announced, sizeof(a->announced), "%s", announced);
		for (char *sp = NULL, *s = samples ? strtok_r(samples, " ", &sp) : NULL;
				s && a->nsamples < SAMPLES; s = strtok_r(NULL, " ", &sp)) {
			int v[6];
			if (sscanf(s, "%d:%d:%d:%d:%d:%d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
				continue;
			if (v[0] < 0 || v[0] >= NUM_WORKSPACES || v[1] < 0 || v[1] >= NUM_WORKSPACES)
				continue;
			a->samples[a->nsamples++] = (struct sample){v[0], v[1], v[2], v[3], v[4], v[5]};
		}
	}
	fclose(f);
}

static struct app *find(const char *app_id, bool create) {
	if (!loaded)
		load();
	if (!app_id || !*app_id || strchr(app_id, '\t') || strchr(app_id, '\n') ||
			strchr(app_id, ' '))
		return NULL;
	for (int i = 0; i < napps; i++)
		if (!strcmp(apps[i].app_id, app_id))
			return &apps[i];
	if (!create)
		return NULL;
	if (napps == MAX_APPS) {
		/* Full: the oldest app makes room */
		free(apps[0].app_id);
		memmove(&apps[0], &apps[1], (MAX_APPS - 1) * sizeof(apps[0]));
		napps--;
	}
	struct app *a = &apps[napps++];
	*a = (struct app){.app_id = strdup(app_id)};
	return a;
}

/* ---- learning ---- */

static struct habit learned(const struct app *a) {
	struct habit h = {-1, -1, -1};
	if (a->multi)
		return h;
	for (int i = 0; i < a->nsamples; i++) {
		const struct sample *s = &a->samples[i];
		int ws = 0, moved = 0, fl = 0, fs = 0;
		for (int j = 0; j < a->nsamples; j++) {
			const struct sample *o = &a->samples[j];
			if (o->ws == s->ws) {
				ws++;
				moved += o->open_ws != o->ws;
			}
			fl += o->floating == s->floating && o->def_floating != s->floating;
			fs += o->fullscreen == s->fullscreen && o->def_fullscreen != s->fullscreen;
		}
		/* Only somewhere you took it, not just where you happened to be */
		if (ws >= MAJORITY && moved > 0)
			h.ws = s->ws;
		if (fl >= MAJORITY)
			h.floating = s->floating;
		if (fs >= MAJORITY)
			h.fullscreen = s->fullscreen;
	}
	return h;
}

static void describe(struct habit h, char *out, size_t len) {
	out[0] = '\0';
	if (h.ws >= 0)
		snprintf(out + strlen(out), len - strlen(out), "w%d", h.ws + 1);
	if (h.floating >= 0)
		snprintf(out + strlen(out), len - strlen(out), "f%d", h.floating);
	if (h.fullscreen >= 0)
		snprintf(out + strlen(out), len - strlen(out), "F%d", h.fullscreen);
}

/* "opens on workspace 3, floating" */
static void sentence(struct habit h, char *out, size_t len) {
	out[0] = '\0';
	const char *sep = "Opens ";
	if (h.ws >= 0) {
		snprintf(out + strlen(out), len - strlen(out), "%son workspace %d", sep, h.ws + 1);
		sep = ", ";
	}
	if (h.fullscreen == 1) {
		snprintf(out + strlen(out), len - strlen(out), "%sfullscreen", sep);
		sep = ", ";
	} else if (h.fullscreen == 0) {
		snprintf(out + strlen(out), len - strlen(out), "%snot fullscreen", sep);
		sep = ", ";
	}
	if (h.floating == 1)
		snprintf(out + strlen(out), len - strlen(out), "%sfloating", sep);
	else if (h.floating == 0)
		snprintf(out + strlen(out), len - strlen(out), "%stiled", sep);
}

static bool safe_for_shell(const char *s) {
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
				(*s >= '0' && *s <= '9') || strchr("._-+", *s)))
			return false;
	return true;
}

/* Say it once, with Undo: the click runs `blissctl habits forget APP` */
static void announce(struct app *a) {
	struct habit h = learned(a);
	char now[32];
	describe(h, now, sizeof(now));
	if (!strcmp(now, a->announced))
		return;
	snprintf(a->announced, sizeof(a->announced), "%s", now);
	if (!now[0] || !safe_for_shell(a->app_id))
		return;
	char what[128], cmd[512];
	sentence(h, what, sizeof(what));
	snprintf(cmd, sizeof(cmd),
		"a=$(notify-send -a blisswm -i preferences-system -A undo=Undo "
		"'Learned where %s goes' '%s from now on.'); "
		"[ \"$a\" = undo ] && blissctl habits forget '%s'",
		a->app_id, what, a->app_id);
	spawn(cmd);
}

/* ---- windows ---- */

/* Rules have the last word: an app any rule matches is never learned */
static bool ruled(struct bliss_toplevel *t) {
	return rules_match(t);
}

/* Something you launched: a bind or blissctl spawn, or the launcher, just now */
void habits_launched(void) {
	last_launch = now_ms();
}

bool habits_recent_launch(void) {
	return last_launch && now_ms() - last_launch < LAUNCH_WINDOW_MS;
}

/* A window is opening on `o`: note what it would do by itself, and if its
 * app has a habit, send it there. Called after the rules ran. */
void habits_open(struct bliss_toplevel *t, struct bliss_output *o, bool def_floating,
		bool def_fullscreen, bool restored) {
	t->habit_open_ws = o ? o->workspace : 0;
	t->habit_def_floating = def_floating;
	t->habit_def_fullscreen = def_fullscreen;
	t->habit_skip = !config.learn_habits || restored || t->scratch[0] ||
		toplevel_is_transient(t) || ruled(t);
	if (t->habit_skip)
		return;
	struct app *a = find(toplevel_app_id(t), true);
	if (!a) {
		t->habit_skip = true;
		return;
	}
	/* A second window of the same app: it does more than one thing */
	struct bliss_toplevel *other;
	wl_list_for_each(other, &server.toplevels, link) {
		if (other != t && other->mapped && !other->unmanaged && !other->habit_skip &&
				!toplevel_is_transient(other) && toplevel_app_id(other) &&
				!strcmp(toplevel_app_id(other), a->app_id)) {
			if (!a->multi) {
				a->multi = true;
				save();
			}
			break;
		}
	}
	if (a->multi)
		return;
	struct habit h = learned(a);
	if (h.ws >= 0)
		t->workspace = h.ws;
	if (h.floating >= 0)
		t->floating = h.floating;
	if (h.fullscreen >= 0)
		t->fullscreen = h.fullscreen;
}

static void sample(struct bliss_toplevel *t) {
	if (t->habit_skip || !t->mapped || t->unmanaged || t->workspace < 0)
		return;
	struct app *a = find(toplevel_app_id(t), true);
	if (!a || a->multi)
		return;
	if (a->nsamples == SAMPLES) {
		memmove(&a->samples[0], &a->samples[1], (SAMPLES - 1) * sizeof(a->samples[0]));
		a->nsamples--;
	}
	a->samples[a->nsamples++] = (struct sample){
		.ws = t->workspace, .open_ws = t->habit_open_ws,
		.floating = t->floating, .def_floating = t->habit_def_floating,
		.fullscreen = t->fullscreen, .def_fullscreen = t->habit_def_fullscreen,
	};
	announce(a);
}

/* A window closing: what it ended as is a sample */
void habits_close(struct bliss_toplevel *t) {
	if (stopping)
		return;
	sample(t);
	save();
}

/* Logging out: everything still open is a sample too, once */
void habits_logout(void) {
	if (stopping)
		return;
	stopping = true;
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		sample(t);
	save();
}

/* ---- blissctl habits ---- */

bool habits_forget(const char *app_id) {
	if (!loaded)
		load();
	bool all = !strcmp(app_id, "all"), found = false;
	for (int i = 0; i < napps;) {
		if (all || !strcmp(apps[i].app_id, app_id)) {
			free(apps[i].app_id);
			memmove(&apps[i], &apps[i + 1], (napps - i - 1) * sizeof(apps[0]));
			napps--;
			found = true;
		} else {
			i++;
		}
	}
	save();
	return found || all;
}

void habits_list(struct strbuf *sb) {
	if (!loaded)
		load();
	sb_puts(sb, "[");
	bool first = true;
	for (int i = 0; i < napps; i++) {
		struct habit h = learned(&apps[i]);
		if (h.ws < 0 && h.floating < 0 && h.fullscreen < 0)
			continue;
		sb_printf(sb, "%s{\"app_id\":", first ? "" : ",");
		sb_json_str(sb, apps[i].app_id);
		if (h.ws >= 0)
			sb_printf(sb, ",\"workspace\":%d", h.ws + 1);
		if (h.floating >= 0)
			sb_printf(sb, ",\"floating\":%s", h.floating ? "true" : "false");
		if (h.fullscreen >= 0)
			sb_printf(sb, ",\"fullscreen\":%s", h.fullscreen ? "true" : "false");
		sb_puts(sb, "}");
		first = false;
	}
	sb_puts(sb, "]");
}
