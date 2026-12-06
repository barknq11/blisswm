#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "settings.h"

/* Default apps: which app opens links, folders, text, pictures, videos,
 * music, PDFs, archives and mail (xdg-mime, so every app that asks the
 * desktop agrees), and which terminal Mod+Return starts. The choices are
 * the installed apps that say they can open that kind of file. */

#define MAX_APPS 512
#define MAX_CHOICES 64

struct app {
	char id[128], name[96], exec[160];
	char *mimes;      /* ";text/plain;image/png;" */
	bool terminal;    /* Categories has TerminalEmulator */
};

static struct app *apps;
static int napps;
static bool scanned;

struct category {
	const char *title, *desc;
	const char *probe;   /* apps that list this one are choices */
	const char *probe2;  /* or this */
	const char *mimes;   /* what a choice is made the default for */
	int choice[MAX_CHOICES];
	const char *titles[MAX_CHOICES];
	int nchoices, current;
	char current_id[128];
};

#define CAT(t, d, p, p2, m) {.title = t, .desc = d, .probe = p, .probe2 = p2, .mimes = m}
static struct category cats[] = {
	CAT("Web browser", "Links, and web pages on disk", "x-scheme-handler/http", "text/html",
		"x-scheme-handler/http x-scheme-handler/https text/html application/xhtml+xml"),
	CAT("Files", "Folders", "inode/directory", NULL, "inode/directory"),
	CAT("Text editor", "Plain text and code", "text/plain", NULL,
		"text/plain text/markdown text/x-csrc text/x-chdr text/x-python application/json "
		"application/x-shellscript"),
	CAT("Pictures", NULL, "image/png", "image/jpeg",
		"image/png image/jpeg image/gif image/webp image/bmp image/svg+xml image/avif"),
	CAT("Videos", NULL, "video/mp4", "video/x-matroska",
		"video/mp4 video/x-matroska video/webm video/quicktime video/x-msvideo"),
	CAT("Music", NULL, "audio/mpeg", "audio/flac",
		"audio/mpeg audio/flac audio/ogg audio/x-wav audio/mp4 audio/x-vorbis+ogg"),
	CAT("PDF and documents", NULL, "application/pdf", NULL, "application/pdf"),
	CAT("Archives", "Zip, tar and the like", "application/zip", "application/x-tar",
		"application/zip application/x-tar application/x-7z-compressed "
		"application/vnd.rar application/x-compressed-tar"),
	CAT("Mail", "mailto: links", "x-scheme-handler/mailto", NULL, "x-scheme-handler/mailto"),
};
#define NCATS (int)(sizeof(cats) / sizeof(cats[0]))

static struct {
	int choice[MAX_CHOICES];
	const char *titles[MAX_CHOICES];
	int n, current;
} terms;

static bool defaults_known, defaults_busy;

/* ---- .desktop files ---- */

static void read_desktop(const char *path, const char *id) {
	for (int i = 0; i < napps; i++)
		if (!strcmp(apps[i].id, id))
			return; /* an earlier directory has it: that one wins */
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	char line[2048];
	struct app a = {0};
	bool in_entry = false, app = false, hidden = false;
	char mimes[1600] = "";
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '[') {
			in_entry = !strcmp(line, "[Desktop Entry]");
			continue;
		}
		if (!in_entry)
			continue;
		if (!strncmp(line, "Name=", 5) && !a.name[0])
			snprintf(a.name, sizeof(a.name), "%.95s", line + 5);
		else if (!strncmp(line, "Exec=", 5))
			snprintf(a.exec, sizeof(a.exec), "%.159s", line + 5);
		else if (!strncmp(line, "MimeType=", 9))
			snprintf(mimes, sizeof(mimes), ";%.1590s;", line + 9);
		else if (!strncmp(line, "Type=", 5))
			app = !strcmp(line + 5, "Application");
		else if (!strncmp(line, "NoDisplay=true", 14) || !strncmp(line, "Hidden=true", 11))
			hidden = true;
		else if (!strncmp(line, "Categories=", 11))
			a.terminal = strstr(line, "TerminalEmulator") != NULL;
	}
	fclose(f);
	/* Hidden ones still count for files (some viewers hide), not for the
	 * terminal list */
	if (!app || !a.name[0] || (hidden && !mimes[0]))
		return;
	if (hidden)
		a.terminal = false;
	struct app *grown = napps < MAX_APPS ? realloc(apps, (napps + 1) * sizeof(*apps)) : NULL;
	if (!grown)
		return;
	apps = grown;
	snprintf(a.id, sizeof(a.id), "%.127s", id);
	a.mimes = strdup(mimes);
	apps[napps++] = a;
}

