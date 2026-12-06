#ifndef BLISSSETTINGS_H
#define BLISSSETTINGS_H

#include <cairo.h>
#include <stdbool.h>
#include <stdint.h>

#include "../common/json.h"
#include "../common/theme.h"

/* ---- ui.c: a small immediate-mode toolkit. Each frame the page draws its
 * widgets, which look at the pointer as they go; a click is a press and a
 * release on the same widget. ---- */

enum font { F_TEXT, F_BOLD, F_SMALL, F_TITLE, F_HEAD, F_ICON, F_ICON_SMALL, F_COUNT };

/* What a widget did this frame */
enum change {
	UI_SAME,
	UI_LIVE, /* a slider being dragged: show it, save on UI_SET */
	UI_SET,  /* a new value, for good */
};

#define SIDEBAR_W 210
#define PAD 28
#define ROW_H 52
#define CTRL_W 280

struct ui {
	cairo_t *cr;
	int width, height;
	struct theme th;

	/* The pointer, in window coordinates */
	double mx, my;
	bool inside, down, pressed, released;
	double wheel; /* notches this frame, down positive */
	unsigned hot, active; /* widget under the pointer, and the one held */
	bool key_escape;

	/* The page's column, and where the next row goes */
	double x, w, y;
	double clip_top, clip_bottom;

	/* An open drop-down list, drawn last over everything */
	struct {
		unsigned id;
		const char *const *items;
		int n, sel, top;
		double x, y, w;
		unsigned done_id;
		int done_index;
	} combo;

	bool again; /* something wants one more frame */
};

extern struct ui U;

unsigned ui_id(const char *label, int n);
void ui_begin(cairo_t *cr, int width, int height);
void ui_end(void);

/* Drawing */
void ui_fill(double x, double y, double w, double h, struct color c);
void ui_frame(double x, double y, double w, double h, struct color c);
int ui_text(enum font f, const char *s, double x, double y, struct color c, double max_w);
int ui_text_width(enum font f, const char *s);
int ui_text_height(enum font f);
void ui_text_centred(enum font f, const char *s, double x, double y, double w, double h,
	struct color c);

/* The pointer: over a box (and not under an open list), clicked on it */
bool ui_hover(double x, double y, double w, double h);
bool ui_clicked(unsigned id, double x, double y, double w, double h);
/* Held down on it: true while dragging, with the pointer in U.mx, U.my */
bool ui_dragging(unsigned id, double x, double y, double w, double h);

/* The page's column: rows go down it */
void ui_column(double x, double y, double w, double clip_top, double clip_bottom);
void ui_title(const char *title, const char *subtitle);
void ui_section(const char *title);
void ui_space(double h);
double ui_take(double h); /* returns the row's top */
void ui_note(const char *s);

/* Rows: a label (and a line of description) on the left, a control on the
 * right */
enum change ui_toggle(const char *label, const char *desc, bool *v);
enum change ui_slider(const char *label, const char *desc, double *v, double min, double max,
	double step, const char *fmt);
enum change ui_combo(const char *label, const char *desc, const char *const *items, int n,
	int *sel);
bool ui_button_row(const char *label, const char *desc, const char *button);
void ui_value_row(const char *label, const char *value);

/* Bare controls, placed by the caller */
bool ui_button(unsigned id, double x, double y, double w, double h, const char *label,
	bool primary);
enum change ui_combo_at(unsigned id, double x, double y, double w, const char *const *items,
	int n, int *sel);
enum change ui_slider_at(unsigned id, double x, double y, double w, double *v, double min,
	double max, double step);
bool ui_switch_at(unsigned id, double x, double y, bool *v);

/* ---- main.c ---- */
uint64_t now_ms(void);
void settings_redraw(void);
void settings_quit(void);
/* Run without waiting */
void run(const char *const argv[]);
/* Run through sh and return what it printed (malloc'd), waiting for it */
char *capture(const char *cmd);
/* A blisswm command; its reply, or NULL. Shows an error line if it failed. */
bool bliss(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
struct json *bliss_get(const char *what); /* the "result" of `get WHAT` */
void settings_error(const char *msg); /* a line at the bottom for a few seconds */
void settings_wake_in(int ms); /* draw again then, at the latest */
extern int cfg_generation; /* goes up each time the config is read again */
/* A background job: its output, when it's done */
typedef void (*job_done)(char *out, void *data);
bool job_run(const char *cmd, job_done done, void *data);
/* Quote for sh: 'it'\''s' */
void sh_quote(char *out, size_t len, const char *s);

/* ---- setting.c: rows bound to a config setting. They show what blisswm
 * runs with, follow a slider while it's dragged, and save on release.
 * cfg_key is where `get config` has it ("gaps_inner", "pointer.speed"). ---- */
enum change setting_toggle(const char *label, const char *desc, const char *block,
	const char *key, const char *cfg_key);
enum change setting_slider(const char *label, const char *desc, const char *block,
	const char *key, const char *cfg_key, double min, double max, double step,
	const char *fmt);
enum change setting_choice(const char *label, const char *desc, const char *block,
	const char *key, const char *cfg_key, const char *const *values,
	const char *const *titles, int n);
bool setting_save(const char *block, const char *key, const char *value);

/* ---- the pages ---- */
struct page {
	const char *name, *icon;
	void (*open)(void);  /* when it's shown; optional */
	void (*draw)(void);
	void (*close)(void); /* optional */
};
extern const struct page appearance_page, windows_page, displays_page, sound_page,
	apps_page, input_page, about_page;

/* The config blisswm is running with (`get config`), refreshed after saves */
extern struct json *CFG;
void config_refresh(void);
double cfg_num(const char *key, double fallback);
bool cfg_bool(const char *key, bool fallback);
const char *cfg_str(const char *key, const char *fallback);

#endif
