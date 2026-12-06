#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>

#include "settings.h"

/* About: which blisswm, where its config is, and the tools around it */

static char version[64], path[1024];

static void about_open(void) {
	struct json *v = bliss_get("version");
	snprintf(version, sizeof(version), "%s", json_str(json_get(v, "version"), "?"));
	snprintf(path, sizeof(path), "%s", json_str(json_get(v, "config"), "?"));
	json_free(v);
}

static void about_draw(void) {
	ui_title("About", NULL);
	ui_section("blisswm");
	ui_value_row("Version", version);
	ui_value_row("Config file", path);
	if (ui_button_row("Edit the config by hand", "Everything here is a line in it; saving "
			"applies it at once", "Open"))
		run((const char *const[]){"xdg-open", path, NULL});
	if (ui_button_row("Read the config again", NULL, "Reload")) {
		if (bliss("reload"))
			config_refresh();
	}
	ui_section("Shortcuts");
	if (ui_button_row("Every keybind", "Searchable; Enter runs one (Mod+/)", "Show"))
		run((const char *const[]){"blisslaunch", "--keys", NULL});
	if (ui_button_row("Theme and pointer picker", "The quick one (Mod+Shift+t)", "Open"))
		run((const char *const[]){"blisstheme", NULL});
	ui_space(12);
}

const struct page about_page = {
	.name = "About",
	.icon = "\xee\xa2\x8e", /* info */
	.open = about_open,
	.draw = about_draw,
};
