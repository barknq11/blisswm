/* blissctl: send a command to blisswm and print the reply */
#define _POSIX_C_SOURCE 200809L
#include <glob.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void usage(FILE *f) {
	fputs("Usage: blissctl [-j] <command> [args...]\n"
		"\n"
		"Commands are the same ones binds use, for example:\n"
		"  blissctl workspace 3\n"
		"  blissctl focus next\n"
		"  blissctl theme everforest\n"
		"  blissctl reload\n"
		"  blissctl spawn foot\n"
		"  blissctl get windows|focused|workspaces|outputs|theme|version\n"
		"  blissctl subscribe [workspace window focus reload]\n"
		"\n"
		"  -j  print the full JSON reply\n", f);
}

/* $BLISSWM_SOCKET, then the one for $WAYLAND_DISPLAY, then any */
static char *find_socket(void) {
	const char *env = getenv("BLISSWM_SOCKET");
	if (env && *env)
		return strdup(env);
	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir)
		return NULL;
	const char *display = getenv("WAYLAND_DISPLAY");
	char path[512];
	if (display) {
		snprintf(path, sizeof(path), "%s/blisswm-%s.sock", dir, display);
		if (access(path, F_OK) == 0)
			return strdup(path);
	}
	snprintf(path, sizeof(path), "%s/blisswm-*.sock", dir);
	glob_t g;
	char *found = NULL;
	if (glob(path, 0, NULL, &g) == 0 && g.gl_pathc > 0)
		found = strdup(g.gl_pathv[0]);
	globfree(&g);
	return found;
}

/* Re-quote args the shell split, so `blissctl spawn foot -e "a b"` survives */
static void append_arg(char **buf, size_t *len, const char *arg) {
	bool plain = *arg != '\0';
	for (const char *p = arg; *p; p++)
		if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.,:/+=@%", *p))
			plain = false;
	size_t need = *len + strlen(arg) * 4 + 4;
	*buf = realloc(*buf, need);
	if (!*buf)
		exit(1);
	char *out = *buf + *len;
	if (*len)
		*out++ = ' ';
	if (plain) {
		strcpy(out, arg);
		out += strlen(arg);
	} else {
		*out++ = '\'';
		for (const char *p = arg; *p; p++) {
			if (*p == '\'') {
				memcpy(out, "'\\''", 4);
				out += 4;
			} else {
				*out++ = *p;
			}
		}
		*out++ = '\'';
	}
	*out = '\0';
	*len = out - *buf;
}

/* Pull "result" or "error" out of a reply without a JSON library: replies
 * are always {"ok":...,"result":...} or {"ok":false,"error":"..."} */
static int print_reply(const char *line, bool full) {
	bool ok = strncmp(line, "{\"ok\":true", 10) == 0;
	if (full) {
		puts(line);
		return ok ? 0 : 1;
	}
	if (ok) {
		const char *r = strstr(line, ",\"result\":");
		if (r) {
			r += 10;
			size_t n = strlen(r);
			printf("%.*s\n", (int)(n - 1), r); /* drop the closing brace */
		}
		return 0;
	}
	const char *e = strstr(line, ",\"error\":\"");
	if (e) {
		e += 10;
		fputs("blissctl: ", stderr);
		for (; *e && !(e[0] == '"' && e[1] == '}'); e++) {
			if (e[0] == '\\' && e[1])
				e++;
			fputc(*e, stderr);
		}
		fputc('\n', stderr);
	} else {
		fprintf(stderr, "blissctl: %s\n", line);
	}
	return 1;
}

int main(int argc, char *argv[]) {
	bool full = false;
	int first = 1;
	if (argc > 1 && !strcmp(argv[1], "-j")) {
		full = true;
		first = 2;
	}
	if (first >= argc || !strcmp(argv[first], "-h") || !strcmp(argv[first], "--help")) {
		usage(first >= argc ? stderr : stdout);
		return first >= argc ? 1 : 0;
	}

	char *path = find_socket();
	if (!path) {
		fputs("blissctl: no blisswm socket found (is blisswm running?)\n", stderr);
		return 1;
	}
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	if (strlen(path) >= sizeof(addr.sun_path)) {
		fputs("blissctl: socket path too long\n", stderr);
		return 1;
	}
	strcpy(addr.sun_path, path);
	if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "blissctl: can't connect to %s\n", path);
		return 1;
	}
	free(path);

	char *cmd = NULL;
	size_t len = 0;
	for (int i = first; i < argc; i++)
		append_arg(&cmd, &len, argv[i]);
	cmd = realloc(cmd, len + 2);
	cmd[len++] = '\n';
	cmd[len] = '\0';
	if (write(fd, cmd, len) != (ssize_t)len) {
		perror("blissctl: write");
		return 1;
	}
	bool subscribe = !strcmp(argv[first], "subscribe");
	free(cmd);

	/* Plain commands get one reply line; subscribe streams until closed */
	FILE *in = fdopen(fd, "r");
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	int status = 1;
	bool first_line = true;
	while ((n = getline(&line, &cap, in)) > 0) {
		if (line[n - 1] == '\n')
			line[n - 1] = '\0';
		if (first_line) {
			status = print_reply(line, full);
			first_line = false;
			if (!subscribe || status != 0)
				break;
			continue;
		}
		puts(line);
		fflush(stdout);
	}
	free(line);
	fclose(in);
	return status;
}
