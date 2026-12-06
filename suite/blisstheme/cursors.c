#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cursors.h"

/* The cursor page's side of blisstheme: which cursor themes there are, a
 * few of each one's cursors to show, and telling the apps when one is
 * picked. blisswm itself switches with `cursor save`. */

static struct cursor_theme *themes;
static int nthemes;

/* Where Xcursor looks, in its order: the first theme of a name wins */
static int search_dirs(char dirs[][512], int max) {
	int n = 0;
	const char *home = getenv("HOME"), *data = getenv("XDG_DATA_HOME");
	const char *sys = getenv("XDG_DATA_DIRS");
	if (home && n < max)
		snprintf(dirs[n++], 512, "%s/.icons", home);
	if (data && *data && n < max)
		snprintf(dirs[n++], 512, "%s/icons", data);
	else if (home && n < max)
		snprintf(dirs[n++], 512, "%s/.local/share/icons", home);
	char *copy = strdup(sys && *sys ? sys : "/usr/local/share:/usr/share");
	for (char *save = NULL, *d = strtok_r(copy, ":", &save); d && n < max;
			d = strtok_r(NULL, ":", &save))
		snprintf(dirs[n++], 512, "%s/icons", d);
	free(copy);
	return n;
}

/* A key from index.theme's [Icon Theme], quotes and all trimmed */
static bool index_value(const char *dir, const char *key, char *out, size_t len) {
	char path[1024], line[512];
	snprintf(path, sizeof(path), "%s/index.theme", dir);
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	bool found = false;
	size_t klen = strlen(key);
	while (!found && fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, klen) || line[klen] != '=')
			continue;
		char *v = line + klen + 1;
		v[strcspn(v, "\r\n")] = '\0';
		while (*v == '"' || *v == ' ')
			v++;
		size_t n = strlen(v);
		while (n && (v[n - 1] == '"' || v[n - 1] == ' '))
			v[--n] = '\0';
		snprintf(out, len, "%s", v);
		found = *v;
	}
	fclose(f);
	return found;
}

static int by_title(const void *a, const void *b) {
	const struct cursor_theme *x = a, *y = b;
	return strcasecmp(x->title, y->title);
}

int cursors_load(void) {
	char dirs[16][512];
	int ndirs = search_dirs(dirs, 16);
	for (int d = 0; d < ndirs; d++) {
		DIR *dp = opendir(dirs[d]);
		if (!dp)
			continue;
		struct dirent *e;
		while ((e = readdir(dp))) {
			if (e->d_name[0] == '.' || !strcmp(e->d_name, "default"))
				continue;
			char dir[1024], cursors[1100];
			snprintf(dir, sizeof(dir), "%.511s/%.255s", dirs[d], e->d_name);
			snprintf(cursors, sizeof(cursors), "%s/cursors", dir);
			struct stat st;
			if (stat(cursors, &st) < 0 || !S_ISDIR(st.st_mode))
				continue;
			bool seen = false;
			for (int i = 0; i < nthemes && !seen; i++)
				seen = !strcmp(themes[i].name, e->d_name);
			if (seen)
				continue;
			struct cursor_theme *grown = realloc(themes, (nthemes + 1) * sizeof(*grown));
			if (!grown)
				break;
			themes = grown;
			char title[256];
			if (!index_value(dir, "Name", title, sizeof(title)))
				snprintf(title, sizeof(title), "%s", e->d_name);
			themes[nthemes++] = (struct cursor_theme){
				.name = strdup(e->d_name), .title = strdup(title), .dir = strdup(dir),
			};
		}
		closedir(dp);
	}
	qsort(themes, nthemes, sizeof(*themes), by_title);
	return nthemes;
}

int cursors_count(void) {
	return nthemes;
}

struct cursor_theme *cursors_get(int i) {
	return i >= 0 && i < nthemes ? &themes[i] : NULL;
}

/* ---- Xcursor files: a table of images at several sizes; take the one
 * nearest `want`, first frame of any animation ---- */

static uint32_t u32(FILE *f) {
	unsigned char b[4];
	if (fread(b, 1, 4, f) != 4)
		return 0;
	return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

static cairo_surface_t *read_xcursor(const char *path, int want) {
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	cairo_surface_t *out = NULL;
	if (u32(f) != 0x72756358) /* "Xcur" */
		goto done;
	uint32_t header = u32(f);
	u32(f); /* version */
	uint32_t ntoc = u32(f);
	if (ntoc > 4096 || fseek(f, header, SEEK_SET) != 0)
		goto done;
	uint32_t best_pos = 0, best_size = 0;
	for (uint32_t i = 0; i < ntoc; i++) {
		uint32_t type = u32(f), size = u32(f), pos = u32(f);
		if (type != 0xfffd0002)
			continue;
		int d = abs((int)size - want), bd = abs((int)best_size - want);
		if (!best_pos || d < bd)
			best_pos = pos, best_size = size;
	}
	if (!best_pos || fseek(f, best_pos, SEEK_SET) != 0)
		goto done;
	u32(f); u32(f); u32(f); u32(f); /* chunk header, type, size, version */
	uint32_t w = u32(f), h = u32(f);
	u32(f); u32(f); u32(f); /* hotspot, delay */
	if (!w || !h || w > 512 || h > 512)
		goto done;
	out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	unsigned char *data = cairo_image_surface_get_data(out);
	int stride = cairo_image_surface_get_stride(out);
	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(data + y * stride);
		for (uint32_t x = 0; x < w; x++)
			row[x] = u32(f); /* premultiplied ARGB, as cairo wants */
	}
	cairo_surface_mark_dirty(out);
done:
	fclose(f);
	return out;
}

