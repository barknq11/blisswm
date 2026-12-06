#define _POSIX_C_SOURCE 200809L
#include <glib.h>
#include <pango/pango.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>

#include "../common/icon.h"
#include "notify.h"

/* The freedesktop notification spec, version 1.2, on the session bus: apps
 * call Notify and we tell them when a notification closes or an action
 * runs. Our own small interface beside it takes do-not-disturb, restore
 * and dismiss from the command line. */

#define NAME "org.freedesktop.Notifications"
#define PATH "/org/freedesktop/Notifications"
#define IFACE "org.freedesktop.Notifications"
#define OWN_IFACE "org.blisswm.Notify"

static sd_bus *bus;

/* ---- what apps send ---- */

/* Tags Pango shares with the HTML-ish subset apps send */
static bool known_tag(const char *p) {
	static const char *const tags[] = {"b", "i", "u", "s", "tt", "big", "small", "sub", "sup"};
	p++; /* past '<' */
	if (*p == '/')
		p++;
	for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
		size_t len = strlen(tags[i]);
		if (!g_ascii_strncasecmp(p, tags[i], len) && (p[len] == '>' || p[len] == ' '))
			return true;
	}
	return false;
}

/* &amp; &lt; &#38; and the like */
static bool entity(const char *p) {
	const char *end = strchr(p, ';');
	if (!end || end - p > 8)
		return false;
	for (const char *q = p + 1; q < end; q++)
		if (!g_ascii_isalnum(*q) && *q != '#')
			return false;
	return end > p + 1;
}

/* Bodies may hold a little HTML-ish markup. Keep what Pango understands
 * (<b>, <i>, <u>...), drop links and images but keep their text, and escape
 * stray & and < so "Tom & Jerry" doesn't turn the rest into plain text. */
static char *body_markup(const char *body) {
	GString *out = g_string_new(NULL);
	for (const char *p = body; *p;) {
		if (!g_ascii_strncasecmp(p, "<a ", 3) || !g_ascii_strncasecmp(p, "<a>", 3) ||
				!g_ascii_strncasecmp(p, "</a>", 4) || !g_ascii_strncasecmp(p, "<img", 4)) {
			const char *end = strchr(p, '>');
			if (!end)
				break;
			p = end + 1;
			continue;
		}
		if (*p == '<' && !known_tag(p)) {
			g_string_append(out, "&lt;");
			p++;
			continue;
		}
		if (*p == '&' && !entity(p)) {
			g_string_append(out, "&amp;");
			p++;
			continue;
		}
		g_string_append_c(out, *p++);
	}
	char *s = g_string_free(out, FALSE);
	if (!pango_parse_markup(s, -1, 0, NULL, NULL, NULL, NULL)) {
		g_free(s);
		s = g_markup_escape_text(body, -1);
	}
	char *copy = strdup(s);
	g_free(s);
	return copy;
}

static char *dup_or_null(const char *s) {
	return s && *s ? strdup(s) : NULL;
}

/* Read a variant if it holds `type`, else skip it */
static bool variant(sd_bus_message *m, const char *type) {
	char t;
	const char *contents;
	if (sd_bus_message_peek_type(m, &t, &contents) <= 0 || t != 'v')
		return false;
	if (strcmp(contents, type)) {
		sd_bus_message_skip(m, "v");
		return false;
	}
	return sd_bus_message_enter_container(m, 'v', type) > 0;
}

