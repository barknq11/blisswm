#define _GNU_SOURCE /* accept4 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "blisswm.h"

/* Line protocol over a Unix socket: each request is one command line, each
 * reply one JSON object. `subscribe [events...]` turns the connection into
 * an event stream. */

#define MAX_INBUF  (64 * 1024)
#define MAX_OUTBUF (1024 * 1024)

enum {
	EV_WORKSPACE = 1 << 0,
	EV_WINDOW = 1 << 1,
	EV_FOCUS = 1 << 2,
	EV_RELOAD = 1 << 3,
	EV_OUTPUT = 1 << 4,
	EV_KEYBOARD = 1 << 5,
	EV_NIGHTLIGHT = 1 << 6,
	EV_ALL = EV_WORKSPACE | EV_WINDOW | EV_FOCUS | EV_RELOAD | EV_OUTPUT | EV_KEYBOARD |
		EV_NIGHTLIGHT,
};

struct ipc_client {
	struct wl_list link;
	int fd;
	struct wl_event_source *source;
	struct strbuf in, out;
	size_t out_off; /* bytes of out already written */
	uint32_t events;
	bool dead;
};

static int listen_fd = -1;
static struct wl_event_source *listen_source;
static char socket_path[108];
static struct wl_list clients = {&clients, &clients};
static bool reap_scheduled;

static void client_destroy(struct ipc_client *c) {
	wl_list_remove(&c->link);
	wl_event_source_remove(c->source);
	close(c->fd);
	sb_free(&c->in);
	sb_free(&c->out);
	free(c);
}

static void reap(void *data) {
	reap_scheduled = false;
	struct ipc_client *c, *tmp;
	wl_list_for_each_safe(c, tmp, &clients, link)
		if (c->dead)
			client_destroy(c);
}

/* Never destroy a client from deep inside a command; mark it and clean up
 * once the event loop is idle */
static void client_kill(struct ipc_client *c) {
	c->dead = true;
	if (!reap_scheduled) {
		reap_scheduled = true;
		wl_event_loop_add_idle(server.event_loop, reap, NULL);
	}
}

static void client_flush(struct ipc_client *c) {
	while (c->out_off < c->out.len) {
		ssize_t n = write(c->fd, c->out.data + c->out_off, c->out.len - c->out_off);
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				break;
			client_kill(c);
			return;
		}
		c->out_off += n;
	}
	if (c->out_off == c->out.len) {
		sb_reset(&c->out);
		c->out_off = 0;
		wl_event_source_fd_update(c->source, WL_EVENT_READABLE);
	} else {
		wl_event_source_fd_update(c->source, WL_EVENT_READABLE | WL_EVENT_WRITABLE);
	}
}

static void client_send(struct ipc_client *c, const char *line, size_t len) {
	if (c->dead)
		return;
	if (c->out.len - c->out_off + len > MAX_OUTBUF) {
		/* A subscriber that stopped reading shouldn't grow us forever */
		wlr_log(WLR_ERROR, "ipc: dropping client that isn't reading");
		client_kill(c);
		return;
	}
	sb_append(&c->out, line, len);
	sb_append(&c->out, "\n", 1);
	client_flush(c);
}

static uint32_t event_mask(const char *name) {
	if (!strcmp(name, "workspace"))
		return EV_WORKSPACE;
	if (!strcmp(name, "window"))
		return EV_WINDOW;
	if (!strcmp(name, "focus"))
		return EV_FOCUS;
	if (!strcmp(name, "reload"))
		return EV_RELOAD;
	if (!strcmp(name, "output"))
		return EV_OUTPUT;
	if (!strcmp(name, "keyboard"))
		return EV_KEYBOARD;
	if (!strcmp(name, "nightlight"))
		return EV_NIGHTLIGHT;
	return 0;
}

