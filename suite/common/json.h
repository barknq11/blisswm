#ifndef BLISS_JSON_H
#define BLISS_JSON_H

#include <stdbool.h>
#include <stddef.h>

/* A small JSON reader for blisswm's IPC replies. Parses into a tree that
 * is freed in one go. */

enum json_type { JSON_NULL, JSON_BOOL, JSON_NUMBER, JSON_STRING, JSON_ARRAY, JSON_OBJECT };

struct json {
	enum json_type type;
	char *key; /* set on members of an object */
	union {
		bool boolean;
		double number;
		char *string;
		struct {
			struct json *items;
			size_t len;
		};
	};
};

struct json *json_parse(const char *text);
void json_free(struct json *j);

/* Lookups that tolerate NULL and wrong types, for chaining */
struct json *json_get(const struct json *obj, const char *key);
struct json *json_at(const struct json *arr, size_t i);
size_t json_len(const struct json *arr);
const char *json_str(const struct json *j, const char *fallback);
double json_num(const struct json *j, double fallback);
bool json_bool(const struct json *j, bool fallback);

#endif
