#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"

/* The system tray: StatusNotifierItem over D-Bus.
 *
 * Apps register their tray item with a StatusNotifierWatcher. Nobody runs
 * one under blisswm (Plasma's lives in kded), so we become it when the name
 * is free; otherwise we register as a host with whoever has it. Either way
 * we then read each item's icon and status, and listen for changes. */

#define WATCHER_NAME "org.kde.StatusNotifierWatcher"
#define WATCHER_PATH "/StatusNotifierWatcher"
#define WATCHER_IFACE "org.kde.StatusNotifierWatcher"
#define ITEM_IFACE "org.kde.StatusNotifierItem"

static sd_bus *bus;
static bool own_watcher;
static char host_name[64];

struct tray_item tray_items[MAX_TRAY_ITEMS];
int tray_count;

/* ---- items ---- */

/* An Activate the app doesn't implement means "show my menu" */
static struct {
	struct tray_item *item;
	struct bar_output *output;
	int cell_x;
	uint32_t serial;
} pending_activate;


static struct tray_item *find_item(const char *bus_name, const char *path) {
	for (int i = 0; i < tray_count; i++)
		if (!strcmp(tray_items[i].bus_name, bus_name) &&
				(!path || !strcmp(tray_items[i].path, path)))
			return &tray_items[i];
	return NULL;
}

static void item_clear_icon(struct tray_item *it) {
	if (it->icon)
		cairo_surface_destroy(it->icon);
	it->icon = NULL;
	it->icon_size = 0;
}

static void item_free(struct tray_item *it) {
	item_clear_icon(it);
	sd_bus_slot_unref(it->signal_slot);
	sd_bus_slot_unref(it->props_slot);
	free(it->bus_name);
	free(it->path);
	free(it->id);
	free(it->icon_name);
	free(it->attention_icon_name);
	free(it->theme_path);
	free(it->menu_path);
	free(it->pixmap);
	free(it->attention_pixmap);
}

static void set_str(char **field, const char *value) {
	free(*field);
	*field = value && *value ? strdup(value) : NULL;
}

/* The best pixmap from a(iiay): the smallest at least `want` wide, else the
 * largest. Copies its bytes. */
static int read_pixmaps(sd_bus_message *m, int want, struct tray_pixmap **out) {
	int r = sd_bus_message_enter_container(m, 'a', "(iiay)");
	if (r < 0)
		return r;
	struct tray_pixmap best = {0};
	const void *best_data = NULL;
	while ((r = sd_bus_message_enter_container(m, 'r', "iiay")) > 0) {
		int w, h;
		const void *data;
		size_t len;
		if (sd_bus_message_read(m, "ii", &w, &h) < 0 ||
				sd_bus_message_read_array(m, 'y', &data, &len) < 0)
			return -1;
		sd_bus_message_exit_container(m);
		if (w <= 0 || h <= 0 || len < (size_t)w * h * 4)
			continue;
		bool better = !best_data ||
			(best.width < want && w > best.width) ||
			(w >= want && w < best.width);
		if (better) {
			best = (struct tray_pixmap){w, h};
			best_data = data;
		}
	}
	sd_bus_message_exit_container(m);
	free(*out);
	*out = NULL;
	if (best_data) {
		*out = malloc(sizeof(**out) + (size_t)best.width * best.height * 4);
		if (*out) {
			**out = best;
			memcpy((*out)->data, best_data, (size_t)best.width * best.height * 4);
		}
	}
	return 0;
}

static int props_reply(sd_bus_message *m, void *data, sd_bus_error *ret) {
	struct tray_item *it = data;
	it->props_slot = sd_bus_slot_unref(it->props_slot);
	if (sd_bus_message_is_method_error(m, NULL))
		return 0;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return 0;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key, *s;
		int b;
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		if (!strcmp(key, "IconName") || !strcmp(key, "AttentionIconName") ||
				!strcmp(key, "IconThemePath") || !strcmp(key, "Status")) {
			if (sd_bus_message_read(m, "v", "s", &s) < 0)
				break;
			if (!strcmp(key, "IconName"))
				set_str(&it->icon_name, s);
			else if (!strcmp(key, "AttentionIconName"))
				set_str(&it->attention_icon_name, s);
			else if (!strcmp(key, "IconThemePath"))
				set_str(&it->theme_path, s);
			else
				it->status = !strcmp(s, "Passive") ? TRAY_PASSIVE :
					!strcmp(s, "NeedsAttention") ? TRAY_ATTENTION : TRAY_ACTIVE;
		} else if (!strcmp(key, "IconPixmap") || !strcmp(key, "AttentionIconPixmap")) {
			if (sd_bus_message_enter_container(m, 'v', "a(iiay)") < 0 ||
					read_pixmaps(m, TRAY_ICON_SIZE * 2,
						!strcmp(key, "IconPixmap") ? &it->pixmap : &it->attention_pixmap) < 0)
				break;
			sd_bus_message_exit_container(m);
		} else if (!strcmp(key, "Menu")) {
			if (sd_bus_message_read(m, "v", "o", &s) < 0)
				break;
			set_str(&it->menu_path, strcmp(s, "/") ? s : NULL);
		} else if (!strcmp(key, "ItemIsMenu")) {
			if (sd_bus_message_read(m, "v", "b", &b) < 0)
				break;
			it->is_menu = b;
		} else if (sd_bus_message_skip(m, "v") < 0) {
			break;
		}
		sd_bus_message_exit_container(m);
	}
	item_clear_icon(it);
	it->loaded = true;
	bar_redraw();
	return 0;
}

