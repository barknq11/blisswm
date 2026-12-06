#define _GNU_SOURCE /* strcasestr */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "blisswm.h"

/* Your windows come back after a logout. Apps can't outlive the compositor,
 * so on the way out we write down what was open, and where, to
 * ~/.local/state/blisswm/session; at the next login each app is started
 * again and its windows go back to their workspaces, floating where you
 * left them or fullscreen. The app restores its own content (tabs, chats).
 *
 * It's written a moment after any window changes, not only at logout, so a
 * crash or a logout that kills us still leaves the last state. The command
 * comes from the app's .desktop file when there is one, else
 * from the process that owns the window. Games, the suite and anything an
 * `exec` line already starts are left out. */

#define MAX_ENTRIES 64
#define PLACE_SECONDS 90 /* how long a slow app has to show up */
#define SAVE_DELAY_MS 2000 /* after a window changes */

struct entry {
	char *app_id;
	char *cmd; /* as saved: the command, or "-" */
	int workspace;
	bool floating, fullscreen;
	struct wlr_box box; /* floating box, relative to the usable area */
};

static struct entry pending[MAX_ENTRIES];
static int npending;
static time_t restored_at;
static struct wl_event_source *save_timer;
static bool save_timer_armed;
static bool finished; /* on the way out: closing windows isn't a change */

/* Only for a real login: a nested or headless blisswm would write over
 * your session, and start your apps inside itself. BLISSWM_SESSION_FILE
 * turns it on anywhere, with that file (for tests). */
static bool active(void) {
	return config.restore_session && (server.session || getenv("BLISSWM_SESSION_FILE"));
}

static void file_path(char *out, size_t len) {
	const char *test = getenv("BLISSWM_SESSION_FILE");
	if (test && *test) {
		snprintf(out, len, "%s", test);
		return;
	}
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/session", state);
	else
		snprintf(out, len, "%s/.local/state/blisswm/session", home ? home : "/tmp");
}

/* ---- finding the command ---- */

/* The Exec line of a .desktop file, without its %f-style field codes */
static bool desktop_exec(const char *path, const char *app_id, bool by_name,
		char *out, size_t len) {
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	char line[2048], exec[2048] = "";
	bool in_entry = false, wm_class = by_name, hidden = false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '[') {
			in_entry = !strcmp(line, "[Desktop Entry]");
			continue;
		}
		if (!in_entry)
			continue;
		if (!strncmp(line, "Exec=", 5) && !*exec)
			snprintf(exec, sizeof(exec), "%s", line + 5);
		else if (!strncmp(line, "StartupWMClass=", 15) && !strcasecmp(line + 15, app_id))
			wm_class = true;
		else if (!strcmp(line, "Hidden=true"))
			hidden = true;
	}
	fclose(f);
	if (!wm_class || hidden || !*exec)
		return false;
	size_t o = 0;
	for (const char *p = exec; *p && o + 1 < len; p++) {
		if (p[0] == '%' && p[1]) {
			p++;
			if (*p == '%')
				out[o++] = '%';
			continue;
		}
		out[o++] = *p;
	}
	while (o > 0 && out[o - 1] == ' ')
		o--;
	out[o] = '\0';
	return o > 0;
}

/* <app_id>.desktop, any reverse-DNS name ending in it, or one whose
 * StartupWMClass says so */
