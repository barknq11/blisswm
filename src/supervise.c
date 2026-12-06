/*
 * exec lines are watched: when one crashes, blisswm starts it again after a
 * moment, so a bar or notification daemon that dies comes back on its own.
 *
 * Only crashes count: a clean exit, or a kill someone asked for (SIGTERM,
 * SIGINT, SIGHUP, SIGKILL, as pkill sends), leaves it gone. Something that
 * crashes three times in a row, each within seconds of starting, is given up
 * on, with a line in the log.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "blisswm.h"

#define MAX_WATCHED 32
#define FAST_SECONDS 10	/* a crash sooner than this after starting is "fast" */
#define MAX_FAST 3		/* fast crashes in a row before giving up */

struct watched {
	char *cmd;
	volatile pid_t pid;		/* written by the SIGCHLD handler too */
	volatile int status;
	volatile sig_atomic_t exited;
	time_t started;
	int fast;
	bool pending;			/* restart timer running */
};

static struct watched watched[MAX_WATCHED];
static int nwatched;
static int wake_pipe[2] = {-1, -1};
static struct wl_event_source *pipe_source, *restart_timer;
static bool stopping;

static time_t now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static void start(struct watched *w) {
	/* Hold SIGCHLD until the pid is stored, so a child that dies at once
	 * is still recognised by the handler */
	sigset_t chld, old;
	sigemptyset(&chld);
	sigaddset(&chld, SIGCHLD);
	sigprocmask(SIG_BLOCK, &chld, &old);
	w->exited = 0;
	w->pid = spawn(w->cmd);
	sigprocmask(SIG_SETMASK, &old, NULL);
	w->started = now();
}

void supervise_spawn(const char *cmd) {
	if (nwatched == MAX_WATCHED || wake_pipe[1] < 0) {
		spawn(cmd);
		return;
	}
	struct watched *w = &watched[nwatched++];
	w->cmd = strdup(cmd);
	if (!w->cmd)
		abort();
	start(w);
}

/* From the SIGCHLD handler: only async-signal-safe work here */
void supervise_child_exited(pid_t pid, int status) {
	for (int i = 0; i < nwatched; i++) {
		if (watched[i].pid != pid || pid <= 0)
			continue;
		watched[i].status = status;
		watched[i].pid = 0;
		watched[i].exited = 1;
		int saved = errno;
		ssize_t r = write(wake_pipe[1], "x", 1);
		(void)r;
		errno = saved;
		return;
	}
}

static bool deliberate(int sig) {
	return sig == SIGTERM || sig == SIGINT || sig == SIGHUP || sig == SIGKILL;
}

static bool crashed(int status) {
	if (WIFSIGNALED(status))
		return !deliberate(WTERMSIG(status));
	if (!WIFEXITED(status))
		return false;
	int code = WEXITSTATUS(status);
	/* 0: done. 127: no such command, starting it again won't help.
	 * 128+n: sh -c reporting its child was killed by signal n. */
	if (code == 0 || code == 127)
		return false;
	if (code > 128)
		return !deliberate(code - 128);
	return true;
}

static void arm_timer(void) {
	/* One timer for everything waiting: a second after a crash, a little
	 * longer after each fast one in a row */
	int wait = 0;
	for (int i = 0; i < nwatched; i++) {
		int w = watched[i].fast > 1 ? watched[i].fast : 1;
		if (watched[i].pending && (!wait || w < wait))
			wait = w;
	}
	if (wait)
		wl_event_source_timer_update(restart_timer, wait * 1000);
}

static int restart_due(void *data) {
	for (int i = 0; i < nwatched; i++) {
		struct watched *w = &watched[i];
		if (!w->pending || stopping)
			continue;
		w->pending = false;
		wlr_log(WLR_INFO, "restarting `%s`", w->cmd);
		start(w);
	}
	return 0;
}

static int handle_exits(int fd, uint32_t mask, void *data) {
	char buf[64];
	while (read(fd, buf, sizeof(buf)) > 0)
		;
	for (int i = 0; i < nwatched; i++) {
		struct watched *w = &watched[i];
		if (!w->exited)
			continue;
		w->exited = 0;
		int status = w->status;
		if (stopping || !crashed(status))
			continue;

		if (now() - w->started < FAST_SECONDS)
			w->fast++;
		else
			w->fast = 0;
		int sig = WIFSIGNALED(status) ? WTERMSIG(status) :
			WEXITSTATUS(status) > 128 ? WEXITSTATUS(status) - 128 : 0;
		if (sig)
			wlr_log(WLR_ERROR, "`%s` crashed (%s)", w->cmd, strsignal(sig));
		else
			wlr_log(WLR_ERROR, "`%s` exited with %d", w->cmd, WEXITSTATUS(status));
		if (w->fast >= MAX_FAST) {
			wlr_log(WLR_ERROR, "`%s` keeps crashing, not restarting it again", w->cmd);
			continue;
		}
		w->pending = true;
	}
	arm_timer();
	return 0;
}

void supervise_init(void) {
	if (pipe(wake_pipe) < 0) {
		wlr_log_errno(WLR_ERROR, "no pipe, crashed programs won't be restarted");
		wake_pipe[0] = wake_pipe[1] = -1;
		return;
	}
	for (int i = 0; i < 2; i++) {
		fcntl(wake_pipe[i], F_SETFD, FD_CLOEXEC);
		fcntl(wake_pipe[i], F_SETFL, O_NONBLOCK);
	}
	pipe_source = wl_event_loop_add_fd(server.event_loop, wake_pipe[0],
		WL_EVENT_READABLE, handle_exits, NULL);
	restart_timer = wl_event_loop_add_timer(server.event_loop, restart_due, NULL);
}

/* Before the clients go: their exits now are the session ending */
void supervise_stop(void) {
	stopping = true;
}

void supervise_finish(void) {
	if (pipe_source)
		wl_event_source_remove(pipe_source);
	if (restart_timer)
		wl_event_source_remove(restart_timer);
	pipe_source = restart_timer = NULL;
}
