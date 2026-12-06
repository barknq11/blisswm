#define _POSIX_C_SOURCE 200809L
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>

#include "bar.h"

/* Bluetooth over BlueZ's D-Bus API on the system bus: the adapter (on or
 * off, scanning or not) and its devices, kept up to date by BlueZ's
 * signals. Connect, disconnect, pair (then trust, then connect) and
 * forget. While we pair, a small agent of ours answers BlueZ's questions
 * with "yes" for that one device; it turns everyone else down. */

#define BLUEZ "org.bluez"
#define ADAPTER_IFACE "org.bluez.Adapter1"
#define DEVICE_IFACE "org.bluez.Device1"
#define BATTERY_IFACE "org.bluez.Battery1"
#define AGENT_PATH "/org/blisswm/blissbar/agent"

static sd_bus *bus;
static struct {
	char path[96];
	bool present, powered, discovering;
} adapter;
static struct bt_device devices[MAX_BT];
static int ndevices;
static char pairing[96]; /* the device we're pairing, for the agent */

static void changed(void) {
	netpanel_changed();
	bar_redraw();
}

static struct bt_device *by_path(const char *path, bool create) {
	for (int i = 0; i < ndevices; i++)
		if (!strcmp(devices[i].path, path))
			return &devices[i];
	if (!create || ndevices == MAX_BT)
		return NULL;
	struct bt_device *d = &devices[ndevices++];
	*d = (struct bt_device){.battery = -1};
	snprintf(d->path, sizeof(d->path), "%s", path);
	return d;
}

static void remove_device(const char *path) {
	for (int i = 0; i < ndevices; i++)
		if (!strcmp(devices[i].path, path)) {
			devices[i] = devices[--ndevices];
			return;
		}
}

/* ---- reading BlueZ's properties ---- */

static bool read_bool(sd_bus_message *m, bool *out) {
	int b;
	if (sd_bus_message_read(m, "v", "b", &b) < 0)
		return false;
	*out = b;
	return true;
}

static void read_str(sd_bus_message *m, char *out, size_t len) {
	const char *s;
	if (sd_bus_message_read(m, "v", "s", &s) >= 0)
		snprintf(out, len, "%s", s);
}

/* An a{sv} of one interface on `path` */
static void read_props(sd_bus_message *m, const char *path, const char *iface) {
	bool is_adapter = !strcmp(iface, ADAPTER_IFACE);
	bool is_device = !strcmp(iface, DEVICE_IFACE), is_battery = !strcmp(iface, BATTERY_IFACE);
	if (is_adapter && adapter.present && strcmp(adapter.path, path))
		is_adapter = false; /* a second adapter: the first one is ours */
	struct bt_device *d = is_device || is_battery ? by_path(path, is_device) : NULL;
	if (is_adapter) {
		adapter.present = true;
		snprintf(adapter.path, sizeof(adapter.path), "%s", path);
	}
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key;
		if (sd_bus_message_read(m, "s", &key) < 0)
			break;
		const char *type = NULL;
		sd_bus_message_peek_type(m, NULL, &type);
		bool b = type && !strcmp(type, "b"), s = type && !strcmp(type, "s");
		if (is_adapter && b && !strcmp(key, "Powered")) {
			read_bool(m, &adapter.powered);
		} else if (is_adapter && b && !strcmp(key, "Discovering")) {
			read_bool(m, &adapter.discovering);
		} else if (d && is_device && s && !strcmp(key, "Alias")) {
			read_str(m, d->name, sizeof(d->name));
		} else if (d && is_device && s && !strcmp(key, "Name")) {
			read_str(m, d->real_name, sizeof(d->real_name));
		} else if (d && is_device && s && !strcmp(key, "Icon")) {
			read_str(m, d->icon, sizeof(d->icon));
		} else if (d && is_device && s && !strcmp(key, "Address")) {
			read_str(m, d->address, sizeof(d->address));
		} else if (d && is_device && b && !strcmp(key, "Paired")) {
			read_bool(m, &d->paired);
		} else if (d && is_device && b && !strcmp(key, "Connected")) {
			read_bool(m, &d->connected);
		} else if (d && is_device && b && !strcmp(key, "Trusted")) {
			read_bool(m, &d->trusted);
		} else if (d && is_device && type && !strcmp(type, "n") && !strcmp(key, "RSSI")) {
			int16_t v;
			if (sd_bus_message_read(m, "v", "n", &v) >= 0) {
				d->rssi = v;
				d->has_rssi = true;
				d->seen = time(NULL);
			}
		} else if (d && is_battery && type && !strcmp(type, "y") &&
				!strcmp(key, "Percentage")) {
			uint8_t v;
			if (sd_bus_message_read(m, "v", "y", &v) >= 0)
				d->battery = v;
		} else {
			sd_bus_message_skip(m, "v");
		}
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
}