static void handle_line(struct ipc_client *c, char *line) {
	struct strbuf reply = {0};
	if (!strncmp(line, "subscribe", 9) && (line[9] == '\0' || line[9] == ' ')) {
		uint32_t mask = 0;
		char *bad = NULL;
		for (char *tok = strtok(line + 9, " \t"); tok; tok = strtok(NULL, " \t")) {
			uint32_t m = event_mask(tok);
			if (!m && !bad)
				bad = tok;
			mask |= m;
		}
		if (bad) {
			sb_puts(&reply, "{\"ok\":false,\"error\":");
			struct strbuf e = {0};
			sb_printf(&e, "unknown event '%s' (workspace, window, focus, reload, output, keyboard, nightlight)", bad);
			sb_json_str(&reply, e.data);
			sb_free(&e);
			sb_puts(&reply, "}");
		} else {
			c->events = mask ? mask : EV_ALL;
			sb_puts(&reply, "{\"ok\":true}");
		}
	} else {
		command_run(line, &reply);
	}
	client_send(c, reply.data, reply.len);
	sb_free(&reply);
}

static int client_handle(int fd, uint32_t mask, void *data) {
	struct ipc_client *c = data;
	if (c->dead)
		return 0;
	/* A client that sends a command and hangs up at once (the bar does)
	 * arrives as readable and hung up together: read the command first.
	 * The hang-up shows again as a read of 0 once it's drained. */
	if ((mask & WL_EVENT_ERROR) ||
			((mask & WL_EVENT_HANGUP) && !(mask & WL_EVENT_READABLE))) {
		client_kill(c);
		return 0;
	}
	if (mask & WL_EVENT_WRITABLE)
		client_flush(c);
	if (!(mask & WL_EVENT_READABLE))
		return 0;

	char buf[4096];
	ssize_t n = read(fd, buf, sizeof(buf));
	if (n <= 0) {
		if (n == 0 || (errno != EAGAIN && errno != EINTR))
			client_kill(c);
		return 0;
	}
	sb_append(&c->in, buf, n);
	if (c->in.len > MAX_INBUF) {
		client_kill(c);
		return 0;
	}

	char *start = c->in.data, *nl;
	while (!c->dead && (nl = memchr(start, '\n', c->in.data + c->in.len - start))) {
		*nl = '\0';
		if (nl > start && nl[-1] == '\r')
			nl[-1] = '\0';
		if (*start)
			handle_line(c, start);
		start = nl + 1;
	}
	if (c->dead)
		return 0;
	/* Keep any partial line for next time */
	size_t left = c->in.data + c->in.len - start;
	memmove(c->in.data, start, left);
	c->in.len = left;
	c->in.data[left] = '\0';
	return 0;
}

static int handle_accept(int fd, uint32_t mask, void *data) {
	int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (cfd < 0)
		return 0;
	struct ipc_client *c = calloc(1, sizeof(*c));
	if (!c) {
		close(cfd);
		return 0;
	}
	c->fd = cfd;
	c->source = wl_event_loop_add_fd(server.event_loop, cfd, WL_EVENT_READABLE,
		client_handle, c);
	wl_list_insert(&clients, &c->link);
	return 0;
}

static void broadcast(uint32_t event, struct strbuf *msg) {
	struct ipc_client *c;
	wl_list_for_each(c, &clients, link)
		if (c->events & event)
			client_send(c, msg->data, msg->len);
}

static bool anyone_listening(uint32_t event) {
	struct ipc_client *c;
	wl_list_for_each(c, &clients, link)
		if (!c->dead && (c->events & event))
			return true;
	return false;
}

void ipc_event_workspace(struct bliss_output *o) {
	if (!anyone_listening(EV_WORKSPACE))
		return;
	struct strbuf sb = {0};
	sb_puts(&sb, "{\"event\":\"workspace\",\"workspace\":");
	json_workspace(&sb, o, o->workspace);
	sb_puts(&sb, "}");
	broadcast(EV_WORKSPACE, &sb);
	sb_free(&sb);
}

void ipc_event_output_power(struct bliss_output *o) {
	if (!anyone_listening(EV_OUTPUT))
		return;
	struct strbuf sb = {0};
	sb_puts(&sb, "{\"event\":\"output_power\",\"output\":");
	sb_json_str(&sb, o->wlr_output->name);
	sb_printf(&sb, ",\"power\":%s}", o->powered ? "true" : "false");
	broadcast(EV_OUTPUT, &sb);
	sb_free(&sb);
}