static void item_fetch(struct tray_item *it) {
	sd_bus_slot_unref(it->props_slot);
	it->props_slot = NULL;
	sd_bus_call_method_async(bus, &it->props_slot, it->bus_name, it->path,
		"org.freedesktop.DBus.Properties", "GetAll", props_reply, it, "s", ITEM_IFACE);
}

/* NewIcon, NewStatus, NewAttentionIcon...: just read it all again */
static int item_signal(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *sender = sd_bus_message_get_sender(m);
	const char *path = sd_bus_message_get_path(m);
	struct tray_item *it = sender && path ? find_item(sender, path) : NULL;
	if (it && strncmp(sd_bus_message_get_member(m), "NewTitle", 8) &&
			strncmp(sd_bus_message_get_member(m), "NewToolTip", 10))
		item_fetch(it);
	return 0;
}

static void watcher_emit(const char *signal, const char *id) {
	if (own_watcher)
		sd_bus_emit_signal(bus, WATCHER_PATH, WATCHER_IFACE, signal, "s", id);
}

static void item_add(const char *bus_name, const char *path) {
	if (find_item(bus_name, path) || tray_count == MAX_TRAY_ITEMS)
		return;
	struct tray_item *it = &tray_items[tray_count++];
	*it = (struct tray_item){0};
	it->bus_name = strdup(bus_name);
	it->path = strdup(path);
	char id[512];
	snprintf(id, sizeof(id), "%s%s", bus_name, path);
	it->id = strdup(id);
	sd_bus_match_signal_async(bus, &it->signal_slot, bus_name, path, ITEM_IFACE,
		NULL, item_signal, NULL, NULL);
	item_fetch(it);
	watcher_emit("StatusNotifierItemRegistered", it->id);
}

static void item_remove(int i) {
	/* Items after it move down; a menu pointing at any of them would dangle */
	for (int j = i; j < tray_count; j++) {
		menu_item_gone(&tray_items[j]);
		if (pending_activate.item == &tray_items[j])
			pending_activate.item = NULL;
	}
	watcher_emit("StatusNotifierItemUnregistered", tray_items[i].id);
	item_free(&tray_items[i]);
	memmove(&tray_items[i], &tray_items[i + 1], (tray_count - i - 1) * sizeof(tray_items[0]));
	tray_count--;
	/* Moving items moved their userdata; point the slots back at them */
	for (int j = i; j < tray_count; j++) {
		if (tray_items[j].props_slot)
			sd_bus_slot_set_userdata(tray_items[j].props_slot, &tray_items[j]);
	}
	bar_redraw();
}

/* "service", "service/path", or (from some apps) just "/path" */
static void item_register(const char *id, const char *sender) {
	const char *slash = strchr(id, '/');
	if (id[0] == '/') {
		item_add(sender, id);
	} else if (slash) {
		char name[256];
		snprintf(name, sizeof(name), "%.*s", (int)(slash - id), id);
		item_add(name, slash);
	} else {
		/* Register with the unique name, so it vanishes with the app */
		const char *owner = sender;
		sd_bus_creds *creds = NULL;
		if (id[0] != ':' && sd_bus_get_name_creds(bus, id, SD_BUS_CREDS_UNIQUE_NAME, &creds) >= 0)
			sd_bus_creds_get_unique_name(creds, &owner);
		if (id[0] == ':' || owner)
			item_add(id[0] == ':' ? id : owner, "/StatusNotifierItem");
		sd_bus_creds_unref(creds);
	}
}

