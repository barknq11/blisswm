#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>
#include <unicode/ucal.h>

#include "bar.h"

/* Hijri dates for the calendar, from ICU's Umm al-Qura calendar: the
 * official Saudi one, which most Islamic calendars and apps follow. Where
 * you live the month may start a day either side, on the moon's sighting. */

static UCalendar *umalqura;

static UCalendar *calendar(void) {
	if (!umalqura) {
		UErrorCode err = U_ZERO_ERROR;
		umalqura = ucal_open(NULL, 0, "en@calendar=islamic-umalqura", UCAL_DEFAULT, &err);
		if (U_FAILURE(err))
			umalqura = NULL;
	}
	return umalqura;
}

/* The Hijri date of the local day that t falls on */
bool hijri_from_time(time_t t, struct hijri *out) {
	UCalendar *c = calendar();
	if (!c)
		return false;
	/* Noon: well clear of midnight and any DST change */
	struct tm tm;
	localtime_r(&t, &tm);
	tm.tm_hour = 12;
	tm.tm_min = tm.tm_sec = 0;
	UErrorCode err = U_ZERO_ERROR;
	ucal_setMillis(c, (UDate)mktime(&tm) * 1000.0, &err);
	out->year = ucal_get(c, UCAL_YEAR, &err);
	out->month = ucal_get(c, UCAL_MONTH, &err) + 1;
	out->day = ucal_get(c, UCAL_DATE, &err);
	return U_SUCCESS(err);
}

/* Local midnight of the day the Hijri date falls on, or -1 */
time_t hijri_to_time(int year, int month, int day) {
	UCalendar *c = calendar();
	if (!c)
		return -1;
	UErrorCode err = U_ZERO_ERROR;
	ucal_clear(c);
	ucal_setDateTime(c, year, month - 1, day, 12, 0, 0, &err);
	UDate ms = ucal_getMillis(c, &err);
	if (U_FAILURE(err))
		return -1;
	time_t t = (time_t)(ms / 1000.0);
	struct tm tm;
	localtime_r(&t, &tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

/* The months by their Arabic names */
const char *hijri_month_name(int month) {
	static const char *const names[] = {
		"محرم", "صفر", "ربيع الأول", "ربيع الآخر", "جمادى الأولى", "جمادى الآخرة",
		"رجب", "شعبان", "رمضان", "شوال", "ذو القعدة", "ذو الحجة",
	};
	return month >= 1 && month <= 12 ? names[month - 1] : "?";
}

/* n in Arabic-Indic digits: 1448 is ١٤٤٨ */
void arabic_number(int n, char *out, size_t len) {
	char ascii[16];
	snprintf(ascii, sizeof(ascii), "%d", n);
	size_t o = 0;
	for (const char *p = ascii; *p && o + 3 < len; p++) {
		if (*p >= '0' && *p <= '9') {
			/* U+0660 + digit: two bytes, D9 A0..A9 */
			out[o++] = (char)0xd9;
			out[o++] = (char)(0xa0 + (*p - '0'));
		} else {
			out[o++] = *p;
		}
	}
	out[o] = '\0';
}

void hijri_finish(void) {
	if (umalqura)
		ucal_close(umalqura);
	umalqura = NULL;
}