void ipc_event_nightlight(void) {
	if (!anyone_listening(EV_NIGHTLIGHT))
		return;
	struct strbuf sb = {0};
	sb_printf(&sb, "{\"event\":\"nightlight\",\"on\":%s}", nightlight_on() ? "true" : "false");
	broadcast(EV_NIGHTLIGHT, &sb);
	sb_free(&sb);
}

void ipc_event_keyboard(void) {
	if (!anyone_listening(EV_KEYBOARD))
		return;
	struct strbuf sb = {0};
	sb_puts(&sb, "{\"event\":\"keyboard\",\"keyboard\":");
	json_keyboard(&sb);
	sb_puts(&sb, "}");
	broadcast(EV_KEYBOARD, &sb);
	sb_free(&sb);
}

void ipc_event_window(const char *event, struct bliss_toplevel *t) {
	/* Every window change passes here: the session file follows them */
	if (strcmp(event, "focus") && strcmp(event, "window_title"))
		session_changed();
	uint32_t mask = !strcmp(event, "focus") ? EV_FOCUS : EV_WINDOW;
	if (!anyone_listening(mask))
		return;
	struct strbuf sb = {0};
	sb_puts(&sb, "{\"event\":");
	sb_json_str(&sb, event);
	sb_puts(&sb, ",\"window\":");
	if (t)
		json_window(&sb, t);
	else
		sb_puts(&sb, "null");
	sb_puts(&sb, "}");
	broadcast(mask, &sb);
	sb_free(&sb);
}

void ipc_event_reload(bool ok, const char *error) {
	if (!anyone_listening(EV_RELOAD))
		return;
	struct strbuf sb = {0};
	sb_printf(&sb, "{\"event\":\"reload\",\"ok\":%s", ok ? "true" : "false");
	if (ok) {
		sb_puts(&sb, ",\"theme\":");
		sb_json_str(&sb, config.theme.name);
	} else {
		sb_puts(&sb, ",\"error\":");
		sb_json_str(&sb, error);
	}
	sb_puts(&sb, "}");
	broadcast(EV_RELOAD, &sb);
	sb_free(&sb);
}

const char *ipc_socket_path(void) {
	return socket_path;
}

void ipc_init(const char *wayland_socket) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	if (!dir) {
		wlr_log(WLR_ERROR, "XDG_RUNTIME_DIR unset, no IPC socket");
		return;
	}
	int n = snprintf(socket_path, sizeof(socket_path), "%s/blisswm-%s.sock",
		dir, wayland_socket);
	if (n < 0 || (size_t)n >= sizeof(socket_path)) {
		wlr_log(WLR_ERROR, "IPC socket path too long");
		socket_path[0] = '\0';
		return;
	}

	listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (listen_fd < 0) {
		wlr_log_errno(WLR_ERROR, "ipc socket");
		return;
	}
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	memcpy(addr.sun_path, socket_path, strlen(socket_path) + 1);
	/* A previous blisswm on the same display may have left one behind */
	unlink(socket_path);
	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
			listen(listen_fd, 16) < 0) {
		wlr_log_errno(WLR_ERROR, "ipc bind %s", socket_path);
		close(listen_fd);
		listen_fd = -1;
		socket_path[0] = '\0';
		return;
	}
	listen_source = wl_event_loop_add_fd(server.event_loop, listen_fd, WL_EVENT_READABLE,
		handle_accept, NULL);
	setenv("BLISSWM_SOCKET", socket_path, true);
	wlr_log(WLR_INFO, "ipc: %s", socket_path);
}

void ipc_finish(void) {
	struct ipc_client *c, *tmp;
	wl_list_for_each_safe(c, tmp, &clients, link)
		client_destroy(c);
	if (listen_source)
		wl_event_source_remove(listen_source);
	if (listen_fd >= 0) {
		close(listen_fd);
		unlink(socket_path);
	}
}