static bool find_desktop(const char *app_id, char *out, size_t len) {
	char dirs[4096];
	const char *home = getenv("HOME"), *data_home = getenv("XDG_DATA_HOME");
	const char *data_dirs = getenv("XDG_DATA_DIRS");
	snprintf(dirs, sizeof(dirs), "%s%s:%s",
		data_home && *data_home ? data_home : home ? home : "",
		data_home && *data_home ? "" : "/.local/share",
		data_dirs && *data_dirs ? data_dirs : "/usr/local/share:/usr/share");
	char suffix[300];
	snprintf(suffix, sizeof(suffix), ".%s.desktop", app_id);

	/* Two passes: names first, then anything claiming the window class */
	for (int pass = 0; pass < 2; pass++) {
		char *save = NULL, *list = xstrdup(dirs);
		for (char *dir = strtok_r(list, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
			char path[2048];
			snprintf(path, sizeof(path), "%s/applications", dir);
			DIR *d = opendir(path);
			if (!d)
				continue;
			struct dirent *e;
			bool found = false;
			while (!found && (e = readdir(d))) {
				size_t n = strlen(e->d_name), sl = strlen(suffix);
				if (n < 9 || strcmp(e->d_name + n - 8, ".desktop"))
					continue;
				bool named = (n - 8 == strlen(app_id) && !strncasecmp(e->d_name, app_id, n - 8)) ||
					(n > sl && !strcasecmp(e->d_name + n - sl, suffix));
				if (pass == 0 && !named)
					continue;
				snprintf(path, sizeof(path), "%s/applications/%s", dir, e->d_name);
				found = desktop_exec(path, app_id, pass == 0, out, len);
			}
			closedir(d);
			if (found) {
				free(list);
				return true;
			}
		}
		free(list);
	}
	return false;
}

/* The owning process's command line, quoted for sh */
static bool process_command(pid_t pid, char *out, size_t len) {
	char path[64], buf[4096];
	snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	if (n == 0)
		return false;
	buf[n] = '\0';
	size_t o = 0;
	for (size_t i = 0; i < n && o + 8 < len; i += strlen(buf + i) + 1) {
		if (o)
			out[o++] = ' ';
		out[o++] = '\'';
		for (const char *p = buf + i; *p && o + 6 < len; p++) {
			if (*p == '\'') {
				memcpy(out + o, "'\\''", 4);
				o += 4;
			} else {
				out[o++] = *p;
			}
		}
		out[o++] = '\'';
	}
	out[o] = '\0';
	return o > 0;
}

pid_t toplevel_pid(struct bliss_toplevel *t) {
	if (t->x11)
		return t->xwayland->pid;
	pid_t pid = 0;
	wl_client_get_credentials(wl_resource_get_client(t->xdg->base->resource), &pid, NULL, NULL);
	return pid;
}

/* The program's name: the command's first word, without its directory */
static void first_word(const char *cmd, char *out, size_t len) {
	while (*cmd == ' ' || *cmd == '\'')
		cmd++;
	/* env VAR=x prog ... */
	if (!strncmp(cmd, "env ", 4)) {
		cmd += 4;
		while (*cmd) {
			while (*cmd == ' ')
				cmd++;
			const char *sp = strchr(cmd, ' ');
			const char *eq = strchr(cmd, '=');
			if (!eq || (sp && eq > sp))
				break;
			cmd = sp ? sp : cmd + strlen(cmd);
		}
	}
	size_t n = strcspn(cmd, " '");
	const char *word = cmd;
	for (size_t i = 0; i < n; i++)
		if (cmd[i] == '/')
			word = cmd + i + 1;
	n -= word - cmd;
	snprintf(out, len, "%.*s", (int)n, word);
}

/* Started by an exec line already, or not ours to start again */
static bool skip_command(const char *cmd) {
	char name[256], other[256];
	first_word(cmd, name, sizeof(name));
	if (!*name || !strncmp(name, "bliss", 5))
		return true;
	static const char *const never[] = {
		"wine", "wine64", "wine64-preloader", "wine-preloader", "proton", "steam-runtime",
		"pressure-vessel-wrap", "pv-adverb", "reaper", "gamescope", "Xwayland",
	};
	for (size_t i = 0; i < LENGTH(never); i++)
		if (!strcmp(name, never[i]))
			return true;
	if (strstr(cmd, ".exe") || strstr(cmd, "/proton "))
		return true;
	for (size_t i = 0; i < config.nexecs; i++) {
		first_word(config.execs[i], other, sizeof(other));
		if (!strcmp(name, other))
			return true;
	}
	return false;
}

static bool savable(struct bliss_toplevel *t) {
	if (!t->mapped || t->unmanaged || toplevel_is_transient(t) || t->scratch[0])
		return false;
	const char *app = toplevel_app_id(t);
	if (!app || !*app || strchr(app, '\t') || strchr(app, '\n'))
		return false;
	/* Steam's games: Steam starts those */
	if (!strncmp(app, "steam_app_", 10) || !strncmp(app, "bliss", 5))
		return false;
	return true;
}

/* ---- saving ---- */

/* Written a moment after any window opens, closes or moves, and once more
 * on the way out: a crash, or a logout that kills us, still leaves the
 * session as it last was */
static int handle_save_timer(void *data) {
	session_save();
	return 0;
}

void session_changed(void) {
	if (!active() || finished)
		return;
	if (!save_timer)
		save_timer = wl_event_loop_add_timer(server.event_loop, handle_save_timer, NULL);
	/* Armed once per burst: a title that changes every second mustn't keep
	 * putting it off */
	if (save_timer && !save_timer_armed) {
		save_timer_armed = true;
		wl_event_source_timer_update(save_timer, SAVE_DELAY_MS);
	}
}

void session_finish(void) {
	finished = true;
	if (save_timer)
		wl_event_source_remove(save_timer);
	save_timer = NULL;
}

void session_save(void) {
	save_timer_armed = false;
	if (!active())
		return;
	char path[1024], tmp[1100];
	file_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	/* Oldest first, so they open in the order they were opened. A program
	 * is started once per process: a browser opens all its windows itself,
	 * but each terminal window is its own. "-" marks a window whose
	 * process is already started by an earlier line. */
	pid_t pids[MAX_ENTRIES];
	int npids = 0, saved = 0;
	struct bliss_toplevel *t;
	wl_list_for_each_reverse(t, &server.toplevels, link) {
		if (!savable(t))
			continue;
		char cmd[4096] = "";
		const char *app = toplevel_app_id(t);
		pid_t pid = toplevel_pid(t);
		if (!find_desktop(app, cmd, sizeof(cmd)) &&
				!(pid > 0 && process_command(pid, cmd, sizeof(cmd))))
			continue;
		if (strchr(cmd, '\n') || skip_command(cmd))
			continue;
		bool again = false;
		for (int i = 0; i < npids; i++)
			again |= pid > 0 && pids[i] == pid;
		if (again)
			snprintf(cmd, sizeof(cmd), "-");
		else if (npids < MAX_ENTRIES)
			pids[npids++] = pid;
		struct wlr_box b = t->float_geom;
		if (t->output) {
			b.x -= t->output->usable.x;
			b.y -= t->output->usable.y;
		}
		fprintf(f, "%d\t%d\t%d\t%d %d %d %d\t%s\t%s\n", t->workspace, t->floating,
			t->fullscreen, b.x, b.y, b.width, b.height, app, cmd);
		saved++;
	}
	/* And those still on their way back from the last session */
	for (int i = 0; i < npending; i++) {
		struct entry *e = &pending[i];
		fprintf(f, "%d\t%d\t%d\t%d %d %d %d\t%s\t%s\n", e->workspace, e->floating,
			e->fullscreen, e->box.x, e->box.y, e->box.width, e->box.height, e->app_id, e->cmd);
		saved++;
	}
	fclose(f);
	rename(tmp, path);
	wlr_log(WLR_INFO, "session: saved %d windows", saved);
}

/* ---- restoring ---- */

void session_restore(void) {
	if (!active())
		return;
	char path[1024];
	file_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	/* Once only: a session that crashes on start mustn't loop */
	unlink(path);

	char line[8192];
	int nstarted = 0;
	while (npending < MAX_ENTRIES && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = '\0';
		char *field[6], *save = NULL;
		int n = 0;
		for (char *p = strtok_r(line, "\t", &save); p && n < 6; p = strtok_r(NULL, "\t", &save))
			field[n++] = p;
		if (n < 6)
			continue;
		struct entry *e = &pending[npending];
		e->workspace = atoi(field[0]);
		e->floating = atoi(field[1]);
		e->fullscreen = atoi(field[2]);
		if (sscanf(field[3], "%d %d %d %d", &e->box.x, &e->box.y,
				&e->box.width, &e->box.height) != 4)
			continue;
		if (e->workspace < 0 || e->workspace >= NUM_WORKSPACES)
			e->workspace = 0;
		e->app_id = xstrdup(field[4]);
		e->cmd = xstrdup(field[5]);
		npending++;

		const char *cmd = field[5];
		if (!strcmp(cmd, "-") || skip_command(cmd))
			continue;
		nstarted++;
		spawn(cmd);
	}
	fclose(f);
	restored_at = time(NULL);
	wlr_log(WLR_INFO, "session: restoring %d windows from %d programs", npending, nstarted);
}

static void drop(int i) {
	free(pending[i].app_id);
	free(pending[i].cmd);
	memmove(&pending[i], &pending[i + 1], (npending - i - 1) * sizeof(pending[0]));
	npending--;
}

/* A window just opened: is it one we're bringing back? Called before
 * rules, so a rule still has the last word. */
bool session_place(struct bliss_toplevel *t) {
	if (!npending)
		return false;
	if (time(NULL) - restored_at > PLACE_SECONDS) {
		while (npending)
			drop(npending - 1);
		return false;
	}
	const char *app = toplevel_app_id(t);
	if (!app || toplevel_is_transient(t))
		return false;
	for (int i = 0; i < npending; i++) {
		struct entry *e = &pending[i];
		if (strcmp(e->app_id, app))
			continue;
		t->workspace = e->workspace;
		t->floating = e->floating;
		t->fullscreen = e->fullscreen;
		if (e->floating && t->output && e->box.width > 0 && e->box.height > 0) {
			struct wlr_box u = t->output->usable;
			t->float_geom = (struct wlr_box){u.x + e->box.x, u.y + e->box.y,
				e->box.width, e->box.height};
			t->float_set = true;
		}
		drop(i);
		return true;
	}
	return false;
}