static void read_hints(sd_bus_message *m, struct notification *n, char **image_path) {
	if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key, *s;
		uint8_t y;
		int b;
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		bool done = true;
		if (!strcmp(key, "urgency") && variant(m, "y")) {
			sd_bus_message_read(m, "y", &y);
			n->urgency = y > 2 ? 2 : y;
		} else if ((!strcmp(key, "transient") || !strcmp(key, "resident")) && variant(m, "b")) {
			sd_bus_message_read(m, "b", &b);
			if (key[0] == 't')
				n->transient = b;
			else
				n->resident = b;
		} else if (!strcmp(key, "desktop-entry") && variant(m, "s")) {
			sd_bus_message_read(m, "s", &s);
			free(n->desktop_entry);
			n->desktop_entry = dup_or_null(s);
		} else if ((!strcmp(key, "image-path") || !strcmp(key, "image_path")) && variant(m, "s")) {
			sd_bus_message_read(m, "s", &s);
			free(*image_path);
			*image_path = dup_or_null(s);
		} else if ((!strcmp(key, "image-data") || !strcmp(key, "image_data") ||
				!strcmp(key, "icon_data")) && variant(m, "(iiibiiay)")) {
			int w, h, stride, alpha, bits, channels;
			const void *data;
			size_t len;
			if (sd_bus_message_enter_container(m, 'r', "iiibiiay") <= 0 ||
					sd_bus_message_read(m, "iiibii", &w, &h, &stride, &alpha, &bits, &channels) < 0 ||
					sd_bus_message_read_array(m, 'y', &data, &len) < 0)
				break; /* malformed: stop reading hints */
			if (bits == 8 && (channels == 3 || channels == 4) && h > 0 &&
					len >= (size_t)stride * (h - 1) + (size_t)w * channels && !n->icon)
				n->icon = icon_load_rgba(w, h, stride, channels == 4, data, ICON_SIZE * 2);
			sd_bus_message_exit_container(m);
		} else {
			/* A hint we don't use, or one with an unexpected type (which
			 * variant() already skipped) */
			done = false;
			char t;
			if (sd_bus_message_peek_type(m, &t, NULL) > 0 && t == 'v')
				sd_bus_message_skip(m, "v");
		}
		if (done)
			sd_bus_message_exit_container(m); /* the variant */
		sd_bus_message_exit_container(m); /* the dict entry */
	}
	sd_bus_message_exit_container(m);
}

static cairo_surface_t *load_icon(const char *name) {
	if (!name || !*name)
		return NULL;
	if (!strncmp(name, "file://", 7))
		name += 7;
	return icon_load_name(name, NULL, ICON_SIZE * 2);
}

static bool is_icon_name(const char *s) {
	return s && *s && s[0] != '/' && strncmp(s, "file://", 7);
}

static int method_notify(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *app, *icon, *summary, *body;
	uint32_t replaces;
	if (sd_bus_message_read(m, "susss", &app, &replaces, &icon, &summary, &body) < 0)
		return -EINVAL;

	/* Replacing one keeps its place and id */
	struct notification *n = replaces ? notification_find(replaces) : NULL;
	bool fresh = !n;
	if (n) {
		free(n->app);
		free(n->summary);
		free(n->body);
		free(n->desktop_entry);
		n->desktop_entry = NULL;
		free(n->icon_name);
		n->icon_name = NULL;
		for (int i = 0; i < n->nactions; i++) {
			free(n->actions[i].key);
			free(n->actions[i].label);
		}
		n->nactions = 0;
		n->has_default = false;
		if (n->icon)
			cairo_surface_destroy(n->icon);
		n->icon = NULL;
	} else {
		n = calloc(1, sizeof(*n));
		if (!n)
			return -ENOMEM;
		/* Ids start at 1; 0 means "new" in replaces_id */
		if (++notify.next_id == 0)
			++notify.next_id;
		n->id = notify.next_id;
		n->urgency = 1;
	}
	n->received = time(NULL);
	n->app = strdup(app);
	n->summary = strdup(summary);
	n->body = body_markup(body);

	/* Actions come as key, label pairs; "default" is a click on the popup */
	if (sd_bus_message_enter_container(m, 'a', "s") > 0) {
		const char *key, *label;
		while (sd_bus_message_read(m, "s", &key) > 0 && sd_bus_message_read(m, "s", &label) > 0) {
			if (!strcmp(key, "default")) {
				n->has_default = true;
			} else if (n->nactions < MAX_ACTIONS) {
				n->actions[n->nactions].key = strdup(key);
				n->actions[n->nactions].label = strdup(label);
				n->nactions++;
			}
		}
		sd_bus_message_exit_container(m);
	}

	char *image_path = NULL;
	read_hints(m, n, &image_path);
	int32_t timeout;
	if (sd_bus_message_read(m, "i", &timeout) < 0)
		timeout = -1;

	/* Picture: image-data, then image-path, then the app's icon */
	if (!n->icon)
		n->icon = load_icon(image_path);
	if (!n->icon)
		n->icon = load_icon(icon);
	if (!n->icon && n->desktop_entry)
		n->icon = load_icon(n->desktop_entry);
	/* For the bar's history, which draws its own: a name, not a file */
	if (is_icon_name(icon))
		n->icon_name = strdup(icon);
	else if (is_icon_name(image_path))
		n->icon_name = strdup(image_path);
	else if (n->desktop_entry)
		n->icon_name = strdup(n->desktop_entry);
	free(image_path);

	/* -1 is ours to pick; critical ones wait for you */
	n->timeout = timeout < 0 ? (n->urgency == 2 ? 0 : DEFAULT_TIMEOUT) : timeout;
	if (fresh)
		notification_show(n);
	else {
		n->expires = n->timeout ? now_ms() + n->timeout : 0;
		timers_update();
		notify_redraw();
	}
	return sd_bus_reply_method_return(m, "u", n->id);
}

