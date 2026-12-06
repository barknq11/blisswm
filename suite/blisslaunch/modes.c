#define _GNU_SOURCE /* strcasestr */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common/ipc.h"
#include "../common/json.h"
#include "../common/power.h"
#include "launch.h"

/* The launcher's other faces. `--power`: lock, suspend, log out,
 * reboot, shut down; the ones you can't take back want Enter twice.
 * `--clipboard`: cliphist's history, newest first; Enter copies one back,
 * Shift+Delete forgets it. `--keys`: every bind in the config, as written;
 * Enter runs one. Typing filters them all. */

#define MAX_CLIPS 500

static char *clips[MAX_CLIPS]; /* cliphist's lines: "id\tpreview" */
static int nclips;

static void load_clips(void) {
	FILE *f = popen("cliphist list 2>/dev/null", "r");
	if (!f)
		return;
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	while (nclips < MAX_CLIPS && (n = getline(&line, &cap, f)) > 0) {
		if (line[n - 1] == '\n')
			line[--n] = '\0';
		if (strchr(line, '\t'))
			clips[nclips++] = strdup(line);
	}
	free(line);
	pclose(f);
}

/* ---- --keys: blisswm's binds ---- */

#define MAX_KEYS 256

static struct {
	char *keys, *command;
	bool runnable;
} binds[MAX_KEYS];
static int nbinds;

/* "Mod" is Super in a real session: say so */
static char *pretty_keys(const char *keys) {
	char out[256] = "";
	const char *p = keys;
	while (*p) {
		const char *plus = strchr(p, '+');
		size_t n = plus ? (size_t)(plus - p) : strlen(p);
		if (n == 3 && !strncmp(p, "Mod", 3))
			strncat(out, "Super", sizeof(out) - strlen(out) - 1);
		else
			strncat(out, p, n < sizeof(out) - strlen(out) - 1 ? n : sizeof(out) - strlen(out) - 1);
		if (!plus)
			break;
		strncat(out, " + ", sizeof(out) - strlen(out) - 1);
		p = plus + 1;
	}
	return strdup(out);
}

static void load_binds(void) {
	struct json *reply = bliss_request("get binds");
	struct json *list = json_get(reply, "result");
	for (size_t i = 0; i < json_len(list) && nbinds < MAX_KEYS; i++) {
		struct json *b = json_at(list, i);
		binds[nbinds].keys = pretty_keys(json_str(json_get(b, "keys"), "?"));
		binds[nbinds].command = strdup(json_str(json_get(b, "command"), ""));
		binds[nbinds].runnable = json_bool(json_get(b, "runnable"), false);
		nbinds++;
	}
	json_free(reply);
}

void key_text(int index, const char **keys, const char **command, bool *runnable) {
	*keys = binds[index].keys;
	*command = binds[index].command;
	*runnable = binds[index].runnable;
}

void modes_load(void) {
	if (L.mode == MODE_CLIPBOARD)
		load_clips();
	else if (L.mode == MODE_KEYS)
		load_binds();
}

void modes_free(void) {
	for (int i = 0; i < nclips; i++)
		free(clips[i]);
	nclips = 0;
	for (int i = 0; i < nbinds; i++) {
		free(binds[i].keys);
		free(binds[i].command);
	}
	nbinds = 0;
}

/* What a clip shows: its preview, on one line */
const char *clip_text(int index, char *out, size_t len) {
	const char *tab = strchr(clips[index], '\t');
	snprintf(out, len, "%s", tab ? tab + 1 : clips[index]);
	for (char *p = out; *p; p++)
		if ((unsigned char)*p < 0x20)
			*p = ' ';
	return out;
}

bool clip_is_image(int index) {
	const char *tab = strchr(clips[index], '\t');
	return tab && !strncmp(tab + 1, "[[ binary data", 14);
}

void modes_results(const char *q) {
	if (L.mode == MODE_KEYS) {
		for (int i = 0; i < nbinds && L.nresults < MAX_RESULTS; i++)
			if (!*q || strcasestr(binds[i].keys, q) || strcasestr(binds[i].command, q))
				L.results[L.nresults++] = (struct result){.kind = RESULT_KEY, .index = i};
	} else if (L.mode == MODE_POWER) {
		for (int i = 0; i < POWER_ACTIONS && L.nresults < MAX_RESULTS; i++)
			if (!*q || strcasestr(power_actions[i].label, q))
				L.results[L.nresults++] = (struct result){.kind = RESULT_POWER, .index = i};
	} else {
		for (int i = 0; i < nclips && L.nresults < MAX_RESULTS; i++) {
			const char *tab = strchr(clips[i], '\t');
			if (!*q || strcasestr(tab ? tab + 1 : clips[i], q))
				L.results[L.nresults++] = (struct result){.kind = RESULT_CLIP, .index = i};
		}
	}
}

/* sh -c with the line as $1 on cliphist's stdin, so nothing needs quoting */
static void run_with_line(const char *script, const char *line) {
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, STDIN_FILENO);
			dup2(null, STDOUT_FILENO);
			dup2(null, STDERR_FILENO);
		}
		execl("/bin/sh", "sh", "-c", script, "sh", line, (char *)NULL);
		_exit(127);
	}
}

/* Enter on a power or clipboard row. Returns false if it's waiting for a
 * second Enter. */
bool modes_activate(struct result *r) {
	if (r->kind == RESULT_KEY) {
		/* A range (Mod+1..9) can't run as it stands: stay open */
		if (!binds[r->index].runnable)
			return false;
		snprintf(L.after, sizeof(L.after), "%s", binds[r->index].command);
		return true;
	}
	if (r->kind == RESULT_POWER) {
		const struct power_action *a = &power_actions[r->index];
		if (a->confirm && L.armed != r->index) {
			L.armed = r->index;
			launch_redraw();
			return false;
		}
		run_with_line(a->command, "");
		return true;
	}
	run_with_line("printf '%s\\n' \"$1\" | cliphist decode | wl-copy", clips[r->index]);
	return true;
}

/* Shift+Delete in the clipboard: forget the selected clip */
void modes_delete(int result) {
	if (L.mode != MODE_CLIPBOARD || result < 0 || result >= L.nresults)
		return;
	int index = L.results[result].index;
	run_with_line("printf '%s\\n' \"$1\" | cliphist delete", clips[index]);
	free(clips[index]);
	memmove(&clips[index], &clips[index + 1], (nclips - index - 1) * sizeof(clips[0]));
	nclips--;
	int keep = L.selected;
	results_update();
	if (L.nresults)
		L.selected = keep < L.nresults ? keep : L.nresults - 1;
	if (L.selected >= L.scroll + VISIBLE_ROWS)
		L.scroll = L.selected - VISIBLE_ROWS + 1;
	launch_redraw();
}
