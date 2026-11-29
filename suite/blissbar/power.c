#define _POSIX_C_SOURCE 200809L
#include <stdio.h>

#include "../common/power.h"
#include "bar.h"

/* The power menu, from the button at the bar's right end: lock, suspend,
 * log out, reboot, shut down. The last three ask once more, in the urgent
 * colour, before they act. */

#define PAD 6
#define ROW_HEIGHT 34
#define WIDTH 260
#define TEXT_X 46

static struct {
	int hover; /* row, or -1 */
	int armed; /* row waiting for its second click, or -1 */
} pw;

static void power_open(void) {
	pw.hover = pw.armed = -1;
}

static void power_size(int *width, int *height) {
	*width = WIDTH;
	*height = PAD * 2 + ROW_HEIGHT * POWER_ACTIONS;
}

static void power_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	for (int i = 0; i < POWER_ACTIONS; i++) {
		const struct power_action *a = &power_actions[i];
		double y = PAD + i * ROW_HEIGHT;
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
	if (x < 0 || y < PAD)
		return -1;
	int row = (int)((y - PAD) / ROW_HEIGHT);
	return row < POWER_ACTIONS ? row : -1;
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
	const struct power_action *a = &power_actions[row];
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