static int method_close(sd_bus_message *m, void *data, sd_bus_error *ret) {
	uint32_t id;
	if (sd_bus_message_read(m, "u", &id) < 0)
		return -EINVAL;
	struct notification *n = notification_find(id);
	if (n)
		notification_close(n, CLOSE_CALLED);
	return sd_bus_reply_method_return(m, "");
}

static int method_capabilities(sd_bus_message *m, void *data, sd_bus_error *ret) {
	sd_bus_message *reply;
	int r = sd_bus_message_new_method_return(m, &reply);
	if (r < 0)
		return r;
	const char *caps[] = {"body", "body-markup", "actions", "icon-static", "persistence", NULL};
	sd_bus_message_append_strv(reply, (char **)caps);
	r = sd_bus_send(NULL, reply, NULL);
	sd_bus_message_unref(reply);
	return r;
}

static int method_server_info(sd_bus_message *m, void *data, sd_bus_error *ret) {
	return sd_bus_reply_method_return(m, "ssss", "blissnotify", "blisswm", "0.1", "1.2");
}

static const sd_bus_vtable vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Notify", "susssasa{sv}i", "u", method_notify, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("CloseNotification", "u", "", method_close, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("GetCapabilities", "", "as", method_capabilities, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("GetServerInformation", "", "ssss", method_server_info,
		SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_SIGNAL("NotificationClosed", "uu", 0),
	SD_BUS_SIGNAL("ActionInvoked", "us", 0),
	SD_BUS_SIGNAL("ActivationToken", "us", 0),
	SD_BUS_VTABLE_END,
};

/* ---- ours: blissnotify dnd / restore / dismiss ---- */

static int method_dnd(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *mode;
	if (sd_bus_message_read(m, "s", &mode) < 0)
		return -EINVAL;
	bool on = !strcmp(mode, "on") ? true : !strcmp(mode, "off") ? false : !notify.dnd;
	notify_set_dnd(on);
	return sd_bus_reply_method_return(m, "b", notify.dnd);
}

static int method_restore(sd_bus_message *m, void *data, sd_bus_error *ret) {
	notification_restore(0);
	return sd_bus_reply_method_return(m, "");
}

/* Newest first: id, app, icon name, summary, body (Pango markup), when */
static int method_history(sd_bus_message *m, void *data, sd_bus_error *ret) {
	sd_bus_message *reply;
	int r = sd_bus_message_new_method_return(m, &reply);
	if (r < 0)
		return r;
	sd_bus_message_open_container(reply, 'a', "(usssst)");
	struct notification *n;
	wl_list_for_each(n, &notify.history, link)
		sd_bus_message_append(reply, "(usssst)", n->id, n->app ? n->app : "",
			n->icon_name ? n->icon_name : "", n->summary ? n->summary : "",
			n->body ? n->body : "", (uint64_t)n->received);
	sd_bus_message_close_container(reply);
	r = sd_bus_send(NULL, reply, NULL);
	sd_bus_message_unref(reply);
	return r;
}

static int method_restore_id(sd_bus_message *m, void *data, sd_bus_error *ret) {
	uint32_t id;
	if (sd_bus_message_read(m, "u", &id) < 0)
		return -EINVAL;
	notification_restore(id);
	return sd_bus_reply_method_return(m, "");
}

static int method_forget(sd_bus_message *m, void *data, sd_bus_error *ret) {
	uint32_t id;
	if (sd_bus_message_read(m, "u", &id) < 0)
		return -EINVAL;
	notification_forget(id);
	return sd_bus_reply_method_return(m, "");
}

static int method_dismiss(sd_bus_message *m, void *data, sd_bus_error *ret) {
	notifications_dismiss_all();
	return sd_bus_reply_method_return(m, "");
}

static int prop_dnd(sd_bus *b, const char *path, const char *iface, const char *prop,
		sd_bus_message *reply, void *data, sd_bus_error *ret) {
	return sd_bus_message_append(reply, "b", notify.dnd);
}

