#define _POSIX_C_SOURCE 200809L
#include <string.h>
#include <systemd/sd-bus.h>

#include "bar.h"

/* Do-not-disturb, from blissnotify over D-Bus: its Dnd property, kept up to
 * date by PropertiesChanged, and SetDnd to flip it. The bell shows only
 * while blissnotify is running. HistoryChanged goes to the history panel. */

#define NAME "org.freedesktop.Notifications"
#define PATH "/org/freedesktop/Notifications"
#define IFACE "org.blisswm.Notify"

static void read_dnd(void) {
	sd_bus *bus = tray_bus();
	int on = 0;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	bar.dnd_known = sd_bus_get_property_trivial(bus, NAME, PATH, IFACE, "Dnd", &err, 'b', &on) >= 0;
	sd_bus_error_free(&err);
	bar.dnd = bar.dnd_known && on;
	bar_redraw();
	panel_redraw();
}

static int properties_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *iface;
	if (sd_bus_message_read(m, "s", &iface) >= 0 && !strcmp(iface, IFACE))
		read_dnd();
	return 0;
}

static int history_signal(sd_bus_message *m, void *data, sd_bus_error *ret) {
	history_changed();
	return 0;
}

/* blissnotify started or stopped */
static int owner_changed(sd_bus_message *m, void *data, sd_bus_error *ret) {
	const char *name, *old, *new;
	if (sd_bus_message_read(m, "sss", &name, &old, &new) >= 0 && !strcmp(name, NAME)) {
		if (*new)
			read_dnd();
		else {
			bar.dnd_known = false;
			bar_redraw();
		}
	}
	return 0;
}

void dnd_init(void) {
	sd_bus *bus = tray_bus();
	if (!bus)
		return;
	sd_bus_match_signal(bus, NULL, NAME, PATH, "org.freedesktop.DBus.Properties",
		"PropertiesChanged", properties_changed, NULL);
	sd_bus_match_signal(bus, NULL, NAME, PATH, IFACE, "HistoryChanged", history_signal, NULL);
	sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		"org.freedesktop.DBus", "NameOwnerChanged", owner_changed, NULL);
	read_dnd();
}

void dnd_toggle(void) {
	sd_bus *bus = tray_bus();
	if (!bus || !bar.dnd_known)
		return;
	/* Show it now; the property change confirms it */
	bar.dnd = !bar.dnd;
	bar_redraw();
	sd_bus_call_method_async(bus, NULL, NAME, PATH, IFACE, "SetDnd", NULL, NULL, "s", "toggle");
	sd_bus_flush(bus);
}
