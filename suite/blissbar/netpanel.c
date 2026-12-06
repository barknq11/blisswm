#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"

/* The network panel, from the network icon (or the Bluetooth one, shown
 * while something is connected): the cable, Wi-Fi and Bluetooth.
 *
 *   Wired      each Ethernet port: connected, unplugged; click connects
 *   Wi-Fi      on/off; the networks in range, the connected and saved ones
 *              first; click connects (asking for a password if needed) or
 *              disconnects, right click forgets a saved one
 *   Bluetooth  on/off and scan; paired devices, and nearby ones while
 *              scanning; click connects, disconnects or pairs, right click
 *              forgets
 *
 * Lists longer than the room scroll with the wheel. */

#define WIDTH 340
#define PAD 14
#define SECTION 30
#define ROW 40
#define NOTE 30 /* a one-line note in place of a list */
#define MIN_ROWS 3
#define MAX_ROWS 5
#define SWITCH_W 30
#define SWITCH_H 16
#define WIFI_REFRESH_S 10
#define SCAN_S 30

#define ICON_LAN "\xee\xac\xaf"
#define ICON_LOCK "\xee\xa2\x97"
#define ICON_SCAN "\xee\x97\x95"       /* refresh */
#define ICON_BT "\xee\x86\xa7"
#define ICON_BT_ON "\xee\x86\xa8"
#define ICON_HEADPHONES "\xef\x80\x9f"
#define ICON_KEYBOARD "\xee\x8c\x92"
#define ICON_MOUSE "\xee\x8c\xa3"
#define ICON_PHONE "\xee\x8c\xac"
#define ICON_SPEAKER "\xee\x8c\xad"
#define ICON_GAMEPAD "\xee\xa8\xa8"
#define ICON_DEVICE "\xee\x8c\xb7"
static const char *const wifi_bars[] = {
	"\xef\x82\xb0", "\xee\xaf\xa4", "\xee\xaf\x96", "\xee\xaf\xa1", "\xee\x87\x98",
};

enum target_kind { T_WIRED, T_WIFI, T_WIFI_SWITCH, T_BT, T_BT_SWITCH, T_BT_SCAN };

struct target {
	enum target_kind kind;
	int index;
	double x, y, w, h;
};

static struct {
	bool open;
	int wifi_room, bt_room; /* rows, or 0 for a note */
	int wifi_top, bt_top;   /* scrolled past */
	int wifi_y, bt_y;       /* where the lists start, as drawn */
	struct target targets[32];
	int ntargets;
	int hover; /* target, or -1 */
	enum target_kind hover_kind; /* what it is: targets are rebuilt on each draw */
	int hover_index;
	int tick_fd;
	time_t opened_at, last_refresh, scan_started;
	const struct bt_device *bt[MAX_BT];
	int nbt;
} np = {.hover = -1, .tick_fd = -1};

void netpanel_changed(void) {
	if (panel_open_id() == PANEL_NETWORK)
		panel_redraw();
}

int netpanel_tick_fd(void) {
	if (np.tick_fd < 0)
		np.tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	return np.tick_fd;
}

static void arm(bool on) {
	struct itimerspec spec = {0};
	if (on)
		spec.it_value.tv_sec = spec.it_interval.tv_sec = 1;
	timerfd_settime(netpanel_tick_fd(), 0, &spec, NULL);
}

void netpanel_tick(void) {
	uint64_t n;
	if (read(netpanel_tick_fd(), &n, sizeof(n)) <= 0 || !np.open)
		return;
	time_t now = time(NULL);
	if (now - np.last_refresh >= WIFI_REFRESH_S && wifi_hw() && wifi_enabled()) {
		np.last_refresh = now;
		wifi_refresh("auto");
	}
	if (bt_discovering() && np.scan_started && now - np.scan_started >= SCAN_S) {
		np.scan_started = 0;
		bt_scan(false);
	}
	netpanel_changed(); /* the scanning dots */
}

/* ---- opening ---- */

static int clamp_rows(int n) {
	return n < MIN_ROWS ? MIN_ROWS : n > MAX_ROWS ? MAX_ROWS : n;
}

static void net_open(void) {
	np.open = true;
	np.hover = -1;
	np.wifi_top = np.bt_top = 0;
	wifi_refresh_now();
	np.nbt = bt_list(np.bt, MAX_BT);
	np.wifi_room = wifi_hw() ? clamp_rows(wifi_count()) : 0;
	np.bt_room = bt_present() ? clamp_rows(np.nbt) : 0;
	np.opened_at = np.last_refresh = time(NULL);
	/* A fresh look around, without waiting for it */
	if (wifi_hw() && wifi_enabled())
		wifi_refresh("auto");
	arm(true);
}