static void scan_dir(const char *dir, const char *prefix) {
	DIR *d = opendir(dir);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		char path[1024], id[256];
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		snprintf(id, sizeof(id), "%s%s", prefix, e->d_name);
		struct stat st;
		if (stat(path, &st) < 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			/* kde/foo.desktop is kde-foo.desktop */
			char sub[256];
			snprintf(sub, sizeof(sub), "%s%s-", prefix, e->d_name);
			scan_dir(path, sub);
		} else if (strlen(e->d_name) > 8 &&
				!strcmp(e->d_name + strlen(e->d_name) - 8, ".desktop")) {
			read_desktop(path, id);
		}
	}
	closedir(d);
}

static void scan(void) {
	const char *home = getenv("HOME"), *data = getenv("XDG_DATA_HOME");
	const char *dirs = getenv("XDG_DATA_DIRS");
	char path[1024];
	if (data && *data)
		snprintf(path, sizeof(path), "%s/applications", data);
	else
		snprintf(path, sizeof(path), "%s/.local/share/applications", home ? home : "");
	scan_dir(path, "");
	snprintf(path, sizeof(path), "%s/.local/share/flatpak/exports/share/applications",
		home ? home : "");
	scan_dir(path, "");
	char *copy = strdup(dirs && *dirs ? dirs : "/usr/local/share:/usr/share");
	for (char *save = NULL, *d = strtok_r(copy, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
		snprintf(path, sizeof(path), "%s/applications", d);
		scan_dir(path, "");
	}
	free(copy);
	scan_dir("/var/lib/flatpak/exports/share/applications", "");
	scanned = true;
}

static bool lists(const struct app *a, const char *mime) {
	char want[160];
	snprintf(want, sizeof(want), ";%s;", mime);
	return mime && strstr(a->mimes, want);
}

static int by_name(const void *x, const void *y) {
	return strcasecmp(apps[*(const int *)x].name, apps[*(const int *)y].name);
}

static void build_choices(void) {
	for (int c = 0; c < NCATS; c++) {
		struct category *k = &cats[c];
		k->nchoices = 0;
		for (int i = 0; i < napps && k->nchoices < MAX_CHOICES; i++)
			if (lists(&apps[i], k->probe) || (k->probe2 && lists(&apps[i], k->probe2)))
				k->choice[k->nchoices++] = i;
		qsort(k->choice, k->nchoices, sizeof(int), by_name);
		for (int i = 0; i < k->nchoices; i++)
			k->titles[i] = apps[k->choice[i]].name;
	}
	terms.n = 0;
	for (int i = 0; i < napps && terms.n < MAX_CHOICES; i++)
		if (apps[i].terminal)
			terms.choice[terms.n++] = i;
	qsort(terms.choice, terms.n, sizeof(int), by_name);
	for (int i = 0; i < terms.n; i++)
		terms.titles[i] = apps[terms.choice[i]].name;
}

/* The first word of Exec, without a path: what a bind can spawn */
static void exec_binary(const struct app *a, char *out, size_t len) {
	char tmp[160];
	snprintf(tmp, sizeof(tmp), "%s", a->exec);
	char *sp = strchr(tmp, ' ');
	if (sp)
		*sp = '\0';
	const char *base = strrchr(tmp, '/');
	snprintf(out, len, "%s", base ? base + 1 : tmp);
}

static void find_current(void) {
	for (int c = 0; c < NCATS; c++) {
		struct category *k = &cats[c];
		k->current = -1;
		for (int i = 0; i < k->nchoices; i++)
			if (!strcmp(apps[k->choice[i]].id, k->current_id))
				k->current = i;
	}
	/* The terminal: the app whose program Mod+Return spawns */
	const char *term = cfg_str("terminal", "");
	char first[160];
	snprintf(first, sizeof(first), "%s", term);
	first[strcspn(first, " ")] = '\0';
	terms.current = -1;
	for (int i = 0; i < terms.n; i++) {
		char bin[160];
		exec_binary(&apps[terms.choice[i]], bin, sizeof(bin));
		if (!strcmp(bin, first))
			terms.current = i;
	}
}

/* One xdg-mime query per kind, all in one go, in the background */
static void defaults_read(char *out, void *data) {
	defaults_busy = false;
	defaults_known = true;
	char *save = NULL;
	char *line = strtok_r(out, "\n", &save);
	for (int c = 0; c < NCATS; c++, line = line ? strtok_r(NULL, "\n", &save) : NULL) {
		/* "=" marks an empty answer, so the lines stay in step */
		snprintf(cats[c].current_id, sizeof(cats[c].current_id), "%s",
			line && strcmp(line, "=") ? line : "");
	}
	find_current();
}

static void read_defaults(void) {
	char cmd[2048] = "";
	size_t n = 0;
	for (int c = 0; c < NCATS; c++)
		n += snprintf(cmd + n, sizeof(cmd) - n,
			"r=$(xdg-mime query default %s 2>/dev/null); echo \"${r:-=}\"; ", cats[c].probe);
	defaults_busy = job_run(cmd, defaults_read, NULL);
}

static void apps_open(void) {
	if (!scanned) {
		scan();
		build_choices();
	}
	find_current();
	if (!defaults_busy)
		read_defaults();
}

static void set_default(struct category *k, int sel) {
	const struct app *a = &apps[k->choice[sel]];
	char cmd[1200], id[300];
	sh_quote(id, sizeof(id), a->id);
	snprintf(cmd, sizeof(cmd), "xdg-mime default %s %s", id, k->mimes);
	char *out = capture(cmd);
	free(out);
	snprintf(k->current_id, sizeof(k->current_id), "%s", a->id);
	k->current = sel;
}

static void set_terminal(int sel) {
	const struct app *a = &apps[terms.choice[sel]];
	char bin[160];
	exec_binary(a, bin, sizeof(bin));
	bliss("config set . bind=Mod+Return spawn %s", bin);
	config_refresh();
	/* For xdg-terminal-exec, and apps that open a terminal through it */
	const char *home = getenv("HOME"), *cfg = getenv("XDG_CONFIG_HOME");
	char path[1024];
	if (cfg && *cfg)
		snprintf(path, sizeof(path), "%s/xdg-terminals.list", cfg);
	else
		snprintf(path, sizeof(path), "%s/.config/xdg-terminals.list", home ? home : "");
	FILE *f = fopen(path, "w");
	if (f) {
		fprintf(f, "# Written by blisssettings: the terminal apps open\n%s\n", a->id);
		fclose(f);
	}
	find_current();
}

static void apps_draw(void) {
	ui_title("Default apps", "What opens each kind of thing. Every app that asks the desktop "
		"follows these.");
	ui_section("Terminal");
	int t = terms.current;
	if (!terms.n)
		ui_note("No terminal apps found");
	else if (ui_combo("Terminal", "What Mod+Return opens", terms.titles, terms.n, &t) == UI_SET
			&& t >= 0)
		set_terminal(t);

	ui_section("Opening files and links");
	if (!defaults_known)
		ui_note("Reading the current choices…");
	for (int c = 0; c < NCATS; c++) {
		struct category *k = &cats[c];
		int sel = k->current;
		if (!k->nchoices) {
			ui_value_row(k->title, "No app can open these");
			continue;
		}
		if (ui_combo(k->title, k->desc, k->titles, k->nchoices, &sel) == UI_SET && sel >= 0)
			set_default(k, sel);
	}
	ui_space(12);
}

const struct page apps_page = {
	.name = "Default apps",
	.icon = "\xee\x97\x83", /* apps */
	.open = apps_open,
	.draw = apps_draw,
};