/* a{sa{sv}}: the interfaces of one object */
static void read_interfaces(sd_bus_message *m, const char *path) {
	if (sd_bus_message_enter_container(m, 'a', "{sa{sv}}") < 0)
		return;
	while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
		const char *iface;
		if (sd_bus_message_read(m, "s", &iface) < 0)
			break;
		if (!strcmp(iface, ADAPTER_IFACE) || !strcmp(iface, DEVICE_IFACE) ||
				!strcmp(iface, BATTERY_IFACE))
			read_props(m, path, iface);
		else
			sd_bus_message_skip(m, "a{sv}");
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
}

static int interfaces_added(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *path;
	if (sd_bus_message_read(m, "o", &path) >= 0) {
		read_interfaces(m, path);
		changed();
	}
	return 0;
}

static int interfaces_removed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *path;
	char **ifaces = NULL;
	if (sd_bus_message_read(m, "o", &path) < 0 || sd_bus_message_read_strv(m, &ifaces) < 0)
		return 0;
	for (char **i = ifaces; i && *i; i++) {
		if (!strcmp(*i, DEVICE_IFACE))
			remove_device(path);
		else if (!strcmp(*i, BATTERY_IFACE)) {
			struct bt_device *d = by_path(path, false);
			if (d)
				d->battery = -1;
		} else if (!strcmp(*i, ADAPTER_IFACE) && !strcmp(path, adapter.path)) {
			adapter.present = adapter.powered = adapter.discovering = false;
		}
		free(*i);
	}
	free(ifaces);
	changed();
	return 0;
}

static int properties_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *iface, *path = sd_bus_message_get_path(m);
	if (!path || sd_bus_message_read(m, "s", &iface) < 0)
		return 0;
	if (strcmp(iface, ADAPTER_IFACE) && strcmp(iface, DEVICE_IFACE) &&
			strcmp(iface, BATTERY_IFACE))
		return 0;
	/* Changes for a device we haven't heard of are only half a picture */
	if (strcmp(iface, ADAPTER_IFACE) && !by_path(path, false))
		return 0;
	read_props(m, path, iface);
	changed();
	return 0;
}

static void load_all(void) {
	sd_bus_message *reply = NULL;
	ndevices = 0;
	adapter.present = adapter.powered = adapter.discovering = false;
	if (sd_bus_call_method(bus, BLUEZ, "/", "org.freedesktop.DBus.ObjectManager",
			"GetManagedObjects", NULL, &reply, "") < 0)
		return;
	if (sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") >= 0) {
		while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0) {
			const char *path;
			if (sd_bus_message_read(reply, "o", &path) < 0)
				break;
			read_interfaces(reply, path);
			sd_bus_message_exit_container(reply);
		}
		sd_bus_message_exit_container(reply);
	}
	sd_bus_message_unref(reply);
}

/* bluetoothd restarted (or started late) */
static int owner_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *name, *old, *new;
	if (sd_bus_message_read(m, "sss", &name, &old, &new) < 0 || strcmp(name, BLUEZ))
		return 0;
	if (*new) {
		load_all();
		sd_bus_call_method_async(bus, NULL, BLUEZ, "/org/bluez", "org.bluez.AgentManager1",
			"RegisterAgent", NULL, NULL, "os", AGENT_PATH, "NoInputNoOutput");
	} else {
		ndevices = 0;
		adapter.present = adapter.powered = adapter.discovering = false;
	}
	changed();
	return 0;
}

/* ---- the agent: yes for the device we're pairing, no for anything else ---- */

static int agent_reply(sd_bus_message *m, const char *device) {
	if (pairing[0] && device && !strcmp(device, pairing))
		return sd_bus_reply_method_return(m, "");
	return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "not pairing with it");
}

static int agent_o(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *dev = NULL;
	sd_bus_message_read(m, "o", &dev);
	return agent_reply(m, dev);
}

static int agent_confirm(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *dev = NULL;
	uint32_t passkey;
	sd_bus_message_read(m, "ou", &dev, &passkey);
	return agent_reply(m, dev);
}

static int agent_service(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *dev = NULL, *uuid;
	sd_bus_message_read(m, "os", &dev, &uuid);
	return agent_reply(m, dev);
}

