#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bar.h"

/* Wired and Wi-Fi through NetworkManager's nmcli, in the background:
 * the devices, whether the Wi-Fi radio is on, the networks in range and
 * which of them are saved. Connecting to a new secured network asks for its
 * password with blisslaunch. */

static struct wifi_net nets[MAX_WIFI];
static int nnets;
static struct wired_dev wired[MAX_WIRED];
static int nwired;
static bool hw, enabled, refreshing, again;
static char again_rescan[8];
static char busy[64]; /* the SSID being connected to or forgotten */

/* nmcli -t: fields split on ':', with '\:' and '\\' for the literal ones */
static int split_terse(char *line, char *fields[], int max) {
	int n = 0;
	char *w = line, *r = line;
	fields[n++] = w;
	while (*r) {
		if (r[0] == '\\' && r[1]) {
			*w++ = r[1];
			r += 2;
		} else if (*r == ':' && n < max) {
			*w++ = '\0';
			r++;
			fields[n++] = w;
		} else {
			*w++ = *r++;
		}
	}
	*w = '\0';
	return n;
}

static void sort_nets(void) {
	/* The connected one first, then saved ones, then by signal */
	for (int i = 1; i < nnets; i++) {
		struct wifi_net t = nets[i];
		int j = i - 1;
		while (j >= 0) {
			struct wifi_net *a = &nets[j];
			int ka = a->active * 1000 + a->saved * 200 + a->signal;
			int kt = t.active * 1000 + t.saved * 200 + t.signal;
			if (ka >= kt)
				break;
			nets[j + 1] = nets[j];
			j--;
		}
		nets[j + 1] = t;
	}
}

static void refreshed(int status, char *out, void *data) {
	refreshing = false;
	char saved[32][64];
	int nsaved = 0;
	nnets = nwired = 0;
	hw = false;
	enum { NONE, DEV, RADIO, SAVED, LIST } section = NONE;
	for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
		if (!strcmp(line, "@dev")) {
			section = DEV;
			continue;
		} else if (!strcmp(line, "@radio")) {
			section = RADIO;
			continue;
		} else if (!strcmp(line, "@saved")) {
			section = SAVED;
			continue;
		} else if (!strcmp(line, "@list")) {
			section = LIST;
			continue;
		}
		char *f[6];
		int n = split_terse(line, f, 6);
		if (section == DEV && n >= 4) {
			if (!strcmp(f[1], "wifi")) {
				hw = true;
			} else if (!strcmp(f[1], "ethernet") && nwired < MAX_WIRED) {
				struct wired_dev *d = &wired[nwired++];
				snprintf(d->dev, sizeof(d->dev), "%s", f[0]);
				snprintf(d->conn, sizeof(d->conn), "%s", f[3]);
				d->connected = !strncmp(f[2], "connected", 9);
				d->unplugged = !strcmp(f[2], "unavailable");
				d->connecting = !strncmp(f[2], "connecting", 10);
			}
		} else if (section == RADIO) {
			enabled = !strcmp(f[0], "enabled");
		} else if (section == SAVED && n >= 2 && !strcmp(f[1], "802-11-wireless") &&
				nsaved < 32) {
			snprintf(saved[nsaved++], 64, "%s", f[0]);
		} else if (section == LIST && n >= 4 && f[1][0]) {
			/* One row per name: the strongest of its access points */
			struct wifi_net *w = NULL;
			for (int i = 0; i < nnets && !w; i++)
				if (!strcmp(nets[i].ssid, f[1]))
					w = &nets[i];
			if (!w) {
				if (nnets == MAX_WIFI)
					continue;
				w = &nets[nnets++];
				*w = (struct wifi_net){0};
				snprintf(w->ssid, sizeof(w->ssid), "%s", f[1]);
			}
			int signal = atoi(f[2]);
			if (signal > w->signal)
				w->signal = signal;
			w->active |= !strcmp(f[0], "*");
			w->secured |= f[3][0] && strcmp(f[3], "--");
		}
	}
	for (int i = 0; i < nnets; i++)
		for (int j = 0; j < nsaved; j++)
			if (!strcmp(nets[i].ssid, saved[j]))
				nets[i].saved = true;
	sort_nets();
	if (again) {
		again = false;
		wifi_refresh(again_rescan);
	}
	netpanel_changed();
}

/* rescan: "no" uses what NetworkManager saw last, "auto" scans if that's
 * old, "yes" scans now */