static void net_close(void) {
	np.open = false;
	arm(false);
	if (np.scan_started)
		bt_scan(false);
	np.scan_started = 0;
}

static int wired_height(void) {
	return wired_count() ? SECTION + wired_count() * ROW : 0;
}

static void net_size(int *width, int *height) {
	*width = WIDTH;
	*height = PAD / 2 + wired_height() +
		SECTION + (np.wifi_room ? np.wifi_room * ROW : NOTE) +
		SECTION + (np.bt_room ? np.bt_room * ROW : NOTE) + PAD / 2;
}

/* ---- drawing ---- */

static void add_target(enum target_kind k, int index, double x, double y, double w, double h) {
	if (np.ntargets < (int)(sizeof(np.targets) / sizeof(np.targets[0])))
		np.targets[np.ntargets++] = (struct target){k, index, x, y, w, h};
}

static bool lit(enum target_kind k, int index) {
	return np.hover >= 0 && np.hover_kind == k && np.hover_index == index;
}

/* An on/off switch, square like everything else */
static void draw_switch(cairo_t *cr, double x, double y, bool on, bool hover) {
	struct theme *th = &bar.theme;
	panel_fill(cr, x, y, SWITCH_W, SWITCH_H, on ? th->accent : th->surface);
	if (hover && !on) {
		theme_set_color(cr, th->border);
		cairo_set_line_width(cr, 1);
		cairo_rectangle(cr, x + 0.5, y + 0.5, SWITCH_W - 1, SWITCH_H - 1);
		cairo_stroke(cr);
	}
	double k = SWITCH_H - 6;
	panel_fill(cr, on ? x + SWITCH_W - 3 - k : x + 3, y + 3, k, k, on ? th->bg : th->muted);
}

static void header(cairo_t *cr, const char *title, int y) {
	panel_text(cr, PF_BOLD, title, PAD, y + 9, bar.theme.text, 0, 0, false);
}

static double header_switch(cairo_t *cr, enum target_kind k, int y, bool on) {
	double x = WIDTH - PAD - SWITCH_W, sy = y + (SECTION - SWITCH_H) / 2.0 + 2;
	draw_switch(cr, x, sy, on, lit(k, 0));
	add_target(k, 0, x - 4, y + 2, SWITCH_W + 8, SECTION - 2);
	return x;
}

static void note(cairo_t *cr, const char *s, int y) {
	panel_text(cr, PF_SMALL, s, PAD + 28, y + 8, bar.theme.muted, WIDTH - 2 * PAD - 28, 1,
		false);
}

/* A row: icon, a name over a line of detail, a hint on the right when the
 * pointer is on it */
static void draw_row(cairo_t *cr, int y, enum target_kind k, int index, const char *icon,
		bool active, const char *name, const char *detail, const char *badge,
		const char *hint) {
	struct theme *th = &bar.theme;
	bool hover = lit(k, index);
	if (hover)
		panel_fill(cr, 4, y, WIDTH - 8, ROW, th->surface);
	panel_text_centred(cr, PF_ICON, icon, PAD - 4, y, 26, ROW, active ? th->accent : th->text);
	int right = WIDTH - PAD;
	if (hover && hint) {
		int w, h;
		panel_text_size(cr, PF_SMALL, hint, 0, 0, false, &w, &h);
		right -= w;
		panel_text(cr, PF_SMALL, hint, right, y + (ROW - h) / 2.0, th->accent, 0, 0, false);
		right -= 8;
	} else if (badge) {
		int w, h;
		panel_text_size(cr, PF_ICON, badge, 0, 0, false, &w, &h);
		right -= w;
		panel_text(cr, PF_ICON, badge, right, y + (ROW - h) / 2.0, th->muted, 0, 0, false);
		right -= 8;
	}
	int tx = PAD + 28, tw = right - tx;
	panel_text(cr, active ? PF_BOLD : PF_TEXT, name, tx, y + 4, th->text, tw, 1, false);
	panel_text(cr, PF_SMALL, detail, tx, y + 21, th->muted, tw, 1, false);
	add_target(k, index, 4, y, WIDTH - 8, ROW);
}

static const char *dots(void) {
	static const char *const d[] = {"", ".", "..", "..."};
	return d[time(NULL) % 4];
}

static int draw_wired(cairo_t *cr, int y) {
	if (!wired_count())
		return y;
	header(cr, "Wired", y);
	y += SECTION;
	for (int i = 0; i < wired_count(); i++, y += ROW) {
		const struct wired_dev *d = wired_dev(i);
		char detail[128];
		if (d->connected) {
			bool ours = !strcmp(bar.net_iface, d->dev) && bar.net_ip[0];
			snprintf(detail, sizeof(detail), "Connected%s%s", ours ? " · " : "",
				ours ? bar.net_ip : "");
		} else {
			snprintf(detail, sizeof(detail), "%s", d->connecting ? "Connecting…" :
				d->unplugged ? "Cable unplugged" : "Disconnected");
		}
		draw_row(cr, y, T_WIRED, i, ICON_LAN, d->connected,
			d->connected && d->conn[0] ? d->conn : "Ethernet", detail, NULL,
			!d->connected && !d->unplugged && !d->connecting ? "Connect" : NULL);
	}
	return y;
}

