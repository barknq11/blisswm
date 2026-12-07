/*
 * The first few minutes on blisswm: a terminal key that works whichever
 * terminal is installed, a word when a bind's program is missing instead of
 * nothing at all, and one welcome note on the very first login.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "blisswm.h"

/* A desktop notification, `delay` seconds from now, without waiting for it */
static void notify(unsigned delay, const char *icon, const char *summary, const char *body) {
	pid_t pid = fork();
	if (pid != 0) {
		if (pid < 0)
			wlr_log_errno(WLR_ERROR, "fork failed");
		return;
	}
	setsid();
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	signal(SIGPIPE, SIG_DFL);
	if (delay)
		sleep(delay);
	execlp("notify-send", "notify-send", "-a", "blisswm", "-i", icon,
		summary, body, (char *)NULL);
	_exit(127);
}

/* Can sh find `name`? A path is checked as it is, ~/ against $HOME */
static bool program_exists(const char *name) {
	char path[4096];
	struct stat st;
	if (name[0] == '~' && name[1] == '/') {
		const char *home = getenv("HOME");
		snprintf(path, sizeof(path), "%s%s", home ? home : "", name + 1);
		return access(path, X_OK) == 0;
	}
	if (strchr(name, '/'))
		return access(name, X_OK) == 0;
	const char *env = getenv("PATH");
	char *dirs = strdup(env ? env : "/usr/local/bin:/usr/bin:/bin");
	bool found = false;
	for (char *save, *d = strtok_r(dirs, ":", &save); d && !found;
			d = strtok_r(NULL, ":", &save)) {
		snprintf(path, sizeof(path), "%s/%s", *d ? d : ".", name);
		found = stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
	}
	free(dirs);
	return found;
}

/* Terminals, roughly from the most to the least likely to be wanted */
static const char *const terminals[] = {
	"alacritty", "foot", "kitty", "wezterm", "ghostty", "konsole",
	"gnome-terminal", "kgx", "ptyxis", "xfce4-terminal", "tilix",
	"terminator", "lxterminal", "st", "urxvt", "xterm", NULL,
};

static bool is_terminal(const char *name) {
	for (int i = 0; terminals[i]; i++)
		if (!strcmp(name, terminals[i]))
			return true;
	return false;
}

/* The first word sh will run, or NULL when the command is shell code we
 * shouldn't second-guess (variables, pipes, an `if`) */
static char *first_program(const char *cmd) {
	size_t n = strcspn(cmd, " \t");
	if (!n || strpbrk(cmd, "|;&<>$`(){}") || memchr(cmd, '=', n))
		return NULL;
	return strndup(cmd, n);
}

static void tell_missing(const char *prog) {
	char body[512];
	snprintf(body, sizeof(body), "%s isn't installed, or isn't in PATH. "
		"Install it, or change the bind in your config.", prog);
	notify(0, "dialog-warning", "Nothing to run", body);
	wlr_log(WLR_ERROR, "spawn: '%s' not found", prog);
}

bool spawn_command(const char *cmd) {
	char *prog = first_program(cmd);
	if (!prog || program_exists(prog)) {
		free(prog);
		spawn(cmd);
		return true;
	}

	/* A terminal that isn't installed: open one that is. Only a bare one:
	 * other terminals spell their options differently. */
	if (is_terminal(prog) && cmd[strlen(prog)] == '\0') {
		const char *other = program_exists("xdg-terminal-exec") ? "xdg-terminal-exec" : NULL;
		for (int i = 0; !other && terminals[i]; i++)
			if (program_exists(terminals[i]))
				other = terminals[i];
		if (other) {
			spawn(other);
			static bool told;
			if (!told) {
				told = true;
				char body[512];
				snprintf(body, sizeof(body), "%s isn't installed, so this opened %s. "
					"Settings › Default apps picks the terminal for good.", prog, other);
				notify(0, "utilities-terminal", "Opened another terminal", body);
			}
			free(prog);
			return true;
		}
		char body[512];
		snprintf(body, sizeof(body), "%s isn't installed, and no other terminal is. "
			"Install one (alacritty, foot or kitty, say) from your package manager.", prog);
		notify(0, "dialog-warning", "No terminal to open", body);
		free(prog);
		return false;
	}

	tell_missing(prog);
	free(prog);
	return false;
}

bool command_missing(const char *cmd) {
	char *prog = first_program(cmd);
	bool missing = prog && !program_exists(prog);
	if (missing)
		tell_missing(prog);
	free(prog);
	return missing;
}

/* ---- the welcome ---- */

static void state_path(char *out, size_t len, const char *file) {
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/%s", state, file);
	else
		snprintf(out, len, "%s/.local/state/blisswm/%s", home ? home : "/tmp", file);
}

/* "Mod+slash" as you'd say it: "Super+/" */
static void key_name(const char *keys, char *out, size_t len) {
	static const struct { const char *from, *to; } names[] = {
		{"Mod", "Super"}, {"slash", "/"}, {"comma", ","}, {"period", "."},
		{"Return", "Enter"}, {"grave", "`"}, {"space", "Space"},
	};
	out[0] = '\0';
	char *copy = strdup(keys);
	for (char *save, *part = strtok_r(copy, "+", &save); part;
			part = strtok_r(NULL, "+", &save)) {
		const char *word = part;
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
			if (!strcasecmp(part, names[i].from))
				word = names[i].to;
		if (out[0])
			strncat(out, "+", len - strlen(out) - 1);
		strncat(out, word, len - strlen(out) - 1);
	}
	free(copy);
}

/* The keys of the first bind that runs exactly `command` */
static const char *keys_for(const char *command) {
	for (size_t i = 0; i < config.nbinds; i++) {
		struct bliss_bind *b = &config.binds[i];
		if (b->keys && !b->line_command && b->sym != XKB_KEY_NoSymbol &&
				!strcmp(b->command, command))
			return b->keys;
	}
	return NULL;
}

void firstrun_welcome(void) {
	/* Only a real login: not a blisswm in a window or a headless test */
#ifndef BLISSWM_TEST
	if (!server.session)
		return;
#endif
	char marker[1024], session[1024];
	state_path(marker, sizeof(marker), "welcomed");
	if (access(marker, F_OK) == 0)
		return;
	/* Someone who used blisswm before this note existed has a saved session:
	 * they know their way round, so just remember not to say it */
	state_path(session, sizeof(session), "session");
	bool new_here = access(session, F_OK) != 0;

	char dir[1024];
	snprintf(dir, sizeof(dir), "%s", marker);
	for (char *p = dir + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(dir, 0755);
			*p = '/';
		}
	}
	FILE *f = fopen(marker, "w");
	if (f)
		fclose(f);
	if (!new_here)
		return;

	static const struct { const char *command, *what; } tips[] = {
		{"spawn blisslaunch --keys", "every shortcut"},
		{"spawn blisslaunch", "your apps"},
		{"spawn blisssettings", "Settings"},
	};
	char body[1024] = "", key[64], line[160];
	for (size_t i = 0; i < sizeof(tips) / sizeof(tips[0]); i++) {
		const char *keys = keys_for(tips[i].command);
		if (!keys)
			continue;
		key_name(keys, key, sizeof(key));
		snprintf(line, sizeof(line), "%s%s  %s", body[0] ? "\n" : "", key, tips[i].what);
		strncat(body, line, sizeof(body) - strlen(body) - 1);
	}
	if (!body[0])
		return;
	/* A moment's wait, so the notifier started by the config is up */
	notify(3, "preferences-desktop", "Welcome to blisswm", body);
}