static const sd_bus_vtable own_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("SetDnd", "s", "b", method_dnd, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Restore", "", "", method_restore, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("DismissAll", "", "", method_dismiss, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("History", "", "a(usssst)", method_history, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("RestoreId", "u", "", method_restore_id, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Forget", "u", "", method_forget, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_SIGNAL("HistoryChanged", "", 0),
	SD_BUS_PROPERTY("Dnd", "b", prop_dnd, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_VTABLE_END,
};

void dbus_dnd_changed(void) {
	sd_bus_emit_properties_changed(bus, PATH, OWN_IFACE, "Dnd", NULL);
}

void dbus_history_changed(void) {
	if (bus)
		sd_bus_emit_signal(bus, PATH, OWN_IFACE, "HistoryChanged", "");
}

/* ---- telling apps ---- */

void dbus_closed(uint32_t id, enum close_reason reason) {
	sd_bus_emit_signal(bus, PATH, IFACE, "NotificationClosed", "uu", id, (uint32_t)reason);
}

void dbus_action_invoked(uint32_t id, const char *key, const char *token) {
	/* The token first, so the app can raise its window when it acts */
	if (token)
		sd_bus_emit_signal(bus, PATH, IFACE, "ActivationToken", "us", id, token);
	sd_bus_emit_signal(bus, PATH, IFACE, "ActionInvoked", "us", id, key);
	sd_bus_flush(bus);
}

/* ---- the main loop's view ---- */

int dbus_init(void) {
	if (sd_bus_open_user(&bus) < 0)
		return -1;
	if (sd_bus_add_object_vtable(bus, NULL, PATH, IFACE, vtable, NULL) < 0 ||
			sd_bus_add_object_vtable(bus, NULL, PATH, OWN_IFACE, own_vtable, NULL) < 0)
		return -1;
	if (sd_bus_request_name(bus, NAME, 0) < 0) {
		fprintf(stderr, "blissnotify: another notification daemon is running\n");
		return -1;
	}
	return sd_bus_get_fd(bus);
}

int dbus_events(void) {
	return bus ? sd_bus_get_events(bus) : 0;
}

int dbus_timeout(void) {
	uint64_t usec;
	if (!bus || sd_bus_get_timeout(bus, &usec) < 0 || usec == UINT64_MAX)
		return -1;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	uint64_t now_usec = (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
	return usec <= now_usec ? 0 : (int)((usec - now_usec + 999) / 1000);
}

void dbus_dispatch(void) {
	if (!bus)
		return;
	while (sd_bus_process(bus, NULL) > 0)
		;
	sd_bus_flush(bus);
}

/* `blissnotify dnd [on|off|toggle]`, `restore`, `dismiss`, `clear` */
int dbus_client(int argc, char *argv[]) {
	sd_bus *b;
	if (sd_bus_open_user(&b) < 0) {
		fprintf(stderr, "blissnotify: no session bus\n");
		return 1;
	}
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int r;
	if (!strcmp(argv[1], "dnd")) {
		const char *mode = argc > 2 ? argv[2] : "toggle";
		r = sd_bus_call_method(b, NAME, PATH, OWN_IFACE, "SetDnd", &err, &reply, "s", mode);
		int on;
		if (r >= 0 && sd_bus_message_read(reply, "b", &on) >= 0)
			printf("do not disturb: %s\n", on ? "on" : "off");
	} else if (!strcmp(argv[1], "restore")) {
		r = sd_bus_call_method(b, NAME, PATH, OWN_IFACE, "Restore", &err, &reply, "");
	} else if (!strcmp(argv[1], "dismiss")) {
		r = sd_bus_call_method(b, NAME, PATH, OWN_IFACE, "DismissAll", &err, &reply, "");
	} else if (!strcmp(argv[1], "clear")) {
		r = sd_bus_call_method(b, NAME, PATH, OWN_IFACE, "Forget", &err, &reply, "u", 0);
	} else {
		fprintf(stderr, "usage: blissnotify [dnd [on|off|toggle] | restore | dismiss | clear]\n");
		sd_bus_unref(b);
		return 1;
	}
	if (r < 0)
		fprintf(stderr, "blissnotify: %s\n", err.message ? err.message : "is it running?");
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
	sd_bus_unref(b);
	return r < 0;
}