static int draw_wifi(cairo_t *cr, int y) {
	header(cr, "Wi-Fi", y);
	if (wifi_hw())
		header_switch(cr, T_WIFI_SWITCH, y, wifi_enabled());
	y += SECTION;
	if (!np.wifi_room) {
		note(cr, "No Wi-Fi adapter", y);
		return y + NOTE;
	}
	np.wifi_y = y;
	int n = wifi_count();
	if (!wifi_enabled()) {
		note(cr, "Wi-Fi is off", y);
	} else if (!n) {
		char s[64];
		snprintf(s, sizeof(s), "Looking for networks%s", dots());
		note(cr, s, y);
	}
	if (np.wifi_top > n - np.wifi_room)
		np.wifi_top = n - np.wifi_room > 0 ? n - np.wifi_room : 0;
	for (int r = 0; wifi_enabled() && r < np.wifi_room && np.wifi_top + r < n; r++) {
		int i = np.wifi_top + r;
		const struct wifi_net *w = wifi_net(i);
		bool busy = !strcmp(wifi_busy(), w->ssid);
		char detail[64];
		snprintf(detail, sizeof(detail), "%s", busy ? (w->active ? "Disconnecting…" :
			"Connecting…") : w->active ? "Connected" : w->saved ? "Saved" :
			w->secured ? "Secured" : "Open");
		int bars = w->signal >= 80 ? 4 : w->signal >= 60 ? 3 : w->signal >= 40 ? 2 :
			w->signal >= 20 ? 1 : 0;
		draw_row(cr, y + r * ROW, T_WIFI, i, wifi_bars[bars], w->active, w->ssid, detail,
			w->secured ? ICON_LOCK : NULL,
			busy ? NULL : w->active ? "Disconnect" : "Connect");
	}
	return y + np.wifi_room * ROW;
}

static const char *bt_icon(const struct bt_device *d) {
	const char *i = d->icon;
	if (strstr(i, "headset") || strstr(i, "headphone"))
		return ICON_HEADPHONES;
	if (strstr(i, "keyboard"))
		return ICON_KEYBOARD;
	if (strstr(i, "mouse") || strstr(i, "tablet"))
		return ICON_MOUSE;
	if (strstr(i, "phone"))
		return ICON_PHONE;
	if (strstr(i, "audio"))
		return ICON_SPEAKER;
	if (strstr(i, "gaming") || strstr(i, "joystick"))
		return ICON_GAMEPAD;
	return ICON_DEVICE;
}

static int draw_bt(cairo_t *cr, int y) {
	struct theme *th = &bar.theme;
	header(cr, "Bluetooth", y);
	if (bt_present()) {
		double sx = header_switch(cr, T_BT_SWITCH, y, bt_powered());
		if (bt_powered()) {
			/* Scan: a refresh button, or "scanning..." while it does */
			double bx = sx - 12 - 26;
			if (bt_discovering()) {
				char s[32];
				snprintf(s, sizeof(s), "scanning%s", dots());
				int w, h;
				panel_text_size(cr, PF_SMALL, "scanning...", 0, 0, false, &w, &h);
				panel_text(cr, PF_SMALL, s, sx - 12 - w, y + (SECTION - h) / 2.0 + 2,
					th->accent, 0, 0, false);
				add_target(T_BT_SCAN, 0, sx - 16 - w, y + 2, w + 8, SECTION - 2);
			} else {
				if (lit(T_BT_SCAN, 0))
					panel_fill(cr, bx, y + 4, 26, SECTION - 6, th->surface);
				panel_text_centred(cr, PF_ICON, ICON_SCAN, bx, y + 4, 26, SECTION - 6,
					lit(T_BT_SCAN, 0) ? th->accent : th->text);
				add_target(T_BT_SCAN, 0, bx, y + 2, 26, SECTION - 2);
			}
		}
	}
	y += SECTION;
	if (!np.bt_room) {
		note(cr, "No Bluetooth adapter", y);
		return y + NOTE;
	}
	np.bt_y = y;
	np.nbt = bt_list(np.bt, MAX_BT);
	if (!bt_powered()) {
		note(cr, "Bluetooth is off", y);
		return y + np.bt_room * ROW;
	}
	if (!np.nbt)
		note(cr, "No devices yet: scan to find one", y);
	if (np.bt_top > np.nbt - np.bt_room)
		np.bt_top = np.nbt - np.bt_room > 0 ? np.nbt - np.bt_room : 0;
	for (int r = 0; r < np.bt_room && np.bt_top + r < np.nbt; r++) {
		int i = np.bt_top + r;
		const struct bt_device *d = np.bt[i];
		char detail[64];
		if (d->busy == BT_CONNECTING)
			snprintf(detail, sizeof(detail), "Connecting…");
		else if (d->busy == BT_DISCONNECTING)
			snprintf(detail, sizeof(detail), "Disconnecting…");
		else if (d->busy == BT_PAIRING)
			snprintf(detail, sizeof(detail), "Pairing…");
		else if (d->connected && d->battery >= 0)
			snprintf(detail, sizeof(detail), "Connected · %d%%", d->battery);
		else
			snprintf(detail, sizeof(detail), "%s", d->connected ? "Connected" :
				d->paired ? "Paired" : "Nearby");
		draw_row(cr, y + r * ROW, T_BT, i, bt_icon(d), d->connected,
			d->name[0] ? d->name : d->address, detail, NULL,
			d->busy != BT_IDLE ? NULL : d->connected ? "Disconnect" :
			d->paired ? "Connect" : "Pair");
	}
	return y + np.bt_room * ROW;
}

