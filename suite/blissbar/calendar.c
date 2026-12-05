#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bar.h"

/* The calendar, from the clock: a month of day cells, weeks from Saturday
 * with Friday and Saturday as the weekend, today in the accent colour. Each
 * day has its Hijri date underneath in Arabic digits, and the Islamic
 * holidays are marked. At the top, today's date in both calendars. The
 * arrows or the wheel change the month; clicking the title or today comes
 * back to this one. Below, in Arabic, the coming holidays
 * and how long until each; in Ramadan, how far through it you are. */

#define PAD 14
#define CELL_W 40
#define CELL_H 46
#define GREG_H 28 /* the Gregorian number's part of a cell; the Hijri one below */
#define TODAY_HEIGHT 30 /* today's two dates, the strip at the top */
#define TITLE_HEIGHT 28
#define HEAD_Y (PAD + TODAY_HEIGHT + GAP) /* the month's title row */
#define SUBTITLE_HEIGHT 22
#define WEEKDAY_HEIGHT 24
#define GAP 8
#define EVENT_ROWS 4
#define EVENT_HEIGHT 26
#define UPCOMING_HEADER 28
#define WIDTH (PAD * 2 + CELL_W * 7)
#define GRID_Y (HEAD_Y + TITLE_HEIGHT + SUBTITLE_HEIGHT + GAP + WEEKDAY_HEIGHT)
#define UPCOMING_Y (GRID_Y + CELL_H * 6 + GAP)
#define HEIGHT (UPCOMING_Y + UPCOMING_HEADER + EVENT_ROWS * EVENT_HEIGHT + PAD)

#define ICON_PREV "\xee\x97\x8b" /* chevron_left */
#define ICON_NEXT "\xee\x97\x8c" /* chevron_right */
#define DAY 86400
#define DOT " \xc2\xb7 " /* · */

enum hover { H_NONE, H_TODAY, H_TITLE, H_PREV, H_NEXT, H_DAY };

/* The days on the Hijri calendar that matter, by Hijri month and day */
static const struct event {
	int month, day;
	const char *name;
} events[] = {
	{1, 1, "رأس السنة الهجرية"},
	{1, 10, "عاشوراء"},
	{3, 12, "المولد النبوي"},
	{7, 27, "الإسراء والمعراج"},
	{8, 15, "ليلة النصف من شعبان"},
	{9, 1, "رمضان"},
	{9, 27, "ليلة القدر"},
	{10, 1, "عيد الفطر"},
	{12, 9, "يوم عرفة"},
	{12, 10, "عيد الأضحى"},
};

static struct {
	int year, month; /* shown; month 0-11 */
	enum hover hover;
	int hover_day;   /* grid cell 0-41 */
} cal;

/* Test builds can pretend it's another day: BLISSBAR_NOW=epoch seconds */
static time_t now_time(void) {
#ifdef BLISSBAR_TEST
	const char *fake = getenv("BLISSBAR_NOW");
	if (fake && *fake)
		return (time_t)atoll(fake);
#endif
	return time(NULL);
}

static const struct event *event_on(const struct hijri *h) {
	for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++)
		if (events[i].month == h->month && events[i].day == h->day)
			return &events[i];
	return NULL;
}

