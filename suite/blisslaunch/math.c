#include <math.h>
#include <stdlib.h>

#include "launch.h"

/* Arithmetic for the launcher: + - * / % ^, brackets and unary minus, with
 * the usual precedence (^ binds tightest and to the right). Commas are
 * thousands separators and ignored. */

struct parser {
	const char *p;
	bool ok;
};

static double expr(struct parser *ps);

static void skip(struct parser *ps) {
	while (*ps->p == ' ' || *ps->p == ',')
		ps->p++;
}

static double primary(struct parser *ps) {
	skip(ps);
	if (*ps->p == '(') {
		ps->p++;
		double v = expr(ps);
		skip(ps);
		if (*ps->p == ')')
			ps->p++;
		else
			ps->ok = false;
		return v;
	}
	if (*ps->p == '-' || *ps->p == '+') {
		bool neg = *ps->p == '-';
		ps->p++;
		double v = primary(ps);
		return neg ? -v : v;
	}
	char *end;
	double v = strtod(ps->p, &end);
	if (end == ps->p)
		ps->ok = false;
	ps->p = end;
	return v;
}

static double power(struct parser *ps) {
	double base = primary(ps);
	skip(ps);
	if (*ps->p == '^') {
		ps->p++;
		return pow(base, power(ps));
	}
	return base;
}

static double term(struct parser *ps) {
	double v = power(ps);
	for (;;) {
		skip(ps);
		char op = *ps->p;
		if (op != '*' && op != '/' && op != '%')
			return v;
		ps->p++;
		double r = power(ps);
		if (op == '*')
			v *= r;
		else if (op == '/')
			v /= r;
		else
			v = fmod(v, r);
	}
}

static double expr(struct parser *ps) {
	double v = term(ps);
	for (;;) {
		skip(ps);
		char op = *ps->p;
		if (op != '+' && op != '-')
			return v;
		ps->p++;
		double r = term(ps);
		v = op == '+' ? v + r : v - r;
	}
}

bool math_eval(const char *s, double *out) {
	struct parser ps = {.p = s, .ok = true};
	double v = expr(&ps);
	skip(&ps);
	if (!ps.ok || *ps.p || isnan(v) || isinf(v))
		return false;
	*out = v;
	return true;
}
