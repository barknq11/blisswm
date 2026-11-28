#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blisswm.h"

static void sb_reserve(struct strbuf *sb, size_t extra) {
	if (sb->len + extra + 1 <= sb->cap)
		return;
	size_t cap = sb->cap ? sb->cap : 256;
	while (cap < sb->len + extra + 1)
		cap *= 2;
	char *data = realloc(sb->data, cap);
	if (!data)
		abort();
	sb->data = data;
	sb->cap = cap;
}

void sb_append(struct strbuf *sb, const char *s, size_t n) {
	sb_reserve(sb, n);
	memcpy(sb->data + sb->len, s, n);
	sb->len += n;
	sb->data[sb->len] = '\0';
}

void sb_puts(struct strbuf *sb, const char *s) {
	sb_append(sb, s, strlen(s));
}

void sb_printf(struct strbuf *sb, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	sb_reserve(sb, n);
	va_start(ap, fmt);
	vsnprintf(sb->data + sb->len, n + 1, fmt, ap);
	va_end(ap);
	sb->len += n;
}

/* Quoted and escaped JSON string; NULL becomes null */
void sb_json_str(struct strbuf *sb, const char *s) {
	if (!s) {
		sb_puts(sb, "null");
		return;
	}
	sb_puts(sb, "\"");
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '"': sb_puts(sb, "\\\""); break;
		case '\\': sb_puts(sb, "\\\\"); break;
		case '\n': sb_puts(sb, "\\n"); break;
		case '\r': sb_puts(sb, "\\r"); break;
		case '\t': sb_puts(sb, "\\t"); break;
		default:
			if (*p < 0x20)
				sb_printf(sb, "\\u%04x", *p);
			else
				sb_append(sb, (const char *)p, 1);
		}
	}
	sb_puts(sb, "\"");
}

void sb_reset(struct strbuf *sb) {
	sb->len = 0;
	if (sb->data)
		sb->data[0] = '\0';
}

void sb_free(struct strbuf *sb) {
	free(sb->data);
	*sb = (struct strbuf){0};
}

char *xstrdup(const char *s) {
	if (!s)
		return NULL;
	char *d = strdup(s);
	if (!d)
		abort();
	return d;
}

char *read_file(const char *path, char **err) {
	FILE *f = fopen(path, "r");
	if (!f) {
		if (err) {
			struct strbuf sb = {0};
			sb_printf(&sb, "%s: %s", path, strerror(errno));
			*err = sb.data;
		}
		return NULL;
	}
	struct strbuf sb = {0};
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		sb_append(&sb, buf, n);
	fclose(f);
	if (!sb.data)
		sb_puts(&sb, "");
	return sb.data;
}
