#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Screen recording: `blissshot record` starts recording the screen to
 * ~/Videos/Recordings, and the same command stops it. gpu-screen-recorder
 * does the work on the GPU's video encoder (NVENC here), capturing through
 * the screen-share portal; it remembers the screen you picked, so it asks
 * only the first time.
 *
 * Sound: what you hear, and your microphone. The mic reaches the recording
 * through a loopback of its own, so `blissshot mic` mutes or unmutes it in
 * the recording, even halfway through, without touching the real mic (a
 * call carries on as it was). When nothing is recording it sets whether
 * the next recording starts with the mic on; that's remembered.
 *
 * While it records, a state file in the runtime dir says so; the bar shows
 * a red dot with the time and the mic, and a click on them stops it or
 * flips the mic. */

#define MIC_SOURCE "blissshot_mic"

static void runtime_file(char *out, size_t len) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	snprintf(out, len, "%s/blissshot-recording", dir ? dir : "/tmp");
}

static void log_file(char *out, size_t len) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	snprintf(out, len, "%s/blissshot-recording.log", dir ? dir : "/tmp");
}

static void mic_pref_file(char *out, size_t len) {
	const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
	if (state && *state)
		snprintf(out, len, "%s/blisswm/record-mic", state);
	else
		snprintf(out, len, "%s/.local/state/blisswm/record-mic", home ? home : "/tmp");
}

static void mkdirs(const char *path) {
	char dir[1024];
	snprintf(dir, sizeof(dir), "%s", path);
	for (char *p = dir + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(dir, 0755);
			*p = '/';
		}
	}
}

