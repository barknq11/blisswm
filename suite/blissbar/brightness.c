#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bar.h"

/* Monitor brightness over DDC/CI with ddcutil.
 *
 * Every ddcutil call takes a quarter of a second or more, so they run in
 * the background, one at a time, and the bar shows the new value at once.
 * Scrolling faster than the monitor keeps up only remembers the latest
 * value: when a write finishes, the next one jumps straight there.
 *
 * Finding the monitor's I2C bus means a scan (NVIDIA's driver doesn't link
 * it in sysfs), so the bus is cached in $XDG_RUNTIME_DIR. */

enum job { JOB_NONE, JOB_DETECT, JOB_GET, JOB_SET };

static enum job running = JOB_NONE;
static int job_fd = -1;
static char out[4096];
static size_t out_len;

static int bus = -1;
static int pending_set = -1; /* value to write once idle, or -1 */
static bool want_get;
static int get_retries;

static void cache_path(char *path, size_t len) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	snprintf(path, len, "%s/blissbar-ddc-bus", dir ? dir : "/tmp");
}

static bool start(enum job job, int value) {
	const char *argv[16];
	char bus_arg[16], value_arg[16];
	int n = 0;
	argv[n++] = "ddcutil";
	if (job == JOB_DETECT) {
		argv[n++] = "detect";
		argv[n++] = "--brief";
	} else {
		snprintf(bus_arg, sizeof(bus_arg), "%d", bus);
		argv[n++] = "--bus";
		argv[n++] = bus_arg;
		argv[n++] = "--noverify";
		argv[n++] = "--sleep-multiplier";
		argv[n++] = "0.4";
		if (job == JOB_GET) {
			argv[n++] = "-t";
			argv[n++] = "getvcp";
			argv[n++] = "10";
		} else {
			snprintf(value_arg, sizeof(value_arg), "%d", value);
			argv[n++] = "setvcp";
			argv[n++] = "10";
			argv[n++] = value_arg;
		}
	}
	argv[n] = NULL;

	int fds[2];
	if (pipe(fds) < 0)
		return false;
	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return false;
	}
	if (pid == 0) {
		dup2(fds[1], STDOUT_FILENO);
		close(fds[0]);
		close(fds[1]);
		int null = open("/dev/null", O_WRONLY);
		if (null >= 0)
			dup2(null, STDERR_FILENO);
		signal(SIGCHLD, SIG_DFL);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(fds[1]);
	job_fd = fds[0];
	fcntl(job_fd, F_SETFL, fcntl(job_fd, F_GETFL) | O_NONBLOCK);
	fcntl(job_fd, F_SETFD, FD_CLOEXEC);
	running = job;
	out_len = 0;
	return true;
}

/* Start whatever is waiting, writes before reads */
static void next(void) {
	if (running != JOB_NONE)
		return;
	if (bus < 0) {
		start(JOB_DETECT, 0);
	} else if (pending_set >= 0) {
		int v = pending_set;
		pending_set = -1;
		start(JOB_SET, v);
	} else if (want_get) {
		want_get = false;
		start(JOB_GET, 0);
	}
}

static void finished(enum job job) {
	out[out_len] = '\0';
	if (job == JOB_DETECT) {
		/* "   I2C bus:  /dev/i2c-6" for the first display */
		char *p = strstr(out, "/dev/i2c-");
		if (!p) {
			bar.bright_ok = false; /* no DDC/CI monitor: hide the module */
			bar_redraw();
			return;
		}
		bus = atoi(p + strlen("/dev/i2c-"));
		char path[256];
		cache_path(path, sizeof(path));
		FILE *f = fopen(path, "w");
		if (f) {
			fprintf(f, "%d\n", bus);
			fclose(f);
		}
	} else if (job == JOB_GET) {
		/* "VCP 10 C 93 100" */
		int cur, max;
		char *p = strstr(out, "VCP 10 C ");
		if (p && sscanf(p, "VCP 10 C %d %d", &cur, &max) == 2 && max > 0) {
			/* NVIDIA's DDC sometimes reads 0 on a cold bus; ask again */
			if (cur == 0 && get_retries++ < 1) {
				want_get = true;
			} else {
				get_retries = 0;
				bar.brightness = cur * 100 / max;
				bar.bright_ok = true;
				bar_redraw();
			}
		} else if (!bar.bright_ok) {
			/* A stale cached bus: scan again, once */
			char path[256];
			cache_path(path, sizeof(path));
			if (unlink(path) == 0) {
				bus = -1;
				want_get = true;
			}
		}
	}
}

int brightness_init(void) {
	char path[256];
	cache_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%d", &bus) != 1)
			bus = -1;
		fclose(f);
	}
	want_get = true;
	next();
	return job_fd;
}

int brightness_fd(void) {
	return job_fd;
}

void brightness_readable(void) {
	ssize_t n;
	while ((n = read(job_fd, out + out_len, sizeof(out) - 1 - out_len)) > 0) {
		out_len += n;
		if (out_len == sizeof(out) - 1)
			out_len = 0; /* far more than ddcutil prints; drop it */
	}
	if (n < 0)
		return; /* more to come */
	/* EOF: the job is done */
	close(job_fd);
	job_fd = -1;
	enum job job = running;
	running = JOB_NONE;
	finished(job);
	next();
}

void brightness_set(int percent) {
	if (!bar.bright_ok)
		return;
	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	bar.brightness = percent;
	bar_redraw();
	pending_set = percent;
	next();
}

/* Read it back, e.g. after the monitor's own buttons changed it */
void brightness_refresh(void) {
	want_get = true;
	next();
}
