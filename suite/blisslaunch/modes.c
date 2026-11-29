#define _GNU_SOURCE /* strcasestr */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common/power.h"
#include "launch.h"

/* The launcher's other two faces. `--power`: lock, suspend, log out,
 * reboot, shut down; the ones you can't take back want Enter twice.
 * `--clipboard`: cliphist's history, newest first; Enter copies one back,
 * Shift+Delete forgets it. Typing filters both. */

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

void modes_load(void) {
	if (L.mode == MODE_CLIPBOARD)
		load_clips();
}

void modes_free(void) {
	for (int i = 0; i < nclips; i++)
		free(clips[i]);
	nclips = 0;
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
	if (L.mode == MODE_POWER) {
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