static int name_owner_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *name, *old, *new;
	if (sd_bus_message_read(m, "sss", &name, &old, &new) < 0 || *new)
		return 0;
	/* Gone: drop its items */
	for (int i = tray_count - 1; i >= 0; i--)
		if (!strcmp(tray_items[i].bus_name, name) || !strcmp(tray_items[i].bus_name, old))
			item_remove(i);
	return 0;
}

/* ---- our watcher ---- */

static int method_register_item(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *id;
	if (sd_bus_message_read(m, "s", &id) < 0)
		return -EINVAL;
	item_register(id, sd_bus_message_get_sender(m));
	return sd_bus_reply_method_return(m, "");
}

static int method_register_host(sd_bus_message *m, void *data, sd_bus_error *ret) {
	return sd_bus_reply_method_return(m, "");
}

static int prop_items(sd_bus *b, const char *path, const char *iface, const char *prop,
		sd_bus_message *reply, void *data, sd_bus_error *ret) {
	int r = sd_bus_message_open_container(reply, 'a', "s");
	for (int i = 0; r >= 0 && i < tray_count; i++)
		r = sd_bus_message_append(reply, "s", tray_items[i].id);
	return r < 0 ? r : sd_bus_message_close_container(reply);
}

static int prop_true(sd_bus *b, const char *path, const char *iface, const char *prop,
		sd_bus_message *reply, void *data, sd_bus_error *ret) {
	return sd_bus_message_append(reply, "b", 1);
}

static int prop_version(sd_bus *b, const char *path, const char *iface, const char *prop,
		sd_bus_message *reply, void *data, sd_bus_error *ret) {
	return sd_bus_message_append(reply, "i", 0);
}