static void net_draw(cairo_t *cr, int width, int height) {
	np.ntargets = 0;
	int y = PAD / 2;
	y = draw_wired(cr, y);
	y = draw_wifi(cr, y);
	draw_bt(cr, y);
}

/* ---- the pointer ---- */

static int target_at(double x, double y) {
	if (x < 0)
		return -1;
	/* Later ones (switches, scan) sit on top of the headers */
	for (int i = np.ntargets - 1; i >= 0; i--) {
		struct target *t = &np.targets[i];
		if (panel_inside(x, y, t->x, t->y, t->w, t->h))
			return i;
	}
	return -1;
}

static double last_x = -1, last_y = -1;

static bool net_motion(double x, double y) {
	last_x = x;
	last_y = y;
	int t = target_at(x, y);
	enum target_kind k = t >= 0 ? np.targets[t].kind : 0;
	int index = t >= 0 ? np.targets[t].index : -1;
	if ((t < 0) == (np.hover < 0) && k == np.hover_kind && index == np.hover_index)
		return false;
	np.hover = t;
	np.hover_kind = k;
	np.hover_index = index;
	return true;
}

static void net_press(double x, double y, uint32_t button) {
	enum { LEFT = 0x110, RIGHT = 0x111 };
	int ti = target_at(x, y);
	if (ti < 0)
		return;
	struct target t = np.targets[ti];
	switch (t.kind) {
	case T_WIRED:
		if (button == LEFT)
			wired_connect(t.index);
		break;
	case T_WIFI:
		if (button == LEFT)
			wifi_activate(t.index);
		else if (button == RIGHT)
			wifi_forget(t.index);
		break;
	case T_WIFI_SWITCH:
		wifi_set_enabled(!wifi_enabled());
		if (wifi_enabled())
			wifi_refresh("yes");
		break;
	case T_BT:
		if (t.index < np.nbt) {
			if (button == LEFT)
				bt_activate(np.bt[t.index]);
			else if (button == RIGHT)
				bt_forget(np.bt[t.index]);
		}
		break;
	case T_BT_SWITCH:
		bt_set_powered(!bt_powered());
		break;
	case T_BT_SCAN:
		if (bt_discovering()) {
			np.scan_started = 0;
			bt_scan(false);
		} else {
			np.scan_started = time(NULL);
			bt_scan(true);
		}
		break;
	}
}

/* The wheel scrolls whichever list the pointer is over */
static void net_scroll(int steps) {
	if (last_y < 0)
		return;
	if (np.wifi_room && last_y >= np.wifi_y && last_y < np.wifi_y + np.wifi_room * ROW) {
		int max = wifi_count() - np.wifi_room;
		np.wifi_top += steps;
		np.wifi_top = np.wifi_top > max ? max : np.wifi_top;
		np.wifi_top = np.wifi_top < 0 ? 0 : np.wifi_top;
	} else if (np.bt_room && last_y >= np.bt_y && last_y < np.bt_y + np.bt_room * ROW) {
		int max = np.nbt - np.bt_room;
		np.bt_top += steps;
		np.bt_top = np.bt_top > max ? max : np.bt_top;
		np.bt_top = np.bt_top < 0 ? 0 : np.bt_top;
	}
}

const struct panel_kind network_panel = {
	.open = net_open,
	.close = net_close,
	.size = net_size,
	.draw = net_draw,
	.motion = net_motion,
	.press = net_press,
	.scroll = net_scroll,
};
