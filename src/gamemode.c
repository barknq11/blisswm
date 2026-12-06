/*
 * GameMode, by itself: while a game is fullscreen, Feral's gamemoded gets
 * it registered (performance CPU governor, higher priority, whatever its
 * config says), and it's let go when the game closes or leaves fullscreen.
 * No gamemoderun in every launch option.
 *
 * A game here is a fullscreen X11 window (Proton and most native games run
 * through Xwayland) or a Steam game's own window; a fullscreen browser video
 * isn't one. Nothing happens if gamemoded isn't installed: D-Bus just
 * doesn't find it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "blisswm.h"

#define MAX_GAMES 8

static pid_t registered[MAX_GAMES];
static int nregistered;

static bool is_game(struct bliss_toplevel *t) {
	if (!t->mapped || t->unmanaged || !t->fullscreen)
		return false;
	const char *app = toplevel_app_id(t);
	return t->x11 || (app && !strncmp(app, "steam_app_", 10));
}

static void call(const char *method, pid_t pid) {
	char cmd[384];
	snprintf(cmd, sizeof(cmd),
		"gdbus call --session --dest com.feralinteractive.GameMode "
		"--object-path /com/feralinteractive/GameMode "
		"--method com.feralinteractive.GameMode.%s %d %d >/dev/null 2>&1",
		method, (int)getpid(), (int)pid);
	spawn(cmd);
}

/* After anything that may have changed which windows are fullscreen */
void gamemode_update(void) {
	/* Only for a real login: a nested or headless blisswm would turn on
	 * the real machine's GameMode (BLISSWM_GAMEMODE=1 for tests) */
	if (!config.gamemode || (!server.session && !getenv("BLISSWM_GAMEMODE")))
		return;
	/* Games that are fullscreen now and not yet registered */
	struct bliss_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link) {
		if (!is_game(t))
			continue;
		pid_t pid = toplevel_pid(t);
		if (pid <= 0)
			continue;
		bool known = false;
		for (int i = 0; i < nregistered && !known; i++)
			known = registered[i] == pid;
		if (!known && nregistered < MAX_GAMES) {
			registered[nregistered++] = pid;
			call("RegisterGameByPID", pid);
		}
	}
	/* Registered ones with no fullscreen window left */
	for (int i = 0; i < nregistered;) {
		bool still = false;
		wl_list_for_each(t, &server.toplevels, link)
			if (is_game(t) && toplevel_pid(t) == registered[i])
				still = true;
		if (still) {
			i++;
			continue;
		}
		call("UnregisterGameByPID", registered[i]);
		registered[i] = registered[--nregistered];
	}
}

/* Logging out: let go of everything */
void gamemode_finish(void) {
	for (int i = 0; i < nregistered; i++)
		call("UnregisterGameByPID", registered[i]);
	nregistered = 0;
}
