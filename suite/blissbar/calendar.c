#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>

#include "bar.h"

/* The calendar, from the clock: a month of square day cells, weeks from
 * Monday, today in the accent colour. The arrows or the wheel change the
 * month; clicking the title comes back to this one. */

#define PAD 14
#define CELL 34
#define TITLE_HEIGHT 28
#define WEEKDAY_HEIGHT 24
#define GAP 8
#define WIDTH (PAD * 2 + CELL * 7)
#define HEIGHT (PAD + TITLE_HEIGHT + GAP + WEEKDAY_HEIGHT + CELL * 6 + PAD)
#define GRID_Y (PAD + TITLE_HEIGHT + GAP + WEEKDAY_HEIGHT)

#define ICON_PREV "\xee\x97\x8b" /* chevron_left */
#define ICON_NEXT "\xee\x97\x8c" /* chevron_right */

enum hover { H_NONE, H_TITLE, H_PREV, H_NEXT, H_DAY };

static struct {
	int year, month; /* shown; month 0-11 */
	enum hover hover;
	int hover_day;   /* grid cell 0-41 */
} cal;

static void this_month(void) {
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	cal.year = tm.tm_year + 1900;
	cal.month = tm.tm_mon;
}

static void step_month(int by) {
	cal.month += by;
	while (cal.month < 0) {
		cal.month += 12;
		cal.year--;
	}
	while (cal.month > 11) {
		cal.month -= 12;
		cal.year++;
	}
}

static int days_in(int year, int month) {
	static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
	return month == 1 && leap ? 29 : days[month];
}

/* 0 for Monday */
static int weekday_of_first(int year, int month) {
	struct tm tm = {.tm_year = year - 1900, .tm_mon = month, .tm_mday = 1, .tm_hour = 12};
	mktime(&tm);
	return (tm.tm_wday + 6) % 7;
}

static void cal_open(void) {
	this_month();
	cal.hover = H_NONE;
}

static void cal_size(int *width, int *height) {
	*width = WIDTH;
	*height = HEIGHT;
}

static void cal_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	static const char *const months[] = {"January", "February", "March", "April", "May",
		"June", "July", "August", "September", "October", "November", "December"};
	char title[32];
	snprintf(title, sizeof(title), "%s %d", months[cal.month], cal.year);
	int tw, tth;
	panel_text_size(cr, PF_TITLE, title, 0, 0, false, &tw, &tth);
	panel_text(cr, PF_TITLE, title, PAD + 4, PAD + (TITLE_HEIGHT - tth) / 2.0,
		cal.hover == H_TITLE ? th->accent : th->text, 0, 0, false);

	/* The arrows, square buttons at the right */
	int ax = WIDTH - PAD - TITLE_HEIGHT * 2;
	for (int i = 0; i < 2; i++) {
		int x = ax + i * TITLE_HEIGHT;
		bool lit = cal.hover == (i ? H_NEXT : H_PREV);
		if (lit)
			panel_fill(cr, x, PAD, TITLE_HEIGHT, TITLE_HEIGHT, th->surface);
		panel_text_centred(cr, PF_ICON, i ? ICON_NEXT : ICON_PREV, x, PAD,
			TITLE_HEIGHT, TITLE_HEIGHT, lit ? th->accent : th->text);
	}

	static const char *const days[] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
	for (int i = 0; i < 7; i++)
		panel_text_centred(cr, PF_SMALL, days[i], PAD + i * CELL,
			PAD + TITLE_HEIGHT + GAP, CELL, WEEKDAY_HEIGHT, i >= 5 ? th->accent : th->muted);
	panel_fill(cr, PAD, GRID_Y - 1, CELL * 7, 1, th->border);

	time_t now = time(NULL);
	struct tm today;
	localtime_r(&now, &today);
	int first = weekday_of_first(cal.year, cal.month);
	int count = days_in(cal.year, cal.month);
	int prev_year = cal.month ? cal.year : cal.year - 1, prev_month = (cal.month + 11) % 12;
	int prev_count = days_in(prev_year, prev_month);
	for (int cell = 0; cell < 42; cell++) {
		int day = cell - first + 1;
		bool inside = day >= 1 && day <= count;
		int shown = inside ? day : day < 1 ? prev_count + day : day - count;
		double x = PAD + (cell % 7) * CELL, y = GRID_Y + (cell / 7) * CELL;
		bool is_today = inside && day == today.tm_mday && cal.month == today.tm_mon &&
			cal.year == today.tm_year + 1900;
		struct color fg = inside ? th->text : th->muted;
		if (is_today) {
			panel_fill(cr, x + 2, y + 2, CELL - 4, CELL - 4, th->accent);
			fg = th->bg;
		} else if (inside && cal.hover == H_DAY && cal.hover_day == cell) {
			panel_fill(cr, x + 2, y + 2, CELL - 4, CELL - 4, th->surface);
		}
		char num[4];
		snprintf(num, sizeof(num), "%d", shown);
		panel_text_centred(cr, is_today ? PF_BOLD : PF_TEXT, num, x, y, CELL, CELL, fg);
	}
}

static enum hover hover_at(double x, double y, int *day) {
	int ax = WIDTH - PAD - TITLE_HEIGHT * 2;
	if (panel_inside(x, y, ax, PAD, TITLE_HEIGHT, TITLE_HEIGHT))
		return H_PREV;
	if (panel_inside(x, y, ax + TITLE_HEIGHT, PAD, TITLE_HEIGHT, TITLE_HEIGHT))
		return H_NEXT;
	if (panel_inside(x, y, PAD, PAD, ax - PAD, TITLE_HEIGHT))
		return H_TITLE;
	if (panel_inside(x, y, PAD, GRID_Y, CELL * 7, CELL * 6)) {
		*day = (int)((y - GRID_Y) / CELL) * 7 + (int)((x - PAD) / CELL);
		return H_DAY;
	}
	return H_NONE;
}

static bool cal_motion(double x, double y) {
	int day = -1;
	enum hover h = hover_at(x, y, &day);
	if (h == cal.hover && day == cal.hover_day)
		return false;
	cal.hover = h;
	cal.hover_day = day;
	return true;
}

static void cal_press(double x, double y, uint32_t button) {
	int day;
	switch (hover_at(x, y, &day)) {
	case H_PREV:
		step_month(-1);
		break;
	case H_NEXT:
		step_month(1);
		break;
	case H_TITLE:
		this_month();
		break;
	default:
		break;
	}
}

static void cal_scroll(int steps) {
	step_month(steps);
}

const struct panel_kind calendar_panel = {
	.open = cal_open,
	.size = cal_size,
	.draw = cal_draw,
	.motion = cal_motion,
	.press = cal_press,
	.scroll = cal_scroll,
};