static const sd_bus_vtable watcher_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("RegisterStatusNotifierItem", "s", "", method_register_item,
		SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("RegisterStatusNotifierHost", "s", "", method_register_host,
		SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_PROPERTY("RegisteredStatusNotifierItems", "as", prop_items, 0, 0),
	SD_BUS_PROPERTY("IsStatusNotifierHostRegistered", "b", prop_true, 0,
		SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("ProtocolVersion", "i", prop_version, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_SIGNAL("StatusNotifierItemRegistered", "s", 0),
	SD_BUS_SIGNAL("StatusNotifierItemUnregistered", "s", 0),
	SD_BUS_SIGNAL("StatusNotifierHostRegistered", "", 0),
	SD_BUS_SIGNAL("StatusNotifierHostUnregistered", "", 0),
	SD_BUS_VTABLE_END,
};

/* ---- someone else's watcher ---- */

static int external_registered(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *id;
	if (sd_bus_message_read(m, "s", &id) >= 0)
		item_register(id, sd_bus_message_get_sender(m));
	return 0;
}

static int external_unregistered(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *id;
	if (sd_bus_message_read(m, "s", &id) < 0)
		return 0;
	for (int i = 0; i < tray_count; i++)
		if (!strcmp(tray_items[i].id, id) || !strcmp(tray_items[i].bus_name, id))
			item_remove(i--);
	return 0;
}

static void use_external_watcher(void) {
	sd_bus_match_signal(bus, NULL, WATCHER_NAME, WATCHER_PATH, WATCHER_IFACE,
		"StatusNotifierItemRegistered", external_registered, NULL);
	sd_bus_match_signal(bus, NULL, WATCHER_NAME, WATCHER_PATH, WATCHER_IFACE,
		"StatusNotifierItemUnregistered", external_unregistered, NULL);
	sd_bus_call_method(bus, WATCHER_NAME, WATCHER_PATH, WATCHER_IFACE,
		"RegisterStatusNotifierHost", NULL, NULL, "s", host_name);

	char **ids = NULL;
	if (sd_bus_get_property_strv(bus, WATCHER_NAME, WATCHER_PATH, WATCHER_IFACE,
			"RegisteredStatusNotifierItems", NULL, &ids) >= 0 && ids) {
		/* An empty list comes back as NULL */
		for (char **id = ids; *id; id++) {
			item_register(*id, NULL);
			free(*id);
		}
		free(ids);
	}
}

/* ---- setup and the main loop's view of us ---- */

int tray_init(void) {
	if (sd_bus_open_user(&bus) < 0)
		return -1;
	snprintf(host_name, sizeof(host_name), "org.kde.StatusNotifierHost-%d", getpid());
	sd_bus_request_name(bus, host_name, 0);

	sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		"org.freedesktop.DBus", "NameOwnerChanged", name_owner_changed, NULL);

	if (sd_bus_add_object_vtable(bus, NULL, WATCHER_PATH, WATCHER_IFACE,
			watcher_vtable, NULL) >= 0 &&
			sd_bus_request_name(bus, WATCHER_NAME, 0) >= 0) {
		own_watcher = true;
		sd_bus_emit_signal(bus, WATCHER_PATH, WATCHER_IFACE,
			"StatusNotifierHostRegistered", "");
	} else {
		use_external_watcher();
	}
	return sd_bus_get_fd(bus);
}

int tray_poll_events(void) {
	return bus ? sd_bus_get_events(bus) : 0;
}

/* Milliseconds until sd-bus wants to run again, or -1 */
int tray_timeout(void) {
	uint64_t usec;
	if (!bus || sd_bus_get_timeout(bus, &usec) < 0 || usec == UINT64_MAX)
		return -1;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	uint64_t now_usec = (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
	return usec <= now_usec ? 0 : (int)((usec - now_usec + 999) / 1000);
}

void tray_dispatch(void) {
	if (!bus)
		return;
	while (sd_bus_process(bus, NULL) > 0)
		;
	sd_bus_flush(bus);
}

/* The icon to show, rendered at `size` pixels and kept until it changes */
cairo_surface_t *tray_icon(struct tray_item *it, int size) {
	if (it->icon && it->icon_size == size)
		return it->icon;
	item_clear_icon(it);
	bool attention = it->status == TRAY_ATTENTION;
	const char *name = attention && it->attention_icon_name ? it->attention_icon_name : it->icon_name;
	struct tray_pixmap *pm = attention && it->attention_pixmap ? it->attention_pixmap : it->pixmap;
	/* A named icon follows the user's theme, so prefer it */
	it->icon = icon_load_name(name, it->theme_path, size);
	if (!it->icon && pm)
		it->icon = icon_load_pixmap(pm->width, pm->height, pm->data, size);
	if (!it->icon)
		it->icon = icon_load_name("application-x-executable", NULL, size);
	it->icon_size = size;
	return it->icon;
}

sd_bus *tray_bus(void) {
	return bus;
}

static int activate_reply(sd_bus_message *m, void *data, sd_bus_error *ret) {
	struct tray_item *it = pending_activate.item;
	pending_activate.item = NULL;
	bool known = false;
	for (int i = 0; i < tray_count; i++)
		known |= &tray_items[i] == it;
	if (known && sd_bus_message_is_method_error(m, NULL) && it->menu_path)
		menu_open(it, pending_activate.output, pending_activate.cell_x,
			pending_activate.serial);
	return 0;
}

/* Left: the app's action (or its menu, if that's all it has). Middle: its
 * secondary action. Right: its menu, drawn by us if it uses dbusmenu. */
void tray_activate(struct tray_item *it, struct bar_output *o, int cell_x, uint32_t button) {
	enum { LEFT = 0x110, RIGHT = 0x111, MIDDLE = 0x112 };
	/* Clicking the icon of the open menu closes it */
	if (menu_is_open_for(it)) {
		menu_close();
		return;
	}
	bool wants_menu = button == RIGHT || (button == LEFT && it->is_menu);
	if (wants_menu && menu_open(it, o, cell_x, bar.button_serial))
		return;
	/* Apps place their own window with these; ours are the bar's corner */
	int x = cell_x, y = BAR_HEIGHT;
	if (wants_menu) {
		sd_bus_call_method_async(bus, NULL, it->bus_name, it->path, ITEM_IFACE,
			"ContextMenu", NULL, NULL, "ii", x, y);
	} else if (button == MIDDLE) {
		sd_bus_call_method_async(bus, NULL, it->bus_name, it->path, ITEM_IFACE,
			"SecondaryActivate", NULL, NULL, "ii", x, y);
	} else {
		pending_activate.item = it;
		pending_activate.output = o;
		pending_activate.cell_x = cell_x;
		pending_activate.serial = bar.button_serial;
		sd_bus_call_method_async(bus, NULL, it->bus_name, it->path, ITEM_IFACE,
			"Activate", activate_reply, NULL, "ii", x, y);
	}
	sd_bus_flush(bus);
}

/* steps > 0 is the wheel turned down; SNI counts up as positive */
void tray_scroll(struct tray_item *it, int steps) {
	sd_bus_call_method_async(bus, NULL, it->bus_name, it->path, ITEM_IFACE, "Scroll",
		NULL, NULL, "is", -steps, "vertical");
	sd_bus_flush(bus);
}
