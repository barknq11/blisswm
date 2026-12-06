#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bar.h"

/* Which interface carries the default route, whether it's Wi-Fi, and its
 * address. Netlink wakes us on any link, address or route change. */

static int nl_fd = -1;

/* The default route's interface from /proc/net/route (IPv4) */
static bool default_iface(char *out, size_t len) {
	FILE *f = fopen("/proc/net/route", "r");
	if (!f)
		return false;
	char line[256], iface[32];
	unsigned long dest, flags;
	bool found = false;
	if (!fgets(line, sizeof(line), f)) { /* header */
		fclose(f);
		return false;
	}
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%31s %lx %*x %lx", iface, &dest, &flags) == 3 &&
				dest == 0 && (flags & 1 /* RTF_UP */)) {
			snprintf(out, len, "%s", iface);
			found = true;
			break;
		}
	}
	fclose(f);
	return found;
}

static void read_ssid(void) {
	bar.net_ssid[0] = '\0';
	FILE *f = popen("nmcli -t -f active,ssid dev wifi 2>/dev/null", "r");
	if (!f)
		return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "yes:", 4)) {
			line[strcspn(line, "\n")] = '\0';
			snprintf(bar.net_ssid, sizeof(bar.net_ssid), "%.63s", line + 4);
			break;
		}
	}
	pclose(f);
}

void net_refresh(void) {
	char iface[32] = "";
	bar.net_up = default_iface(iface, sizeof(iface));
	bool changed_iface = strcmp(iface, bar.net_iface) != 0;
	snprintf(bar.net_iface, sizeof(bar.net_iface), "%s", iface);

	bar.net_ip[0] = '\0';
	bar.net_wifi = false;
	if (bar.net_up) {
		char path[128];
		snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", iface);
		bar.net_wifi = access(path, F_OK) == 0;

		struct ifaddrs *addrs;
		if (getifaddrs(&addrs) == 0) {
			for (struct ifaddrs *a = addrs; a; a = a->ifa_next) {
				if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET ||
						strcmp(a->ifa_name, iface))
					continue;
				inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr,
					bar.net_ip, sizeof(bar.net_ip));
				break;
			}
			freeifaddrs(addrs);
		}
		/* Asking NetworkManager costs a process, so only when it can differ */
		if (bar.net_wifi && (changed_iface || !bar.net_ssid[0]))
			read_ssid();
	}
	if (!bar.net_wifi)
		bar.net_ssid[0] = '\0';
	bar_redraw();
}

int net_init(void) {
	nl_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (nl_fd >= 0) {
		struct sockaddr_nl addr = {
			.nl_family = AF_NETLINK,
			.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE,
		};
		if (bind(nl_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
			close(nl_fd);
			nl_fd = -1;
		}
	}
	net_refresh();
	return nl_fd;
}

void net_readable(void) {
	/* We don't care what changed, only that something did */
	char buf[8192];
	while (recv(nl_fd, buf, sizeof(buf), 0) > 0)
		;
	/* A Wi-Fi roam keeps the interface; look the SSID up again */
	bar.net_ssid[0] = '\0';
	net_refresh();
	if (panel_open_id() == PANEL_NETWORK)
		wifi_refresh("no");
}
