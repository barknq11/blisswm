#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common/icon.h"
#include "launch.h"

/* Apps from their .desktop files, the way the spec finds them: the user's
 * directory first, then $XDG_DATA_DIRS; the first file with a given id
 * wins, so a copy in ~/.local/share/applications overrides the system one.
 *
 * Ranking: how well the query matches the name (then the generic name and
 * keywords), plus how often you've launched it, so your usual apps rise. */

/* ---- reading desktop files ---- */

static bool listed_in(const char *list, const char *desktop) {
	if (!list || !desktop)
		return false;
	char *copy = strdup(list);
	bool found = false;
	for (char *save, *t = strtok_r(copy, ";", &save); t; t = strtok_r(NULL, ";", &save))
		if (!strcasecmp(t, desktop))
			found = true;
	free(copy);
	return found;
}

/* TryExec: hide apps whose program isn't installed */
static bool program_exists(const char *prog) {
	if (prog[0] == '/')
		return access(prog, X_OK) == 0;
	const char *path = getenv("PATH");
	char *copy = strdup(path ? path : "/usr/bin:/bin");
	bool found = false;
	for (char *save, *d = strtok_r(copy, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
		char full[1024];
		snprintf(full, sizeof(full), "%s/%s", d, prog);
		found = access(full, X_OK) == 0;
	}
	free(copy);
	return found;
}

static bool known(const char *id) {
	for (int i = 0; i < L.napps; i++)
		if (!strcmp(L.apps[i].id, id))
			return true;
	return false;
}

/* Parse one file's [Desktop Entry]; ids already seen are left alone, but
 * a hidden one still claims its id so a system copy can't come back */
static void read_entry(const char *path, const char *id) {
	if (known(id))
		return;
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	char line[4096];
	bool in_entry = false, hidden = false, terminal = false, app_type = false;
	char *name = NULL, *generic = NULL, *keywords = NULL, *exec = NULL, *icon = NULL;
	char *only = NULL, *not = NULL, *tryexec = NULL;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '[') {
			in_entry = !strcmp(line, "[Desktop Entry]");
			continue;
		}
		if (!in_entry)
			continue;
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		char *k = line, *v = eq + 1;
		/* Trim the spaces some files put around '=' */
		for (char *e = k + strlen(k); e > k && isspace((unsigned char)e[-1]); e--)
			e[-1] = '\0';
		while (isspace((unsigned char)*v))
			v++;
		if (!strcmp(k, "Name") && !name)
			name = strdup(v);
		else if (!strcmp(k, "GenericName") && !generic)
			generic = strdup(v);
		else if (!strcmp(k, "Keywords") && !keywords)
			keywords = strdup(v);
		else if (!strcmp(k, "Exec") && !exec)
			exec = strdup(v);
		else if (!strcmp(k, "Icon") && !icon)
			icon = strdup(v);
		else if (!strcmp(k, "TryExec") && !tryexec)
			tryexec = strdup(v);
		else if (!strcmp(k, "OnlyShowIn"))
			only = strdup(v);
		else if (!strcmp(k, "NotShowIn"))
			not = strdup(v);
		else if (!strcmp(k, "Type"))
			app_type = !strcmp(v, "Application");
		else if ((!strcmp(k, "NoDisplay") || !strcmp(k, "Hidden")) && !strcmp(v, "true"))
			hidden = true;
		else if (!strcmp(k, "Terminal"))
			terminal = !strcmp(v, "true");
	}
	fclose(f);

	const char *desktop = getenv("XDG_CURRENT_DESKTOP");
	if (only && !listed_in(only, desktop))
		hidden = true;
	if (not && listed_in(not, desktop))
		hidden = true;
	if (tryexec && !program_exists(tryexec))
		hidden = true;
	if (!app_type || !name || !exec)
		hidden = true;

	struct app *grown = realloc(L.apps, (L.napps + 1) * sizeof(*grown));
	if (grown) {
		L.apps = grown;
		L.apps[L.napps++] = (struct app){
			.id = strdup(id),
			.name = hidden ? NULL : name,
			.generic = hidden ? NULL : generic,
			.keywords = hidden ? NULL : keywords,
			.exec = hidden ? NULL : exec,
			.icon_name = hidden ? NULL : icon,
			.terminal = terminal,
		};
		if (!hidden)
			name = generic = keywords = exec = icon = NULL;
	}
	free(name);
	free(generic);
	free(keywords);
	free(exec);
	free(icon);
	free(only);
	free(not);
	free(tryexec);
}

