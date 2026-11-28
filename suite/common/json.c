#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

struct parser {
	const char *p;
	int depth;
};

static bool parse_value(struct parser *ps, struct json *out);
static void free_members(struct json *j);

static void skip_ws(struct parser *ps) {
	while (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r')
		ps->p++;
}

static void put_utf8(char **o, uint32_t cp) {
	if (cp < 0x80) {
		*(*o)++ = cp;
	} else if (cp < 0x800) {
		*(*o)++ = 0xc0 | (cp >> 6);
		*(*o)++ = 0x80 | (cp & 0x3f);
	} else if (cp < 0x10000) {
		*(*o)++ = 0xe0 | (cp >> 12);
		*(*o)++ = 0x80 | ((cp >> 6) & 0x3f);
		*(*o)++ = 0x80 | (cp & 0x3f);
	} else {
		*(*o)++ = 0xf0 | (cp >> 18);
		*(*o)++ = 0x80 | ((cp >> 12) & 0x3f);
		*(*o)++ = 0x80 | ((cp >> 6) & 0x3f);
		*(*o)++ = 0x80 | (cp & 0x3f);
	}
}

static int hex4(const char *s, uint32_t *out) {
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		char c = s[i];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= c - '0';
		else if (c >= 'a' && c <= 'f')
			v |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			v |= c - 'A' + 10;
		else
			return -1;
	}
	*out = v;
	return 0;
}

static char *parse_string(struct parser *ps) {
	if (*ps->p != '"')
		return NULL;
	ps->p++;
	/* Escapes only ever shrink, so the raw length is enough */
	const char *end = ps->p;
	while (*end && *end != '"')
		end += (*end == '\\' && end[1]) ? 2 : 1;
	if (*end != '"')
		return NULL;
	char *s = malloc(end - ps->p + 1), *o = s;
	if (!s)
		return NULL;
	while (ps->p < end) {
		char c = *ps->p++;
		if (c != '\\') {
			*o++ = c;
			continue;
		}
		c = *ps->p++;
		switch (c) {
		case 'n': *o++ = '\n'; break;
		case 't': *o++ = '\t'; break;
		case 'r': *o++ = '\r'; break;
		case 'b': *o++ = '\b'; break;
		case 'f': *o++ = '\f'; break;
		case 'u': {
			uint32_t cp;
			if (end - ps->p < 4 || hex4(ps->p, &cp) < 0) {
				free(s);
				return NULL;
			}
			ps->p += 4;
			/* Surrogate pair */
			uint32_t lo;
			if (cp >= 0xd800 && cp < 0xdc00 && end - ps->p >= 6 &&
					ps->p[0] == '\\' && ps->p[1] == 'u' && hex4(ps->p + 2, &lo) == 0 &&
					lo >= 0xdc00 && lo < 0xe000) {
				cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
				ps->p += 6;
			}
			put_utf8(&o, cp);
			break;
		}
		default: *o++ = c; break;
		}
	}
	*o = '\0';
	ps->p = end + 1;
	return s;
}

static bool push(struct json *container, struct json *item) {
	struct json *items = realloc(container->items, (container->len + 1) * sizeof(*items));
	if (!items)
		return false;
	container->items = items;
	container->items[container->len++] = *item;
	return true;
}

static bool parse_container(struct parser *ps, struct json *out, bool object) {
	char close = object ? '}' : ']';
	out->type = object ? JSON_OBJECT : JSON_ARRAY;
	out->items = NULL;
	out->len = 0;
	ps->p++;
	if (++ps->depth > 64)
		return false;
	skip_ws(ps);
	if (*ps->p == close) {
		ps->p++;
		ps->depth--;
		return true;
	}
	for (;;) {
		struct json item = {0};
		skip_ws(ps);
		if (object) {
			item.key = parse_string(ps);
			if (!item.key)
				return false;
			skip_ws(ps);
			if (*ps->p++ != ':') {
				free(item.key);
				return false;
			}
		}
		if (!parse_value(ps, &item) || !push(out, &item)) {
			/* What's already in out is freed with the root */
			free_members(&item);
			free(item.key);
			return false;
		}
		skip_ws(ps);
		if (*ps->p == ',') {
			ps->p++;
			continue;
		}
		if (*ps->p == close) {
			ps->p++;
			ps->depth--;
			return true;
		}
		return false;
	}
}

static bool parse_value(struct parser *ps, struct json *out) {
	skip_ws(ps);
	char c = *ps->p;
	if (c == '{' || c == '[')
		return parse_container(ps, out, c == '{');
	if (c == '"') {
		out->type = JSON_STRING;
		out->string = parse_string(ps);
		return out->string != NULL;
	}
	if (!strncmp(ps->p, "true", 4) || !strncmp(ps->p, "false", 5)) {
		out->type = JSON_BOOL;
		out->boolean = c == 't';
		ps->p += out->boolean ? 4 : 5;
		return true;
	}
	if (!strncmp(ps->p, "null", 4)) {
		out->type = JSON_NULL;
		ps->p += 4;
		return true;
	}
	char *end;
	out->type = JSON_NUMBER;
	out->number = strtod(ps->p, &end);
	if (end == ps->p)
		return false;
	ps->p = end;
	return true;
}

static void free_members(struct json *j) {
	if (j->type == JSON_STRING)
		free(j->string);
	else if (j->type == JSON_ARRAY || j->type == JSON_OBJECT) {
		for (size_t i = 0; i < j->len; i++) {
			free_members(&j->items[i]);
			free(j->items[i].key);
		}
		free(j->items);
	}
}

void json_free(struct json *j) {
	if (!j)
		return;
	free_members(j);
	free(j);
}

struct json *json_parse(const char *text) {
	struct parser ps = {.p = text};
	struct json *root = calloc(1, sizeof(*root));
	if (!root)
		return NULL;
	if (!parse_value(&ps, root)) {
		free_members(root);
		free(root);
		return NULL;
	}
	return root;
}

struct json *json_get(const struct json *obj, const char *key) {
	if (!obj || obj->type != JSON_OBJECT)
		return NULL;
	for (size_t i = 0; i < obj->len; i++)
		if (!strcmp(obj->items[i].key, key))
			return &obj->items[i];
	return NULL;
}

struct json *json_at(const struct json *arr, size_t i) {
	if (!arr || (arr->type != JSON_ARRAY && arr->type != JSON_OBJECT) || i >= arr->len)
		return NULL;
	return &arr->items[i];
}

size_t json_len(const struct json *arr) {
	return arr && (arr->type == JSON_ARRAY || arr->type == JSON_OBJECT) ? arr->len : 0;
}

const char *json_str(const struct json *j, const char *fallback) {
	return j && j->type == JSON_STRING ? j->string : fallback;
}

double json_num(const struct json *j, double fallback) {
	return j && j->type == JSON_NUMBER ? j->number : fallback;
}

bool json_bool(const struct json *j, bool fallback) {
	return j && j->type == JSON_BOOL ? j->boolean : fallback;
}