/* One cursor by any of its names, in this theme or what it inherits */
static cairo_surface_t *find_cursor(const char *dir, const char *const *names, int want,
		int depth) {
	for (const char *const *n = names; *n; n++) {
		char path[1200];
		snprintf(path, sizeof(path), "%s/cursors/%s", dir, *n);
		cairo_surface_t *s = read_xcursor(path, want);
		if (s)
			return s;
	}
	char inherits[256];
	if (depth > 2 || !index_value(dir, "Inherits", inherits, sizeof(inherits)))
		return NULL;
	char dirs[16][512];
	int ndirs = search_dirs(dirs, 16);
	for (char *save = NULL, *name = strtok_r(inherits, ",", &save); name;
			name = strtok_r(NULL, ",", &save)) {
		while (*name == ' ' || *name == '"')
			name++;
		for (int d = 0; d < ndirs; d++) {
			char parent[1024];
			snprintf(parent, sizeof(parent), "%.511s/%.255s", dirs[d], name);
			if (access(parent, F_OK) != 0)
				continue;
			cairo_surface_t *s = find_cursor(parent, names, want, depth + 1);
			if (s)
				return s;
		}
	}
	return NULL;
}

void cursors_preview(struct cursor_theme *t, int size) {
	if (t->loaded)
		return;
	t->loaded = true;
	static const char *const shapes[CURSOR_SHAPES][6] = {
		{"default", "left_ptr", "arrow", NULL},
		{"pointer", "hand2", "pointing_hand", "hand1", NULL},
		{"text", "xterm", "ibeam", NULL},
		{"wait", "watch", "progress", "left_ptr_watch", NULL},
	};
	for (int i = 0; i < CURSOR_SHAPES; i++)
		t->shapes[i] = find_cursor(t->dir, shapes[i], size, 0);
}

void cursors_free(void) {
	for (int i = 0; i < nthemes; i++) {
		free(themes[i].name);
		free(themes[i].title);
		free(themes[i].dir);
		for (int s = 0; s < CURSOR_SHAPES; s++)
			if (themes[i].shapes[s])
				cairo_surface_destroy(themes[i].shapes[s]);
	}
	free(themes);
	themes = NULL;
	nthemes = 0;
}

/* ---- the apps ---- */

static void run(const char *const argv[]) {
	pid_t pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_WRONLY);
		if (null >= 0) {
			dup2(null, 1);
			dup2(null, 2);
		}
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

static bool have(const char *prog) {
	const char *path = getenv("PATH");
	char *copy = strdup(path ? path : "/usr/bin:/bin");
	bool found = false;
	for (char *save = NULL, *d = strtok_r(copy, ":", &save); d && !found;
			d = strtok_r(NULL, ":", &save)) {
		char p[1024];
		snprintf(p, sizeof(p), "%s/%s", d, prog);
		found = access(p, X_OK) == 0;
	}
	free(copy);
	return found;
}

/* GTK (through gsettings, which it watches), KDE's setting, and the
 * "default" theme X11 apps fall back to. Apps that ask blisswm to draw
 * their cursor by name have it already. */
void cursors_apply_apps(const char *name, int size) {
	char num[16];
	snprintf(num, sizeof(num), "%d", size);
	if (have("gsettings")) {
		run((const char *[]){"gsettings", "set", "org.gnome.desktop.interface",
			"cursor-theme", name, NULL});
		run((const char *[]){"gsettings", "set", "org.gnome.desktop.interface",
			"cursor-size", num, NULL});
	}
	const char *kwrite = have("kwriteconfig6") ? "kwriteconfig6" :
		have("kwriteconfig5") ? "kwriteconfig5" : NULL;
	if (kwrite) {
		run((const char *[]){kwrite, "--file", "kcminputrc", "--group", "Mouse",
			"--key", "cursorTheme", name, NULL});
		run((const char *[]){kwrite, "--file", "kcminputrc", "--group", "Mouse",
			"--key", "cursorSize", num, NULL});
	}
	/* ~/.icons/default: only ours to write if it isn't a real theme */
	const char *home = getenv("HOME");
	if (!home)
		return;
	char dir[1024], cursors[1100], path[1100];
	snprintf(dir, sizeof(dir), "%s/.icons/default", home);
	snprintf(cursors, sizeof(cursors), "%s/cursors", dir);
	if (access(cursors, F_OK) == 0)
		return;
	char icons[1024];
	snprintf(icons, sizeof(icons), "%s/.icons", home);
	mkdir(icons, 0755);
	mkdir(dir, 0755);
	snprintf(path, sizeof(path), "%s/index.theme", dir);
	FILE *f = fopen(path, "w");
	if (!f)
		return;
	fprintf(f, "# Written by blisstheme: X11 apps' cursor\n"
		"[Icon Theme]\nName=Default\nInherits=%s\n", name);
	fclose(f);
}