static int agent_reject(sd_bus_message *m, void *data, sd_bus_error *ret) {
	return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "no way to enter it");
}

static int agent_ok(sd_bus_message *m, void *data, sd_bus_error *ret) {
	return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable agent_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Release", "", "", agent_ok, 0),
	SD_BUS_METHOD("RequestPinCode", "o", "s", agent_reject, 0),
	SD_BUS_METHOD("DisplayPinCode", "os", "", agent_ok, 0),
	SD_BUS_METHOD("RequestPasskey", "o", "u", agent_reject, 0),
	SD_BUS_METHOD("DisplayPasskey", "ouq", "", agent_ok, 0),
	SD_BUS_METHOD("RequestConfirmation", "ou", "", agent_confirm, 0),
	SD_BUS_METHOD("RequestAuthorization", "o", "", agent_o, 0),
	SD_BUS_METHOD("AuthorizeService", "os", "", agent_service, 0),
	SD_BUS_METHOD("Cancel", "", "", agent_ok, 0),
	SD_BUS_VTABLE_END,
};

/* ---- setup and the main loop ---- */

int bt_init(void) {
	if (sd_bus_open_system(&bus) < 0) {
		bus = NULL;
		return -1;
	}
	sd_bus_add_match(bus, NULL,
		"type='signal',sender='" BLUEZ "',interface='org.freedesktop.DBus.ObjectManager',"
		"member='InterfacesAdded'", interfaces_added, NULL);
	sd_bus_add_match(bus, NULL,
		"type='signal',sender='" BLUEZ "',interface='org.freedesktop.DBus.ObjectManager',"
		"member='InterfacesRemoved'", interfaces_removed, NULL);
	sd_bus_add_match(bus, NULL,
		"type='signal',sender='" BLUEZ "',interface='org.freedesktop.DBus.Properties',"
		"member='PropertiesChanged',path_namespace='/org/bluez'", properties_changed, NULL);
	sd_bus_add_match(bus, NULL,
		"type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',"
		"arg0='" BLUEZ "'", owner_changed, NULL);
	sd_bus_add_object_vtable(bus, NULL, AGENT_PATH, "org.bluez.Agent1", agent_vtable, NULL);
	load_all();
	/* Only used for the pairing we start: BlueZ asks the agent of whoever
	 * called Pair, so this doesn't take over from another agent */
	sd_bus_call_method_async(bus, NULL, BLUEZ, "/org/bluez", "org.bluez.AgentManager1",
		"RegisterAgent", NULL, NULL, "os", AGENT_PATH, "NoInputNoOutput");
	return sd_bus_get_fd(bus);
}

short bt_events(void) {
	int e = bus ? sd_bus_get_events(bus) : 0;
	return e > 0 ? (short)e : POLLIN;
}

void bt_dispatch(void) {
	if (!bus)
		return;
	while (sd_bus_process(bus, NULL) > 0)
		;
	sd_bus_flush(bus);
}

/* ---- what the panel and the bar see ---- */

bool bt_present(void) { return adapter.present; }
bool bt_powered(void) { return adapter.present && adapter.powered; }
bool bt_discovering(void) { return adapter.discovering; }

static int rank(const struct bt_device *d) {
	return d->connected ? 3 : d->paired ? 2 : 1;
}

/* Connected, then paired, then what's nearby (only while scanning, only
 * with a name, nearest first) */
int bt_list(const struct bt_device **out, int max) {
	int n = 0;
	for (int i = 0; i < ndevices && n < max; i++) {
		const struct bt_device *d = &devices[i];
		if (!d->paired && !d->connected &&
				(!adapter.discovering || !d->real_name[0] || !d->has_rssi))
			continue;
		out[n++] = d;
	}
	for (int i = 1; i < n; i++) {
		const struct bt_device *t = out[i];
		int j = i - 1;
		while (j >= 0 && (rank(out[j]) < rank(t) || (rank(out[j]) == rank(t) &&
				rank(t) == 1 && out[j]->rssi < t->rssi))) {
			out[j + 1] = out[j];
			j--;
		}
		out[j + 1] = t;
	}
	return n;
}