void wifi_refresh(const char *rescan) {
	if (refreshing) {
		again = true;
		snprintf(again_rescan, sizeof(again_rescan), "%s", rescan);
		return;
	}
	refreshing = proc_run(
		"echo @dev; nmcli -t -f DEVICE,TYPE,STATE,CONNECTION dev; "
		"echo @radio; nmcli -t radio wifi; "
		"echo @saved; nmcli -t -f NAME,TYPE con show; "
		"echo @list; nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY dev wifi list --rescan \"$1\"",
		(const char *const[]){rescan, NULL}, refreshed, NULL);
}

/* The first refresh, at open, waits for its answer: the panel's height
 * depends on how many rows there are */
void wifi_refresh_now(void) {
	if (refreshing)
		return;
	FILE *f = popen(
		"{ echo @dev; nmcli -t -f DEVICE,TYPE,STATE,CONNECTION dev; "
		"echo @radio; nmcli -t radio wifi; "
		"echo @saved; nmcli -t -f NAME,TYPE con show; "
		"echo @list; nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY dev wifi list --rescan no; "
		"} 2>/dev/null", "r");
	if (!f)
		return;
	size_t cap = 16384, len = 0, n;
	char *buf = malloc(cap);
	while (buf && (n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
		len += n;
		if (len + 1 >= cap) {
			char *grown = realloc(buf, cap *= 2);
			if (!grown)
				free(buf);
			buf = grown;
		}
	}
	pclose(f);
	if (!buf)
		return;
	buf[len] = '\0';
	refreshing = true;
	refreshed(0, buf, NULL);
	free(buf);
}

bool wifi_hw(void) { return hw; }
bool wifi_enabled(void) { return enabled; }
int wifi_count(void) { return nnets; }
const struct wifi_net *wifi_net(int i) { return i >= 0 && i < nnets ? &nets[i] : NULL; }
int wired_count(void) { return nwired; }
const struct wired_dev *wired_dev(int i) { return i >= 0 && i < nwired ? &wired[i] : NULL; }
const char *wifi_busy(void) { return busy; }

static void action_done(int status, char *out, void *data) {
	char *what = data;
	if (status != 0 && status != 2) /* 2: the password prompt was cancelled */
		spawn((const char *const[]){"notify-send", "-a", "blissbar", "-i",
			"network-wireless", "Wi-Fi", what, NULL});
	free(what);
	busy[0] = '\0';
	wifi_refresh("no");
}

void wifi_set_enabled(bool on) {
	enabled = on;
	if (!on)
		nnets = 0;
	proc_run("nmcli radio wifi \"$1\"", (const char *const[]){on ? "on" : "off", NULL},
		action_done, strdup("Couldn't switch Wi-Fi"));
	netpanel_changed();
}

/* Click: the connected one disconnects; others connect, asking for a
 * password if one is needed and NetworkManager doesn't have it */
void wifi_activate(int i) {
	if (i < 0 || i >= nnets || busy[0])
		return;
	struct wifi_net *w = &nets[i];
	char msg[160];
	snprintf(busy, sizeof(busy), "%s", w->ssid);
	if (w->active) {
		snprintf(msg, sizeof(msg), "Couldn't disconnect from %s", w->ssid);
		proc_run("nmcli con down id \"$1\" >/dev/null 2>&1",
			(const char *const[]){w->ssid, NULL}, action_done, strdup(msg));
	} else {
		snprintf(msg, sizeof(msg), "Couldn't connect to %s", w->ssid);
		proc_run(
			"nmcli -w 40 dev wifi connect \"$1\" >/dev/null 2>&1 && exit 0; "
			"[ \"$2\" = 1 ] || exit 1; "
			"nmcli con delete id \"$1\" >/dev/null 2>&1; "
			"pw=$(blisslaunch --password \"Password for $1\") || exit 2; "
			"nmcli -w 40 dev wifi connect \"$1\" password \"$pw\" >/dev/null 2>&1",
			(const char *const[]){w->ssid, w->secured ? "1" : "0", NULL},
			action_done, strdup(msg));
	}
	netpanel_changed();
}

void wifi_forget(int i) {
	if (i < 0 || i >= nnets || !nets[i].saved || busy[0])
		return;
	char msg[160];
	snprintf(msg, sizeof(msg), "Couldn't forget %s", nets[i].ssid);
	snprintf(busy, sizeof(busy), "%s", nets[i].ssid);
	proc_run("nmcli con delete id \"$1\" >/dev/null 2>&1",
		(const char *const[]){nets[i].ssid, NULL}, action_done, strdup(msg));
	netpanel_changed();
}

void wired_connect(int i) {
	if (i < 0 || i >= nwired || wired[i].connected || wired[i].unplugged)
		return;
	wired[i].connecting = true;
	proc_run("nmcli dev connect \"$1\" >/dev/null 2>&1",
		(const char *const[]){wired[i].dev, NULL}, action_done,
		strdup("Couldn't connect the cable"));
	netpanel_changed();
}
