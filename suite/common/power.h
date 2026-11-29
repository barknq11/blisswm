#ifndef BLISS_POWER_H
#define BLISS_POWER_H

#include <stdbool.h>

/* The power menu's choices, shared by the bar's power panel and
 * `blisslaunch --power`. The ones you can't take back ask twice. */

struct power_action {
	const char *icon;  /* Material Symbols, UTF-8 */
	const char *label;
	const char *command; /* run with sh -c */
	bool confirm;
};

static const struct power_action power_actions[] = {
	{"\xee\xa2\x97", "Lock", "loginctl lock-session", false},              /* lock */
	{"\xee\xbd\x84", "Suspend",
		"loginctl lock-session; sleep 0.5; systemctl suspend", false},      /* bedtime */
	{"\xee\xa6\xba", "Log out", "blissctl quit", true},                   /* logout */
	{"\xee\x81\x82", "Reboot", "systemctl reboot", true},                 /* replay */
	{"\xee\xa2\xac", "Shut down", "systemctl poweroff", true},            /* power_settings_new */
};

#define POWER_ACTIONS (int)(sizeof(power_actions) / sizeof(power_actions[0]))
#define POWER_ICON "\xee\xa2\xac" /* power_settings_new */

#endif
