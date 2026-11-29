#define _POSIX_C_SOURCE 200809L
#include <librsvg/rsvg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "icon.h"

/* Finding a named icon the way desktops do, minus the full index.theme
 * machinery: try the app's own icon path, then the user's theme and what it
 * inherits, then hicolor and /usr/share/pixmaps. Themes lay sizes out as
 * either size/category (Adwaita, Papirus) or category/size (Breeze), so
 * both are tried. */

static const char *const categories[] = {
	"status", "apps", "panel", "devices", "actions", "places", "categories", "legacy",
	"preferences", "mimetypes",
};
static const char *const sizes[] = {
	"scalable", "symbolic", "22", "24", "16", "32", "48", "64", "128", "256",
};

static char *user_theme(void) {
	static char theme[128];
	if (theme[0])
		return theme;
	snprintf(theme, sizeof(theme), "hicolor");
	const char *home = getenv("HOME");
	if (!home)
		return theme;

	/* GTK's setting, then Plasma's */
	char path[512], line[256];
	const char *files[][2] = {
		{".config/gtk-3.0/settings.ini", "gtk-icon-theme-name="},
		{".config/kdeglobals", "Theme="},
	};
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", home, files[i][0]);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		bool in_icons = i == 0; /* kdeglobals: only under [Icons] */
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = '\0';
			if (line[0] == '[')
				in_icons = i == 0 || !strcmp(line, "[Icons]");
			size_t klen = strlen(files[i][1]);
			if (in_icons && !strncmp(line, files[i][1], klen) && line[klen]) {
				snprintf(theme, sizeof(theme), "%s", line + klen);
				fclose(f);
				return theme;
			}
		}
		fclose(f);
	}
	return theme;
}

/* Data dirs that hold icons/: ~/.local/share, then $XDG_DATA_DIRS */
static int icon_bases(char bases[][256], int max) {
	int n = 0;
	const char *home = getenv("HOME");
	if (home)
		snprintf(bases[n++], 256, "%s/.local/share/icons", home);
	if (home && n < max)
		snprintf(bases[n++], 256, "%s/.icons", home);
	const char *dirs = getenv("XDG_DATA_DIRS");
	char *copy = strdup(dirs && *dirs ? dirs : "/usr/local/share:/usr/share");
	for (char *save, *d = strtok_r(copy, ":", &save); d && n < max; d = strtok_r(NULL, ":", &save))
		snprintf(bases[n++], 256, "%s/icons", d);
	free(copy);
	return n;
}

static bool exists(const char *path) {
	return access(path, R_OK) == 0;
}

/* name.svg or name.png in dir */
static bool try_dir(const char *dir, const char *name, char *out, size_t len) {
	const char *exts[] = {"svg", "png"};
	for (int e = 0; e < 2; e++) {
		snprintf(out, len, "%s/%s.%s", dir, name, exts[e]);
		if (exists(out))
			return true;
	}
	return false;
}

static bool search_theme(char bases[][256], int nbases, const char *theme,
		const char *name, char *out, size_t len, int depth) {
	char dir[512];
	for (int b = 0; b < nbases; b++) {
		snprintf(dir, sizeof(dir), "%s/%s", bases[b], theme);
		if (!exists(dir))
			continue;
		for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
			for (size_t c = 0; c < sizeof(categories) / sizeof(categories[0]); c++) {
				const char *size = sizes[s];
				char sized[16];
				if (strcmp(size, "scalable") && strcmp(size, "symbolic"))
					snprintf(sized, sizeof(sized), "%sx%s", size, size);
				else
					snprintf(sized, sizeof(sized), "%s", size);
				snprintf(dir, sizeof(dir), "%s/%s/%s/%s", bases[b], theme, sized, categories[c]);
				if (try_dir(dir, name, out, len))
					return true;
				snprintf(dir, sizeof(dir), "%s/%s/%s/%s", bases[b], theme, categories[c], size);
				if (try_dir(dir, name, out, len))
					return true;
			}
		}
	}
	if (depth > 4)
		return false;

	/* Inherits= from the theme's index.theme */
	for (int b = 0; b < nbases; b++) {
		snprintf(dir, sizeof(dir), "%s/%s/index.theme", bases[b], theme);
		FILE *f = fopen(dir, "r");
		if (!f)
			continue;
		char line[512];
		while (fgets(line, sizeof(line), f)) {
			if (strncmp(line, "Inherits=", 9))
				continue;
			line[strcspn(line, "\r\n")] = '\0';
			for (char *save, *t = strtok_r(line + 9, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
				if (strcmp(t, "hicolor") &&
						search_theme(bases, nbases, t, name, out, len, depth + 1)) {
					fclose(f);
					return true;
				}
			}
			break;
		}
		fclose(f);
		break;
	}
	return false;
}

