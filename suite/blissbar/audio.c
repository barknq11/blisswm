#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bar.h"

/* `pactl subscribe` prints a line for every change; on any sink or server
 * change we ask for the default sink's volume again. pactl talks to both
 * PulseAudio and PipeWire, and keeps libpulse's main loop out of ours. */

static int sub_fd = -1;
static pid_t sub_pid = -1;

static char *read_command(const char *cmd) {
	FILE *f = popen(cmd, "r");
	if (!f)
		return NULL;
	static char buf[1024];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	pclose(f);
	return buf;
}

static void refresh(void) {
	char *out = read_command("pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null");
	/* "Volume: front-left: 26214 /  40% / -23.88 dB, ..." */
	char *pct = out ? strchr(out, '%') : NULL;
	if (!pct) {
		bar.audio_ok = false;
		bar_redraw();
		return;
	}
	char *start = pct;
	while (start > out && start[-1] >= '0' && start[-1] <= '9')
		start--;
	int volume = atoi(start);
	out = read_command("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null");
	bool muted = out && strstr(out, "yes");

	/* Changed by something other than the bar (keys, pavucontrol, an app):
	 * show the OSD. The bar's own changes are already in bar.volume. */
	bool was_ok = bar.audio_ok;
	if (was_ok && (volume != bar.volume || muted != bar.muted))
		osd_show(OSD_VOLUME, volume, muted);
	bar.volume = volume;
	bar.muted = muted;
	bar.audio_ok = true;
	bar_redraw();
}

int audio_init(void) {
	int fds[2];
	if (pipe(fds) < 0)
		return -1;
	sub_pid = fork();
	if (sub_pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	if (sub_pid == 0) {
		dup2(fds[1], STDOUT_FILENO);
		close(fds[0]);
		close(fds[1]);
		int null = open("/dev/null", O_WRONLY);
		if (null >= 0)
			dup2(null, STDERR_FILENO);
		signal(SIGCHLD, SIG_DFL);
		execlp("pactl", "pactl", "subscribe", (char *)NULL);
		_exit(127);
	}
	close(fds[1]);
	sub_fd = fds[0];
	fcntl(sub_fd, F_SETFL, fcntl(sub_fd, F_GETFL) | O_NONBLOCK);
	fcntl(sub_fd, F_SETFD, FD_CLOEXEC);
	refresh();
	return sub_fd;
}

void audio_readable(void) {
	/* Drain everything first so a burst of events costs one refresh */
	char buf[4096];
	bool changed = false, panel_changed = false;
	ssize_t n;
	while ((n = read(sub_fd, buf, sizeof(buf) - 1)) > 0) {
		buf[n] = '\0';
		if (strstr(buf, "sink") || strstr(buf, "server"))
			changed = true;
		/* The sound panel also follows mics and apps' streams */
		if (strstr(buf, "sink") || strstr(buf, "source") || strstr(buf, "server"))
			panel_changed = true;
	}
	if (n == 0) {
		/* The sound server went away (or restarted); start over */
		close(sub_fd);
		sub_fd = -1;
		bar.audio_ok = false;
		bar_redraw();
		return;
	}
	if (changed)
		refresh();
	if (panel_changed)
		sound_changed();
}

bool audio_running(void) {
	return sub_fd >= 0;
}

void audio_set_volume(int percent) {
	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	/* Show it now; the change event confirms it a moment later. Changing
	 * the volume also unmutes, like a volume knob would. */
	bool was_muted = bar.muted;
	bar.volume = percent;
	bar.muted = false;
	bar_redraw();
	char arg[16];
	snprintf(arg, sizeof(arg), "%d%%", percent);
	spawn((const char *const[]){"pactl", "set-sink-volume", "@DEFAULT_SINK@", arg, NULL});
	if (was_muted)
		spawn((const char *const[]){"pactl", "set-sink-mute", "@DEFAULT_SINK@", "0", NULL});
}

void audio_toggle_mute(void) {
	bar.muted = !bar.muted;
	bar_redraw();
	spawn((const char *const[]){"pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle", NULL});
}
