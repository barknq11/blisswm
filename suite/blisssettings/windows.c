#include "settings.h"

/* Windows: how they're laid out, spaced, drawn and how they behave */

static const char *const layouts[] = {"master", "dwindle"};
static const char *const layout_titles[] = {"Master and stack", "Dwindle (spiral)"};

static void windows_draw(void) {
	ui_title("Windows", "Tiling, spacing and effects. Saved in the general block of your config.");

	ui_section("Tiling");
	setting_choice("Layout", "How new windows share the screen", "general", "layout", "layout",
		layouts, layout_titles, 2);
	setting_slider("Master size", "How much of the screen the main window takes", "general",
		"master_ratio", "master_ratio", 0.1, 0.9, 0.05, "%.2f");
	setting_slider("Windows in the master area", NULL, "general", "master_count",
		"master_count", 0, 4, 1, "%.0f");

	ui_section("Spacing");
	setting_slider("Gaps between windows", NULL, "general", "gaps_inner", "gaps_inner", 0, 40,
		1, "%.0f px");
	setting_slider("Gaps at the screen's edges", NULL, "general", "gaps_outer", "gaps_outer",
		0, 60, 1, "%.0f px");
	setting_slider("Border", "A lone window has none", "general", "border", "border", 0, 10, 1,
		"%.0f px");

	ui_section("Effects");
	setting_toggle("Blur", "Frosted glass behind see-through windows and bars", "general",
		"blur", "blur");
	if (cfg_bool("blur", true)) {
		setting_slider("Blur size", NULL, "general", "blur_radius", "blur_radius", 1, 16, 1,
			"%.0f");
		setting_slider("Blur passes", "More is smoother, and costs more", "general",
			"blur_passes", "blur_passes", 1, 6, 1, "%.0f");
	}
	setting_toggle("Shadows", NULL, "general", "shadows", "shadows");
	if (cfg_bool("shadows", true))
		setting_slider("Shadow size", NULL, "general", "shadow_blur", "shadow_blur", 0, 50, 1,
			"%.0f px");
	setting_toggle("Animations", "Windows glide, fade and workspaces slide", "general",
		"animations", "animations");
	if (cfg_bool("animations", true))
		setting_slider("Animation speed", "Shorter is snappier", "general",
			"animation_duration", "animation_duration", 50, 500, 10, "%.0f ms");
	setting_slider("Focused window opacity", "1 is solid", "general", "opacity", "opacity",
		0.5, 1, 0.01, "%.2f");
	setting_slider("Other windows' opacity", NULL, "general", "inactive_opacity",
		"inactive_opacity", 0.5, 1, 0.01, "%.2f");
	setting_slider("Dim other windows", "0 turns it off; videos and fullscreen never dim",
		"general", "dim_inactive", "dim_inactive", 0, 0.6, 0.01, "%.2f");

	ui_section("Behaviour");
	setting_toggle("Focus follows the mouse", "Pointing at a window focuses it", "general",
		"focus_follows_mouse", "focus_follows_mouse");
	setting_toggle("Learn where apps go", "Open each app on the workspace and in the shape "
		"you keep it", "general", "learn_habits", "learn_habits");
	setting_toggle("Bring windows back after logging in", NULL, "general", "restore_session",
		"restore_session");

	ui_section("Games");
	setting_toggle("GameMode for fullscreen games", "Needs gamemoded installed", "general",
		"gamemode", "gamemode");
	setting_toggle("Allow tearing", "Fullscreen games follow their own vsync setting",
		"general", "allow_tearing", "allow_tearing");
	ui_space(12);
}

const struct page windows_page = {
	.name = "Windows",
	.icon = "\xee\xa1\xb1", /* dashboard */
	.draw = windows_draw,
};