/* Ids are the path under applications/ with '/' as '-' */
static void scan(const char *dir, const char *prefix, int depth) {
	DIR *d = opendir(dir);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		char path[1024], id[512];
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		snprintf(id, sizeof(id), "%s%s", prefix, e->d_name);
		size_t len = strlen(e->d_name);
		if (e->d_type == DT_DIR && depth < 2) {
			char sub[512];
			snprintf(sub, sizeof(sub), "%s%s-", prefix, e->d_name);
			scan(path, sub, depth + 1);
		} else if (len > 8 && !strcmp(e->d_name + len - 8, ".desktop")) {
			read_entry(path, id);
		}
	}
	closedir(d);
}

/* ---- history: how often each app was launched ---- */

static void history_path(char *out, size_t len) {
	const char *state = getenv("XDG_STATE_HOME");
	const char *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/launch-history", state);
	else
		snprintf(out, len, "%s/.local/state/blisswm/launch-history", home ? home : "/tmp");
}

static void history_load(void) {
	char path[1024];
	history_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	char id[512];
	int count;
	while (fscanf(f, "%d %511s", &count, id) == 2)
		for (int i = 0; i < L.napps; i++)
			if (!strcmp(L.apps[i].id, id))
				L.apps[i].launches = count;
	fclose(f);
}

static void history_save(void) {
	char path[1024], tmp[1100];
	history_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	for (int i = 0; i < L.napps; i++)
		if (L.apps[i].launches > 0)
			fprintf(f, "%d %s\n", L.apps[i].launches, L.apps[i].id);
	fclose(f);
	rename(tmp, path);
}

