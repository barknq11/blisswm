#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ipc.h"

/* $BLISSWM_SOCKET, then the one for $WAYLAND_DISPLAY, then any */
char *bliss_socket_path(void) {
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

static int connect_socket(void) {
	char *path = bliss_socket_path();
	if (!path)
		return -1;
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	if (strlen(path) >= sizeof(addr.sun_path)) {
		free(path);
		return -1;
	}
	strcpy(addr.sun_path, path);
	free(path);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static bool send_line(int fd, const char *command) {
	size_t len = strlen(command);
	char *line = malloc(len + 2);
	if (!line)
		return false;
	memcpy(line, command, len);
	line[len] = '\n';
	size_t off = 0;
	while (off < len + 1) {
		ssize_t n = send(fd, line + off, len + 1 - off, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			free(line);
			return false;
		}
		off += n;
	}
	free(line);
	return true;
}

struct json *bliss_request(const char *command) {
	int fd = connect_socket();
	if (fd < 0)
		return NULL;
	if (!send_line(fd, command)) {
		close(fd);
		return NULL;
	}
	size_t cap = 4096, len = 0;
	char *buf = malloc(cap);
	while (buf) {
		if (len + 1 >= cap) {
			char *grown = realloc(buf, cap *= 2);
			if (!grown) {
				free(buf);
				buf = NULL;
				break;
			}
			buf = grown;
		}
		ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		len += n;
		if (memchr(buf + len - n, '\n', n))
			break;
	}
	close(fd);
	if (!buf)
		return NULL;
	buf[len] = '\0';
	struct json *reply = json_parse(buf);
	free(buf);
	return reply;
}

void bliss_command(const char *command) {
	int fd = connect_socket();
	if (fd < 0)
		return;
	send_line(fd, command);
	close(fd);
}

int bliss_subscribe(const char *events) {
	int fd = connect_socket();
	if (fd < 0)
		return -1;
	char line[256];
	snprintf(line, sizeof(line), "subscribe %s", events);
	if (!send_line(fd, line)) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	return fd;
}

bool bliss_read_events(int fd, struct bliss_events *ev,
		void (*handle)(struct json *event, void *data), void *data) {
	for (;;) {
		if (ev->len == sizeof(ev->buf) - 1)
			ev->len = 0; /* a line this long is garbage; start over */
		ssize_t n = recv(fd, ev->buf + ev->len, sizeof(ev->buf) - 1 - ev->len, 0);
		if (n == 0)
			return false;
		if (n < 0)
			return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
		ev->len += n;

		char *start = ev->buf, *nl;
		while ((nl = memchr(start, '\n', ev->buf + ev->len - start))) {
			*nl = '\0';
			struct json *j = json_parse(start);
			/* The first line is the subscribe acknowledgement */
			if (j && json_get(j, "event"))
				handle(j, data);
			json_free(j);
			start = nl + 1;
		}
		ev->len -= start - ev->buf;
		memmove(ev->buf, start, ev->len);
	}
}
