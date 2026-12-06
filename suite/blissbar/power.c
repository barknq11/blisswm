#define _POSIX_C_SOURCE 200809L
#include <stdio.h>

#include "../common/power.h"
#include "bar.h"

/* The power menu, from the button at the bar's right end: Settings, then
 * lock, suspend, log out, reboot, shut down. The last three ask once more,
 * in the urgent colour, before they act. */

#define PAD 6
#define ROW_HEIGHT 34
#define WIDTH 260
#define TEXT_X 46
#define DIVIDER 9 /* between Settings and the power actions */
#define ROWS (POWER_ACTIONS + 1) /* row 0 is Settings */

static struct {
	int hover; /* row, or -1 */
	int armed; /* row waiting for its second click, or -1 */
} pw;

static void power_open(void) {
	pw.hover = pw.armed = -1;
}

static void power_size(int *width, int *height) {
	*width = WIDTH;
	*height = PAD * 2 + ROW_HEIGHT * ROWS + DIVIDER;
}

static double row_y(int row) {
	return PAD + row * ROW_HEIGHT + (row > 0 ? DIVIDER : 0);
}

static void power_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	panel_fill(cr, 12, row_y(1) - DIVIDER / 2.0 - 0.5, width - 24, 1, th->border);
	for (int i = 0; i < ROWS; i++) {
		static const struct power_action settings = {
			.label = "Settings", .icon = "\xee\xa2\xb8", /* settings */
		};
		const struct power_action *a = i ? &power_actions[i - 1] : &settings;
		double y = row_y(i);
		bool armed = pw.armed == i, lit = pw.hover == i;
		struct color fg = th->text, icon = th->accent;
		if (armed) {
			panel_fill(cr, 1, y, width - 2, ROW_HEIGHT, th->urgent);
			fg = icon = th->bg;
		} else if (lit) {
			panel_fill(cr, 1, y, width - 2, ROW_HEIGHT, th->accent);
			fg = icon = th->bg;
		}
		panel_text_centred(cr, PF_ICON, a->icon, 8, y, TEXT_X - 16, ROW_HEIGHT, icon);
		char label[48];
		snprintf(label, sizeof(label), armed ? "%s? Click again" : "%s", a->label);
		int tw, tth;
		panel_text_size(cr, PF_TEXT, label, 0, 0, false, &tw, &tth);
		panel_text(cr, PF_TEXT, label, TEXT_X, y + (ROW_HEIGHT - tth) / 2.0, fg, 0, 0, false);
	}
}

static int row_at(double x, double y) {
	if (x < 0)
		return -1;
	for (int i = 0; i < ROWS; i++)
		if (y >= row_y(i) && y < row_y(i) + ROW_HEIGHT)
			return i;
	return -1;
}

static bool power_motion(double x, double y) {
	int row = row_at(x, y);
	if (row == pw.hover)
		return false;
	pw.hover = row;
	return true;
}

static void power_press(double x, double y, uint32_t button) {
	int row = row_at(x, y);
	if (row < 0)
		return;
	if (row == 0) {
		panel_close();
		spawn((const char *const[]){"blisssettings", NULL});
		return;
	}
	const struct power_action *a = &power_actions[row - 1];
	if (a->confirm && pw.armed != row) {
		pw.armed = row;
		return;
	}
	panel_close();
	spawn((const char *const[]){"sh", "-c", a->command, NULL});
}

const struct panel_kind power_panel = {
	.open = power_open,
	.size = power_size,
	.draw = power_draw,
	.motion = power_motion,
	.press = power_press,
};