static bool find_icon(const char *name, const char *theme_path, char *out, size_t len) {
	if (name[0] == '/')
		return snprintf(out, len, "%s", name), exists(out);
	char bases[16][256];
	int nbases = icon_bases(bases, 16);

	if (theme_path && *theme_path) {
		/* The app's own dir may be flat or a theme of its own */
		if (try_dir(theme_path, name, out, len))
			return true;
		char own[1][256];
		snprintf(own[0], 256, "%s", theme_path);
		if (search_theme(own, 1, "hicolor", name, out, len, 5))
			return true;
	}
	if (search_theme(bases, nbases, user_theme(), name, out, len, 0))
		return true;
	if (search_theme(bases, nbases, "hicolor", name, out, len, 5))
		return true;
	char dir[300];
	snprintf(dir, sizeof(dir), "/usr/share/pixmaps");
	return try_dir(dir, name, out, len);
}

/* A size x size surface with the image scaled to fit, centred */
static cairo_surface_t *fit(cairo_surface_t *src, int sw, int sh, int size) {
	cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(dst);
	double scale = (double)size / (sw > sh ? sw : sh);
	cairo_translate(cr, (size - sw * scale) / 2, (size - sh * scale) / 2);
	cairo_scale(cr, scale, scale);
	cairo_set_source_surface(cr, src, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
	cairo_paint(cr);
	cairo_destroy(cr);
	return dst;
}

cairo_surface_t *icon_load_name(const char *name, const char *theme_path, int size) {
	char path[1024];
	if (!name || !*name || !find_icon(name, theme_path, path, sizeof(path)))
		return NULL;

	size_t len = strlen(path);
	if (len > 4 && !strcmp(path + len - 4, ".svg")) {
		GError *err = NULL;
		RsvgHandle *svg = rsvg_handle_new_from_file(path, &err);
		if (!svg) {
			g_clear_error(&err);
			return NULL;
		}
		cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
		cairo_t *cr = cairo_create(dst);
		RsvgRectangle viewport = {0, 0, size, size};
		rsvg_handle_render_document(svg, cr, &viewport, &err);
		g_clear_error(&err);
		cairo_destroy(cr);
		g_object_unref(svg);
		return dst;
	}

	cairo_surface_t *png = cairo_image_surface_create_from_png(path);
	if (cairo_surface_status(png) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(png);
		return NULL;
	}
	cairo_surface_t *dst = fit(png, cairo_image_surface_get_width(png),
		cairo_image_surface_get_height(png), size);
	cairo_surface_destroy(png);
	return dst;
}

/* SNI pixmaps: ARGB32 in network byte order, not premultiplied */
cairo_surface_t *icon_load_pixmap(int width, int height, const uint8_t *argb, int size) {
	if (width <= 0 || height <= 0 || width > 1024 || height > 1024)
		return NULL;
	cairo_surface_t *src = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	uint8_t *dst = cairo_image_surface_get_data(src);
	int stride = cairo_image_surface_get_stride(src);
	for (int y = 0; y < height; y++) {
		uint32_t *row = (uint32_t *)(dst + y * stride);
		for (int x = 0; x < width; x++) {
			const uint8_t *p = argb + 4 * (y * width + x);
			uint32_t a = p[0], r = p[1], g = p[2], b = p[3];
			r = r * a / 255;
			g = g * a / 255;
			b = b * a / 255;
			row[x] = a << 24 | r << 16 | g << 8 | b;
		}
	}
	cairo_surface_mark_dirty(src);
	cairo_surface_t *out = fit(src, width, height, size);
	cairo_surface_destroy(src);
	return out;
}

/* Notifications' image-data: RGB or RGBA rows, 8 bits a channel, not
 * premultiplied */
cairo_surface_t *icon_load_rgba(int width, int height, int rowstride, bool alpha,
		const uint8_t *data, int size) {
	if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
		return NULL;
	int channels = alpha ? 4 : 3;
	if (rowstride < width * channels)
		return NULL;
	cairo_surface_t *src = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	uint8_t *dst = cairo_image_surface_get_data(src);
	int stride = cairo_image_surface_get_stride(src);
	for (int y = 0; y < height; y++) {
		uint32_t *row = (uint32_t *)(dst + y * stride);
		const uint8_t *in = data + (size_t)y * rowstride;
		for (int x = 0; x < width; x++) {
			const uint8_t *p = in + x * channels;
			uint32_t a = alpha ? p[3] : 255;
			uint32_t r = p[0] * a / 255, g = p[1] * a / 255, b = p[2] * a / 255;
			row[x] = a << 24 | r << 16 | g << 8 | b;
		}
	}
	cairo_surface_mark_dirty(src);
	cairo_surface_t *out = fit(src, width, height, size);
	cairo_surface_destroy(src);
	return out;
}