void apps_load(void) {
	const char *home = getenv("HOME");
	const char *data_home = getenv("XDG_DATA_HOME");
	char dir[1024];
	if (data_home && *data_home)
		snprintf(dir, sizeof(dir), "%s/applications", data_home);
	else
		snprintf(dir, sizeof(dir), "%s/.local/share/applications", home ? home : "");
	scan(dir, "", 0);
	const char *dirs = getenv("XDG_DATA_DIRS");
	char *copy = strdup(dirs && *dirs ? dirs : "/usr/local/share:/usr/share");
	for (char *save, *d = strtok_r(copy, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
		snprintf(dir, sizeof(dir), "%s/applications", d);
		scan(dir, "", 0);
	}
	free(copy);
	history_load();
}

void apps_free(void) {
	for (int i = 0; i < L.napps; i++) {
		struct app *a = &L.apps[i];
		free(a->id);
		free(a->name);
		free(a->generic);
		free(a->keywords);
		free(a->exec);
		free(a->icon_name);
		if (a->icon)
			cairo_surface_destroy(a->icon);
	}
	free(L.apps);
	L.apps = NULL;
	L.napps = 0;
}

cairo_surface_t *app_icon(struct app *a) {
	if (!a->icon_tried) {
		a->icon_tried = true;
		a->icon = icon_load_name(a->icon_name, NULL, ICON_SIZE * L.scale);
		if (!a->icon)
			a->icon = icon_load_name("application-x-executable", NULL, ICON_SIZE * L.scale);
	}
	return a->icon;
}

/* ---- matching ---- */

/* How well `q` matches `text`, case-insensitively: a prefix beats the start
 * of a word, which beats anywhere inside, which beats the letters in order
 * with gaps. -1 for no match. */
static int match(const char *q, const char *text) {
	if (!text || !*q)
		return -1;
	size_t qlen = strlen(q), tlen = strlen(text);
	if (!strncasecmp(text, q, qlen))
		return 1000 - (int)(tlen > 200 ? 200 : tlen);
	const char *hit = strcasestr(text, q);
	if (hit) {
		bool word = !isalnum((unsigned char)hit[-1]);
		return (word ? 800 : 600) - (int)(hit - text);
	}
	/* Subsequence: "ffx" finds "Firefox"; fewer gaps score higher */
	int gaps = 0;
	const char *t = text;
	for (const char *p = q; *p; p++) {
		const char *found = NULL;
		for (const char *s = t; *s; s++) {
			if (tolower((unsigned char)*s) == tolower((unsigned char)*p)) {
				found = s;
				break;
			}
		}
		if (!found)
			return -1;
		gaps += found - t;
		t = found + 1;
	}
	return 300 - (gaps > 250 ? 250 : gaps);
}

static int compare(const void *a, const void *b) {
	const struct result *x = a, *y = b;
	if (x->score != y->score)
		return y->score - x->score;
	if (x->app && y->app)
		return strcasecmp(x->app->name, y->app->name);
	return 0;
}

static bool is_math(const char *q, double *value) {
	/* Needs a digit and an operator, so "2" or "x" stay app searches */
	bool digit = false, op = false;
	for (const char *p = q; *p; p++) {
		if (isdigit((unsigned char)*p))
			digit = true;
		else if (strchr("+-*/^%()", *p))
			op = true;
		else if (!strchr(" .,", *p))
			return false;
	}
	return digit && op && math_eval(q, value);
}

void results_update(void) {
	L.nresults = 0;
	L.selected = L.scroll = 0;
	L.math[0] = '\0';
	L.armed = -1;
	const char *q = L.query;
	while (*q == ' ')
		q++;
	if (L.mode == MODE_SECRET) {
		launch_redraw();
		return;
	}
	if (L.mode != MODE_APPS) {
		modes_results(q);
		launch_redraw();
		return;
	}

	/* "> command" runs it */
	if (q[0] == '>') {
		L.results[L.nresults++] = (struct result){.kind = RESULT_RUN};
		launch_redraw();
		return;
	}
	double value;
	if (is_math(q, &value)) {
		if (value == (long long)value && value < 1e15 && value > -1e15)
			snprintf(L.math, sizeof(L.math), "%lld", (long long)value);
		else
			snprintf(L.math, sizeof(L.math), "%.10g", value);
		L.results[L.nresults++] = (struct result){.kind = RESULT_MATH};
	}

	struct result all[2048];
	int n = 0;
	for (int i = 0; i < L.napps && n < 2048; i++) {
		struct app *a = &L.apps[i];
		if (!a->name)
			continue;
		int score;
		if (!*q) {
			score = 0;
		} else {
			int s = match(q, a->name);
			int g = match(q, a->generic);
			int k = match(q, a->keywords);
			/* Matching the program name helps with "nvim", "steam" */
			const char *base = a->exec ? strrchr(a->exec, '/') : NULL;
			int e = match(q, base ? base + 1 : a->exec);
			score = s;
			if (g >= 0 && g * 6 / 10 > score)
				score = g * 6 / 10;
			if (k >= 0 && k * 5 / 10 > score)
				score = k * 5 / 10;
			if (e >= 0 && e * 5 / 10 > score)
				score = e * 5 / 10;
			if (score < 0)
				continue;
		}
		/* Each launch is worth a bit, up to a point */
		score += (a->launches > 50 ? 50 : a->launches) * 8;
		all[n++] = (struct result){.kind = RESULT_APP, .app = a, .score = score};
	}
	qsort(all, n, sizeof(all[0]), compare);
	for (int i = 0; i < n && L.nresults < MAX_RESULTS; i++)
		L.results[L.nresults++] = all[i];
	launch_redraw();
}

/* ---- launching ---- */

/* Drop field codes (%f %U ...); "%%" is a percent sign */
static char *exec_command(const char *exec) {
	char *out = malloc(strlen(exec) + 1), *o = out;
	for (const char *p = exec; *p; p++) {
		if (*p == '%' && p[1]) {
			if (p[1] == '%')
				*o++ = '%';
			p++;
			continue;
		}
		*o++ = *p;
	}
	*o = '\0';
	return out;
}

static void run(const char *command) {
	pid_t pid = fork();
	if (pid == 0) {
		/* On its own: it outlives us, and doesn't get our signals */
		setsid();
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		const char *home = getenv("HOME");
		if (home && chdir(home) < 0) {
			/* stay where we are */
		}
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, STDIN_FILENO);
			dup2(null, STDOUT_FILENO);
			dup2(null, STDERR_FILENO);
		}
		execl("/bin/sh", "sh", "-c", command, (char *)NULL);
		_exit(127);
	}
}

void result_activate(int index) {
	if (index < 0 || index >= L.nresults)
		return;
	struct result *r = &L.results[index];
	if (r->kind == RESULT_POWER || r->kind == RESULT_CLIP || r->kind == RESULT_KEY) {
		if (!modes_activate(r))
			return;
	} else if (r->kind == RESULT_RUN) {
		const char *cmd = L.query;
		while (*cmd == ' ' || *cmd == '>')
			cmd++;
		if (*cmd)
			run(cmd);
	} else if (r->kind == RESULT_MATH) {
		/* The answer to the clipboard */
		char cmd[128];
		snprintf(cmd, sizeof(cmd), "wl-copy -- '%s'", L.math);
		run(cmd);
	} else {
		struct app *a = r->app;
		char *cmd = exec_command(a->exec);
		if (a->terminal) {
			const char *term = getenv("TERMINAL");
			char *wrapped;
			if (asprintf(&wrapped, "%s -e %s", term && *term ? term : "alacritty", cmd) >= 0) {
				free(cmd);
				cmd = wrapped;
			}
		}
		run(cmd);
		free(cmd);
		a->launches++;
		history_save();
	}
	launch_quit();
}
