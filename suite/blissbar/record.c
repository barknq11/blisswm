#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"

/* A screen recording in progress (blissshot record): a red dot and how
 * long it's been going, and the mic, in the bar only while it runs.
 * blissshot keeps a small state file in the runtime dir; we watch for it.
 * Click the dot to stop, the mic to mute or unmute it in the recording. */

#define STATE "blissshot-recording"

static int inotify_fd = -1, tick_fd = -1;
static struct {
	bool on, mic;
	pid_t recorder;
	long started;
} rec;

static void arm(bool on) {
	struct itimerspec spec = {0};
	if (on)
		spec.it_value.tv_sec = spec.it_interval.tv_sec = 1;
	timerfd_settime(tick_fd, 0, &spec, NULL);
}

static void read_state(void) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char path[1024];
	snprintf(path, sizeof(path), "%s/" STATE, dir ? dir : "/tmp");
	bool was = rec.on;
	rec.on = false;
	FILE *f = fopen(path, "r");
	if (f) {
		int pid, loop, mic;
		if (fscanf(f, "%d %d %ld %d", &pid, &loop, &rec.started, &mic) == 4) {
			rec.recorder = pid;
			rec.mic = mic;
			rec.on = pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
		}
		fclose(f);
	}
	if (rec.on != was)
		arm(rec.on);
	bar_redraw();
}

int record_init(void) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (inotify_fd >= 0 && dir)
		inotify_add_watch(inotify_fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE |
			IN_MOVED_FROM);
	read_state();
	return inotify_fd;
}

int record_tick_fd(void) {
	return tick_fd;
}

/* Something changed in the runtime dir: ours? */
void record_readable(void) {
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	bool ours = false;
	ssize_t n;
	while ((n = read(inotify_fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct inotify_event *e = (struct inotify_event *)p;
			if (e->len && !strcmp(e->name, STATE))
				ours = true;
			p += sizeof(*e) + e->len;
		}
	}
	if (ours)
		read_state();
}

/* Every second while recording: the time moves on, and a recorder that
 * died takes its dot with it */
void record_tick(void) {
	uint64_t expirations;
	if (read(tick_fd, &expirations, sizeof(expirations)) < 0)
		return;
	if (rec.on && kill(rec.recorder, 0) != 0 && errno != EPERM) {
		rec.on = false;
		arm(false);
	}
	bar_redraw();
}

bool record_visible(bool *mic, char *label, size_t len) {
	if (!rec.on)
		return false;
	long s = time(NULL) - rec.started;
	if (s < 0)
		s = 0;
	if (s >= 3600)
		snprintf(label, len, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
	else
		snprintf(label, len, "%02ld:%02ld", s / 60, s % 60);
	*mic = rec.mic;
	return true;
}