static void this_month(void) {
	time_t now = now_time();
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

/* Local noon of a day: the time to ask ICU about */
static time_t noon(int year, int month, int day) {
	struct tm tm = {.tm_year = year - 1900, .tm_mon = month, .tm_mday = day, .tm_hour = 12,
		.tm_isdst = -1};
	return mktime(&tm);
}

/* The column of the 1st: 0 for Saturday */
static int weekday_of_first(int year, int month) {
	struct tm tm = {.tm_year = year - 1900, .tm_mon = month, .tm_mday = 1, .tm_hour = 12};
	mktime(&tm);
	return (tm.tm_wday + 1) % 7;
}

static time_t today_midnight(void) {
	time_t now = now_time();
	struct tm tm;
	localtime_r(&now, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

/* Whole days between two local midnights, DST or not */
static int days_between(time_t from, time_t to) {
	return (int)((to - from + DAY / 2) / DAY);
}

/* ---- Arabic words ---- */

/* "يوم", "يومين", "٣ أيام", "١٥ يومًا": Arabic counts change the noun.
 * dual is the form after بعد (يومين) or as a subject (يومان). */
static void arabic_days(int n, const char *dual, char *out, size_t len) {
	char num[32];
	arabic_number(n, num, sizeof(num));
	if (n == 1)
		snprintf(out, len, "يوم");
	else if (n == 2)
		snprintf(out, len, "%s", dual);
	else if (n <= 10)
		snprintf(out, len, "%s أيام", num);
	else
		snprintf(out, len, "%s يومًا", num);
}

/* "١٢ رجب ١٤٤٨ هـ" */
static void hijri_date(const struct hijri *h, bool with_day, char *out, size_t len) {
	char d[16], y[16];
	arabic_number(h->day, d, sizeof(d));
	arabic_number(h->year, y, sizeof(y));
	if (with_day)
		snprintf(out, len, "%s %s %s هـ", d, hijri_month_name(h->month), y);
	else
		snprintf(out, len, "%s %s هـ", hijri_month_name(h->month), y);
}

/* ---- coming up ---- */

struct upcoming {
	const struct event *event;
	time_t when; /* local midnight */
};

static int by_date(const void *a, const void *b) {
	const struct upcoming *x = a, *y = b;
	return x->when < y->when ? -1 : x->when > y->when;
}

/* The next time each event comes round, today's included, soonest first */
static int upcoming(struct upcoming *out, int max) {
	struct hijri now;
	time_t today = today_midnight();
	if (!hijri_from_time(today + DAY / 2, &now))
		return 0;
	size_t n = sizeof(events) / sizeof(events[0]);
	struct upcoming all[sizeof(events) / sizeof(events[0])];
	int count = 0;
	for (size_t i = 0; i < n; i++) {
		time_t t = hijri_to_time(now.year, events[i].month, events[i].day);
		if (t != -1 && t < today)
			t = hijri_to_time(now.year + 1, events[i].month, events[i].day);
		if (t != -1)
			all[count++] = (struct upcoming){&events[i], t};
	}
	qsort(all, count, sizeof(all[0]), by_date);
	int k = 0;
	for (int i = 0; i < count && k < max; i++)
		out[k++] = all[i];
	return k;
}

/* "اليوم", "بعد يومين", "بعد ٣١ يومًا"; on the last day, hours and minutes */
static void countdown(time_t when, char *out, size_t len) {
	time_t now = now_time(), today = today_midnight();
	int days = days_between(today, when);
	if (days <= 0) {
		snprintf(out, len, "اليوم");
	} else if (days < 2 && when - now < DAY) {
		long left = (long)(when - now);
		long h = left / 3600, m = left % 3600 / 60;
		char hs[16], ms[16];
		arabic_number((int)h, hs, sizeof(hs));
		arabic_number((int)(m > 0 || h > 0 ? m : 1), ms, sizeof(ms));
		if (h > 0)
			snprintf(out, len, "بعد %s س %s د", hs, ms);
		else
			snprintf(out, len, "بعد %s د", ms);
	} else {
		char d[48];
		arabic_days(days, "يومين", d, sizeof(d));
		snprintf(out, len, "بعد %s", d);
	}
}

/* Right to left: the name at the right, the countdown at the left, the
 * Gregorian date beside it */
static void draw_row(cairo_t *cr, double y, const char *name, const char *date,
		const char *when, bool soon) {
	struct theme *th = &bar.theme;
	int ww, wh, dw = 0, dh = 0, nh;
	panel_text_size(cr, PF_AR_BOLD, when, 0, 0, false, &ww, &wh);
	if (*date)
		panel_text_size(cr, PF_SMALL, date, 0, 0, false, &dw, &dh);
	double left = PAD + 4, right = WIDTH - PAD - 4;
	int room = (int)(right - left - ww - (*date ? dw + 20 : 10));
	panel_text_size(cr, PF_AR, name, room, 1, false, NULL, &nh);
	panel_text(cr, PF_AR_BOLD, when, left, y + (EVENT_HEIGHT - wh) / 2.0,
		soon ? th->accent : th->text, 0, 0, false);
	if (*date)
		panel_text(cr, PF_SMALL, date, left + ww + 10, y + (EVENT_HEIGHT - dh) / 2.0,
			th->muted, 0, 0, false);
	/* Given a width, Pango sets Arabic flush right within it */
	panel_text(cr, PF_AR, name, right - room, y + (EVENT_HEIGHT - nh) / 2.0, th->text,
		room, 1, false);
}

static void draw_upcoming(cairo_t *cr) {
	struct theme *th = &bar.theme;
	panel_fill(cr, PAD, UPCOMING_Y, CELL_W * 7, 1, th->border);
	int hw, hh;
	panel_text_size(cr, PF_AR, "القادم", 0, 0, false, &hw, &hh);
	panel_text(cr, PF_AR, "القادم", WIDTH - PAD - 4 - hw,
		UPCOMING_Y + (UPCOMING_HEADER - hh) / 2.0, th->muted, 0, 0, false);

	double y = UPCOMING_Y + UPCOMING_HEADER;
	int rows = EVENT_ROWS;
	time_t today = today_midnight();

	/* In Ramadan, first: which day it is and how many are left */
	struct hijri now;
	if (hijri_from_time(today + DAY / 2, &now) && now.month == 9) {
		time_t eid = hijri_to_time(now.year, 10, 1);
		char name[64], day[16], days[48], left[64];
		arabic_number(now.day, day, sizeof(day));
		snprintf(name, sizeof(name), "رمضان، اليوم %s", day);
		arabic_days(days_between(today, eid), "يومان", days, sizeof(days));
		snprintf(left, sizeof(left), "باقي %s", days);
		draw_row(cr, y, name, "", left, true);
		y += EVENT_HEIGHT;
		rows--;
	}

	struct upcoming next[EVENT_ROWS];
	int n = upcoming(next, rows);
	for (int i = 0; i < n; i++) {
		struct tm tm;
		localtime_r(&next[i].when, &tm);
		char date[16], when[64];
		strftime(date, sizeof(date), "%b %e", &tm);
		countdown(next[i].when, when, sizeof(when));
		draw_row(cr, y, next[i].event->name, date, when,
			days_between(today, next[i].when) <= 7);
		y += EVENT_HEIGHT;
	}
	if (!n && rows == EVENT_ROWS)
		panel_text(cr, PF_SMALL, "No Hijri calendar (ICU missing)", PAD + 4, y + 4,
			th->muted, 0, 0, false);
}

/* ---- the month ---- */

static void cal_open(void) {
	this_month();
	cal.hover = H_NONE;
}

static void cal_size(int *width, int *height) {
	*width = WIDTH;
	*height = HEIGHT;
}

/* Under the title: the Hijri months this one spans, or the hovered day */
static void subtitle(char *out, size_t len, int first, int count) {
	struct hijri h;
	if (cal.hover == H_DAY) {
		int day = cal.hover_day - first + 1;
		if (day >= 1 && day <= count && hijri_from_time(noon(cal.year, cal.month, day), &h)) {
			const struct event *e = event_on(&h);
			char date[96];
			hijri_date(&h, true, date, sizeof(date));
			snprintf(out, len, "%s%s%s", date, e ? DOT : "", e ? e->name : "");
			return;
		}
	}
	struct hijri a, b;
	if (!hijri_from_time(noon(cal.year, cal.month, 1), &a) ||
			!hijri_from_time(noon(cal.year, cal.month, count), &b)) {
		out[0] = '\0';
		return;
	}
	char first_month[80], last_month[80];
	hijri_date(&b, false, last_month, sizeof(last_month));
	if (a.month == b.month)
		snprintf(out, len, "%s", last_month);
	else if (a.year == b.year)
		snprintf(out, len, "%s \xe2\x80\x93 %s", hijri_month_name(a.month), last_month);
	else {
		hijri_date(&a, false, first_month, sizeof(first_month));
		snprintf(out, len, "%s \xe2\x80\x93 %s", first_month, last_month);
	}
}

/* At the top, for a quick look: today as 2026/12/5 on the left, its Hijri
 * date in Arabic on the right, on the surface colour */
static void draw_today(cairo_t *cr) {
	struct theme *th = &bar.theme;
	bool lit = cal.hover == H_TODAY;
	panel_fill(cr, PAD, PAD, CELL_W * 7, TODAY_HEIGHT, th->surface);
	panel_fill(cr, PAD, PAD, 3, TODAY_HEIGHT, th->accent);

	time_t now = now_time();
	struct tm tm;
	localtime_r(&now, &tm);
	char greg[32];
	snprintf(greg, sizeof(greg), "%d/%d/%d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
	int gw, gh;
	panel_text_size(cr, PF_BOLD, greg, 0, 0, false, &gw, &gh);
	panel_text(cr, PF_BOLD, greg, PAD + 12, PAD + (TODAY_HEIGHT - gh) / 2.0,
		lit ? th->accent : th->text, 0, 0, false);

	struct hijri h;
	if (hijri_from_time(now, &h)) {
		char date[96];
		hijri_date(&h, true, date, sizeof(date));
		int room = CELL_W * 7 - gw - 36, hh;
		panel_text_size(cr, PF_AR_BOLD, date, room, 1, false, NULL, &hh);
		panel_text(cr, PF_AR_BOLD, date, PAD + CELL_W * 7 - 10 - room,
			PAD + (TODAY_HEIGHT - hh) / 2.0, th->accent, room, 1, false);
	}
}

static void cal_draw(cairo_t *cr, int width, int height) {
	struct theme *th = &bar.theme;
	draw_today(cr);
	static const char *const months[] = {"January", "February", "March", "April", "May",
		"June", "July", "August", "September", "October", "November", "December"};
	char title[32];
	snprintf(title, sizeof(title), "%s %d", months[cal.month], cal.year);
	int tw, tth;
	panel_text_size(cr, PF_TITLE, title, 0, 0, false, &tw, &tth);
	panel_text(cr, PF_TITLE, title, PAD + 4, HEAD_Y + (TITLE_HEIGHT - tth) / 2.0,
		cal.hover == H_TITLE ? th->accent : th->text, 0, 0, false);

	/* The arrows, square buttons at the right */
	int ax = WIDTH - PAD - TITLE_HEIGHT * 2;
	for (int i = 0; i < 2; i++) {
		int x = ax + i * TITLE_HEIGHT;
		bool lit = cal.hover == (i ? H_NEXT : H_PREV);
		if (lit)
			panel_fill(cr, x, HEAD_Y, TITLE_HEIGHT, TITLE_HEIGHT, th->surface);
		panel_text_centred(cr, PF_ICON, i ? ICON_NEXT : ICON_PREV, x, HEAD_Y,
			TITLE_HEIGHT, TITLE_HEIGHT, lit ? th->accent : th->text);
	}

	/* The Hijri line, Arabic, from the right */
	int first = weekday_of_first(cal.year, cal.month);
	int count = days_in(cal.year, cal.month);
	char sub[192];
	subtitle(sub, sizeof(sub), first, count);
	int room = WIDTH - 2 * PAD - 8, sh;
	panel_text_size(cr, PF_AR, sub, room, 1, false, NULL, &sh);
	panel_text(cr, PF_AR, sub, PAD + 4,
		HEAD_Y + TITLE_HEIGHT + (SUBTITLE_HEIGHT - sh) / 2.0,
		cal.hover == H_DAY ? th->accent : th->muted, room, 1, false);

	/* Saturday to Friday; the weekend, Friday and Saturday, in the accent */
	static const char *const days[] = {"Sa", "Su", "Mo", "Tu", "We", "Th", "Fr"};
	for (int i = 0; i < 7; i++)
		panel_text_centred(cr, PF_SMALL, days[i], PAD + i * CELL_W,
			HEAD_Y + TITLE_HEIGHT + SUBTITLE_HEIGHT + GAP, CELL_W, WEEKDAY_HEIGHT,
			i == 0 || i == 6 ? th->accent : th->muted);
	panel_fill(cr, PAD, GRID_Y - 1, CELL_W * 7, 1, th->border);

	time_t now = now_time();
	struct tm today;
	localtime_r(&now, &today);
	int prev_year = cal.month ? cal.year : cal.year - 1, prev_month = (cal.month + 11) % 12;
	int prev_count = days_in(prev_year, prev_month);
	for (int cell = 0; cell < 42; cell++) {
		int day = cell - first + 1;
		bool inside = day >= 1 && day <= count;
		int shown = inside ? day : day < 1 ? prev_count + day : day - count;
		double x = PAD + (cell % 7) * CELL_W, y = GRID_Y + (cell / 7) * CELL_H;
		bool is_today = inside && day == today.tm_mday && cal.month == today.tm_mon &&
			cal.year == today.tm_year + 1900;
		struct color fg = inside ? th->text : th->muted;
		if (is_today) {
			panel_fill(cr, x + 2, y + 2, CELL_W - 4, CELL_H - 4, th->accent);
			fg = th->bg;
		} else if (inside && cal.hover == H_DAY && cal.hover_day == cell) {
			panel_fill(cr, x + 2, y + 2, CELL_W - 4, CELL_H - 4, th->surface);
		}
		char num[16];
		snprintf(num, sizeof(num), "%d", shown);
		panel_text_centred(cr, is_today ? PF_BOLD : PF_TEXT, num, x, y + 2, CELL_W, GREG_H, fg);

		/* The Hijri day underneath, apart from it; a holiday's in the accent */
		struct hijri h;
		if (inside && hijri_from_time(noon(cal.year, cal.month, day), &h)) {
			bool holiday = event_on(&h) != NULL;
			arabic_number(h.day, num, sizeof(num));
			struct color hc = is_today ? th->bg : holiday ? th->accent : th->muted;
			panel_text_centred(cr, holiday && !is_today ? PF_AR_BOLD : PF_AR_SMALL, num,
				x, y + GREG_H - 2, CELL_W, CELL_H - GREG_H - 2, hc);
			if (holiday && !is_today)
				panel_fill(cr, x + CELL_W / 2.0 - 7, y + CELL_H - 5, 14, 2, th->accent);
		}
	}

	draw_upcoming(cr);
}

static enum hover hover_at(double x, double y, int *day) {
	int ax = WIDTH - PAD - TITLE_HEIGHT * 2;
	if (panel_inside(x, y, PAD, PAD, CELL_W * 7, TODAY_HEIGHT))
		return H_TODAY;
	if (panel_inside(x, y, ax, HEAD_Y, TITLE_HEIGHT, TITLE_HEIGHT))
		return H_PREV;
	if (panel_inside(x, y, ax + TITLE_HEIGHT, HEAD_Y, TITLE_HEIGHT, TITLE_HEIGHT))
		return H_NEXT;
	if (panel_inside(x, y, PAD, HEAD_Y, ax - PAD, TITLE_HEIGHT))
		return H_TITLE;
	if (panel_inside(x, y, PAD, GRID_Y, CELL_W * 7, CELL_H * 6)) {
		*day = (int)((y - GRID_Y) / CELL_H) * 7 + (int)((x - PAD) / CELL_W);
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
	case H_TODAY:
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