/* For the bar: the connected devices' names, and the lowest battery */
bool bt_connected_summary(char *label, size_t len) {
	int n = 0, battery = -1;
	label[0] = '\0';
	for (int i = 0; i < ndevices; i++) {
		struct bt_device *d = &devices[i];
		if (!d->connected)
			continue;
		size_t used = strlen(label);
		snprintf(label + used, len - used, "%s%s", n ? ", " : "", d->name);
		if (d->battery >= 0 && (battery < 0 || d->battery < battery))
			battery = d->battery;
		n++;
	}
	if (n && battery >= 0) {
		size_t used = strlen(label);
		snprintf(label + used, len - used, " · %d%%", battery);
	}
	return n > 0;
}

static void set_adapter_bool(const char *prop, bool on) {
	sd_bus_call_method_async(bus, NULL, BLUEZ, adapter.path, "org.freedesktop.DBus.Properties",
		"Set", NULL, NULL, "ssv", ADAPTER_IFACE, prop, "b", (int)on);
	sd_bus_flush(bus);
}

void bt_set_powered(bool on) {
	if (!bus || !adapter.present)
		return;
	adapter.powered = on; /* at once; BlueZ will say if it didn't happen */
	set_adapter_bool("Powered", on);
	changed();
}

void bt_scan(bool on) {
	if (!bus || !bt_powered() || on == adapter.discovering)
		return;
	sd_bus_call_method_async(bus, NULL, BLUEZ, adapter.path, ADAPTER_IFACE,
		on ? "StartDiscovery" : "StopDiscovery", NULL, NULL, "");
	sd_bus_flush(bus);
}

static void failed(const char *what, struct bt_device *d) {
	char body[200];
	snprintf(body, sizeof(body), "Couldn't %s %s", what, d->name[0] ? d->name : d->address);
	spawn((const char *const[]){"notify-send", "-a", "blissbar", "-i", "bluetooth",
		"Bluetooth", body, NULL});
}

static int connect_reply(sd_bus_message *m, void *data, sd_bus_error *ret) {
	struct bt_device *d = by_path(data, false);
	free(data);
	if (!d)
		return 0;
	bool was_connecting = d->busy == BT_CONNECTING;
	d->busy = BT_IDLE;
	if (sd_bus_message_is_method_error(m, NULL))
		failed(was_connecting ? "connect to" : "disconnect from", d);
	changed();
	return 0;
}

static void call_device(struct bt_device *d, const char *method,
		sd_bus_message_handler_t reply) {
	sd_bus_call_method_async(bus, NULL, BLUEZ, d->path, DEVICE_IFACE, method, reply,
		strdup(d->path), "");
	sd_bus_flush(bus);
}

static int pair_reply(sd_bus_message *m, void *data, sd_bus_error *ret) {
	struct bt_device *d = by_path(data, false);
	free(data);
	pairing[0] = '\0';
	if (!d)
		return 0;
	if (sd_bus_message_is_method_error(m, NULL)) {
		d->busy = BT_IDLE;
		failed("pair with", d);
	} else {
		/* Trusted, so it can come back by itself; then connected */
		sd_bus_call_method_async(bus, NULL, BLUEZ, d->path, "org.freedesktop.DBus.Properties",
			"Set", NULL, NULL, "ssv", DEVICE_IFACE, "Trusted", "b", 1);
		d->busy = BT_CONNECTING;
		call_device(d, "Connect", connect_reply);
	}
	changed();
	return 0;
}

/* Click: connected disconnects, paired connects, new pairs */
void bt_activate(const struct bt_device *cd) {
	struct bt_device *d = cd ? by_path(cd->path, false) : NULL;
	if (!d || d->busy != BT_IDLE || !bus)
		return;
	if (d->connected) {
		d->busy = BT_DISCONNECTING;
		call_device(d, "Disconnect", connect_reply);
	} else if (d->paired) {
		d->busy = BT_CONNECTING;
		call_device(d, "Connect", connect_reply);
	} else {
		/* Scanning slows pairing down and isn't needed any more */
		bt_scan(false);
		d->busy = BT_PAIRING;
		snprintf(pairing, sizeof(pairing), "%s", d->path);
		sd_bus_call_method_async(bus, NULL, BLUEZ, d->path, DEVICE_IFACE, "Pair", pair_reply,
			strdup(d->path), "");
		sd_bus_flush(bus);
	}
	changed();
}

/* Right click on a paired one: forget it */
void bt_forget(const struct bt_device *cd) {
	struct bt_device *d = cd ? by_path(cd->path, false) : NULL;
	if (!d || !d->paired || !bus || !adapter.present)
		return;
	sd_bus_call_method_async(bus, NULL, BLUEZ, adapter.path, ADAPTER_IFACE, "RemoveDevice",
		NULL, NULL, "o", d->path);
	sd_bus_flush(bus);
}