/* The next recording's mic: on unless you turned it off */
static bool mic_wanted(void) {
	char path[1024], buf[8] = "";
	mic_pref_file(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return true;
	bool on = !fgets(buf, sizeof(buf), f) || strncmp(buf, "off", 3);
	fclose(f);
	return on;
}

static void set_mic_wanted(bool on) {
	char path[1024];
	mic_pref_file(path, sizeof(path));
	mkdirs(path);
	FILE *f = fopen(path, "w");
	if (f) {
		fputs(on ? "on\n" : "off\n", f);
		fclose(f);
	}
}

struct recording {
	pid_t recorder, loopback;
	long started;
	bool mic;
	char path[1024];
};

static bool alive(pid_t pid) {
	return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
}

static bool read_state(struct recording *r) {
	char path[1024];
	runtime_file(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	int mic = 0, rec = 0, loop = 0;
	bool ok = fscanf(f, "%d %d %ld %d\n", &rec, &loop, &r->started, &mic) == 4 &&
		fgets(r->path, sizeof(r->path), f);
	fclose(f);
	r->recorder = rec;
	r->loopback = loop;
	r->mic = mic;
	r->path[strcspn(r->path, "\n")] = '\0';
	return ok;
}

/* Written whole and renamed, so the bar never reads half of it */
static void write_state(const struct recording *r) {
	char path[1024], tmp[1100];
	runtime_file(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "%d %d %ld %d\n%s\n", (int)r->recorder, (int)r->loopback, r->started, r->mic,
		r->path);
	if (fclose(f) == 0)
		rename(tmp, path);
}

static void clear_state(void) {
	char path[1024];
	runtime_file(path, sizeof(path));
	unlink(path);
}

/* A child of its own, in its own session, output to `log` (or nowhere) */
static pid_t start(const char *const argv[], const char *log) {
	pid_t pid = fork();
	if (pid != 0)
		return pid;
	setsid();
	signal(SIGCHLD, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);
	int in = open("/dev/null", O_RDONLY);
	int out = log ? open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600) : open("/dev/null", O_WRONLY);
	if (in >= 0)
		dup2(in, STDIN_FILENO);
	if (out >= 0) {
		dup2(out, STDOUT_FILENO);
		dup2(out, STDERR_FILENO);
	}
	execvp(argv[0], (char *const *)argv);
	_exit(127);
}

static int run(const char *const argv[]) {
	pid_t pid = start(argv, NULL);
	int status = 1;
	if (pid > 0)
		waitpid(pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void notify(const char *title, const char *body) {
	run((const char *[]){"notify-send", "-a", "Recording", "-i", "media-record",
		"-h", "string:x-canonical-private-synchronous:blissshot-record",
		title, body, NULL});
}

static bool have(const char *prog) {
	const char *path = getenv("PATH");
	char *copy = strdup(path ? path : "/usr/bin:/bin");
	bool found = false;
	for (char *save = NULL, *d = strtok_r(copy, ":", &save); d && !found;
			d = strtok_r(NULL, ":", &save)) {
		char p[1024];
		snprintf(p, sizeof(p), "%s/%s", d, prog);
		found = access(p, X_OK) == 0;
	}
	free(copy);
	return found;
}

/* Your microphone itself, muted in the system (the volume control): then
 * the recording hears nothing from it either */
static bool system_mic_muted(void) {
	FILE *f = popen("pactl get-source-mute @DEFAULT_SOURCE@ 2>/dev/null", "r");
	char line[64] = "";
	if (f) {
		if (!fgets(line, sizeof(line), f))
			line[0] = '\0';
		pclose(f);
	}
	return strstr(line, "yes") != NULL;
}

static void mute_mic(bool mute) {
	run((const char *[]){"pactl", "set-source-mute", MIC_SOURCE, mute ? "1" : "0", NULL});
}

/* The loopback's source exists once PipeWire has set it up */
static bool wait_for_mic(void) {
	for (int i = 0; i < 40; i++) {
		if (run((const char *[]){"pactl", "get-source-mute", MIC_SOURCE, NULL}) == 0)
			return true;
		usleep(50000);
	}
	return false;
}

static int stop(struct recording *r) {
	/* SIGINT lets it finish the file properly */
	if (alive(r->recorder)) {
		kill(r->recorder, SIGINT);
		for (int i = 0; i < 200 && alive(r->recorder); i++)
			usleep(50000);
	}
	if (alive(r->loopback))
		kill(r->loopback, SIGTERM);
	clear_state();

	struct stat st;
	if (stat(r->path, &st) != 0 || st.st_size == 0) {
		notify("Recording failed", "Nothing was saved.");
		return 1;
	}
	/* Open it, or its folder, from the notification */
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		int null = open("/dev/null", O_RDWR);
		if (null >= 0) {
			dup2(null, STDIN_FILENO);
			dup2(null, STDOUT_FILENO);
			dup2(null, STDERR_FILENO);
		}
		execl("/bin/sh", "sh", "-c",
			"a=$(notify-send -a Recording -i video-x-generic "
			"-h string:x-canonical-private-synchronous:blissshot-record "
			"-A default=Open -A folder='Show in folder' 'Recording saved' \"${1##*/}\")\n"
			"case \"$a\" in default) exec xdg-open \"$1\" ;; "
			"folder) exec xdg-open \"${1%/*}\" ;; esac",
			"sh", r->path, (char *)NULL);
		_exit(127);
	}
	printf("%s\n", r->path);
	return 0;
}

/* The encoder: the GPU's own (NVENC, VA-API) if gpu-screen-recorder will
 * use it, else the GPU through Vulkan Video (an NVIDIA driver a step behind
 * gsr's FFmpeg lands here), else the CPU */
static const char *pick_codec(bool *cpu) {
	*cpu = false;
	FILE *f = popen("gpu-screen-recorder --info 2>/dev/null", "r");
	bool section = false, h264 = false, vulkan = false;
	char line[256];
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = '\0';
		if (!strncmp(line, "section=", 8)) {
			section = !strcmp(line, "section=video_codecs");
			continue;
		}
		if (!section)
			continue;
		h264 |= !strcmp(line, "h264");
		vulkan |= !strcmp(line, "h264_vulkan");
	}
	if (f)
		pclose(f);
	if (h264)
		return "h264";
	if (vulkan)
		return "h264_vulkan";
	*cpu = true;
	return "h264";
}

static int begin(void) {
	if (!have("gpu-screen-recorder")) {
		notify("Can't record", "Recording needs gpu-screen-recorder: "
			"sudo apt install gpu-screen-recorder");
		fprintf(stderr, "blissshot: gpu-screen-recorder isn't installed\n");
		return 1;
	}
	struct recording r = {.started = time(NULL), .mic = mic_wanted()};

	/* Where it goes */
	const char *home = getenv("HOME");
	char stamp[64];
	time_t now = time(NULL);
	strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", localtime(&now));
	snprintf(r.path, sizeof(r.path), "%s/Videos/Recordings/Recording_%s.mp4",
		home ? home : "/tmp", stamp);
	mkdirs(r.path);

	/* The mic's own path into the recording, muted if it's off */
	bool mic_ok = false;
	if (have("pw-loopback")) {
		r.loopback = start((const char *[]){"pw-loopback", "-n", "blissshot-mic",
			/* Virtual and lowest priority: never anyone's default mic */
			"--playback-props=media.class=Audio/Source node.name=" MIC_SOURCE
			" node.description=Recording-microphone node.virtual=true"
			" priority.session=0 priority.driver=0",
			NULL}, NULL);
		mic_ok = wait_for_mic();
		if (mic_ok)
			mute_mic(!r.mic);
	}
	const char *audio = mic_ok ? "default_output|" MIC_SOURCE : "default_output";

	char log[1024];
	log_file(log, sizeof(log));
	bool cpu;
	const char *codec = pick_codec(&cpu);
	r.recorder = start((const char *[]){"gpu-screen-recorder", "-w", "portal",
		"-restore-portal-session", "yes", "-c", "mp4", "-f", "60", "-k", codec,
		"-fallback-cpu-encoding", cpu ? "yes" : "no",
		"-a", audio, "-o", r.path, NULL}, log);
	write_state(&r);

	/* It quits at once if the portal was cancelled, or the GPU said no */
	bool died = false;
	for (int i = 0; i < 30 && !died; i++) {
		int status;
		died = waitpid(r.recorder, &status, WNOHANG) == r.recorder;
		if (!died)
			usleep(100000);
	}
	if (died) {
		if (alive(r.loopback))
			kill(r.loopback, SIGTERM);
		clear_state();
		unlink(r.path);
		notify("Recording didn't start", "The screen wasn't shared, or the recorder failed; "
			"its log is in $XDG_RUNTIME_DIR/blissshot-recording.log.");
		return 1;
	}
	/* What it's hearing, so a mic that's off (or muted) doesn't go unnoticed */
	if (!mic_ok)
		notify("Recording", "Without your microphone: no loopback for it (pw-loopback).");
	else if (!r.mic)
		notify("Recording", "Without your microphone. Mod+Alt+m adds it.");
	else if (system_mic_muted())
		notify("Recording", "Your microphone is muted in the system, so it won't be heard. "
			"Unmute it in the volume control.");
	else
		notify("Recording", "With your microphone. Mod+Alt+m mutes it.");
	return 0;
}

/* `blissshot record`: start, or stop the one that's running */
int record_main(void) {
	struct recording r;
	if (read_state(&r)) {
		if (alive(r.recorder))
			return stop(&r);
		/* Left from a recorder that died: tidy up and start afresh */
		if (alive(r.loopback))
			kill(r.loopback, SIGTERM);
		clear_state();
	}
	return begin();
}

/* `blissshot mic`: the mic in the recording, on or off */
int record_mic(void) {
	bool on = !mic_wanted();
	set_mic_wanted(on);
	struct recording r;
	if (read_state(&r) && alive(r.recorder)) {
		mute_mic(!on);
		r.mic = on;
		write_state(&r);
		if (on && system_mic_muted())
			notify("Microphone muted in the system", "The recording can't hear it until you "
				"unmute it in the volume control.");
	} else {
		notify(on ? "Microphone on" : "Microphone off",
			on ? "The next recording includes your mic." :
			"The next recording leaves your mic out.");
	}
	return 0;
}
