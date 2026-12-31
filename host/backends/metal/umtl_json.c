/*
 * Bounded JSON reader (see umtl_json.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umtl_json.h"

#include <stdlib.h>
#include <string.h>

#define UJS_MAX_DEPTH 48
#define UJS_MAX_NODES 65536
#define UJS_MAX_TEXT  (4u << 20)

struct pst {
	const char *p, *end;
	struct ujs *nodes;
	uint32_t nn, cap;
	char *str;                 /* string arena: never longer than the input */
	size_t ns;
	const char *err;
};

static void ws(struct pst *t)
{
	while (t->p < t->end && (*t->p == ' ' || *t->p == '\t' || *t->p == '\n' || *t->p == '\r'))
		t->p++;
}

static struct ujs *node(struct pst *t)
{
	if (t->nn == t->cap) {
		t->err = "too many values";
		return NULL;
	}
	struct ujs *n = &t->nodes[t->nn++];
	memset(n, 0, sizeof(*n));
	return n;
}

static int hexv(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static const char *string(struct pst *t)
{
	if (t->p >= t->end || *t->p != '"')
		return NULL;
	t->p++;
	char *out = t->str + t->ns, *o = out;
	while (t->p < t->end && *t->p != '"') {
		unsigned char c = (unsigned char)*t->p++;
		if (c < 0x20)
			return NULL;
		if (c == '\\') {
			if (t->p >= t->end)
				return NULL;
			char e = *t->p++;
			switch (e) {
			case '"': case '\\': case '/': *o++ = e; break;
			case 'b': *o++ = '\b'; break;
			case 'f': *o++ = '\f'; break;
			case 'n': *o++ = '\n'; break;
			case 'r': *o++ = '\r'; break;
			case 't': *o++ = '\t'; break;
			case 'u': {
				if (t->end - t->p < 4)
					return NULL;
				int v = 0;
				for (int k = 0; k < 4; k++) {
					int h = hexv(t->p[k]);
					if (h < 0)
						return NULL;
					v = v * 16 + h;
				}
				t->p += 4;
				*o++ = (v > 0 && v < 0x80) ? (char)v : '?';   /* names we read are ASCII */
				break;
			}
			default:
				return NULL;
			}
		} else {
			*o++ = (char)c;
		}
	}
	if (t->p >= t->end)
		return NULL;
	t->p++;
	*o++ = 0;
	t->ns += (size_t)(o - out);
	return out;
}

static struct ujs *value(struct pst *t, int depth);

static struct ujs *number(struct pst *t)
{
	const char *s = t->p;
	int is_int = 1;
	if (t->p < t->end && *t->p == '-')
		t->p++;
	const char *digits = t->p;
	while (t->p < t->end && *t->p >= '0' && *t->p <= '9')
		t->p++;
	if (t->p == digits || (*digits == '0' && t->p - digits > 1))   /* RFC 8259: no leading zeros */
		return NULL;
	if (t->p < t->end && *t->p == '.') {
		is_int = 0;
		const char *f = ++t->p;
		while (t->p < t->end && *t->p >= '0' && *t->p <= '9')
			t->p++;
		if (t->p == f)
			return NULL;
	}
	if (t->p < t->end && (*t->p == 'e' || *t->p == 'E')) {
		is_int = 0;
		t->p++;
		if (t->p < t->end && (*t->p == '+' || *t->p == '-'))
			t->p++;
		const char *x = t->p;
		while (t->p < t->end && *t->p >= '0' && *t->p <= '9')
			t->p++;
		if (t->p == x)
			return NULL;
	}
	size_t n = (size_t)(t->p - s);
	char buf[64];
	if (n >= sizeof(buf))
		return NULL;
	memcpy(buf, s, n);
	buf[n] = 0;
	struct ujs *v = node(t);
	if (!v)
		return NULL;
	v->type = UJS_NUM;
	v->d = strtod(buf, NULL);
	if (is_int && n <= 19) {   /* at most 18 digits plus a sign: always fits int64 */
		v->is_int = 1;
		v->i = strtoll(buf, NULL, 10);
	}
	return v;
}

static int lit(struct pst *t, const char *w)
{
	size_t n = strlen(w);
	if ((size_t)(t->end - t->p) < n || memcmp(t->p, w, n))
		return 0;
	t->p += n;
	return 1;
}

static struct ujs *container(struct pst *t, int depth, int obj)
{
	struct ujs *v = node(t);
	if (!v)
		return NULL;
	v->type = obj ? UJS_OBJ : UJS_ARR;
	t->p++;
	ws(t);
	struct ujs **link = &v->child;
	if (t->p < t->end && *t->p == (obj ? '}' : ']')) {
		t->p++;
		return v;
	}
	for (;;) {
		const char *key = NULL;
		ws(t);
		if (obj) {
			if (!(key = string(t)))
				return NULL;
			ws(t);
			if (t->p >= t->end || *t->p != ':')
				return NULL;
			t->p++;
		}
		struct ujs *c = value(t, depth + 1);
		if (!c)
			return NULL;
		c->key = key;
		*link = c;
		link = &c->next;
		v->n++;
		ws(t);
		if (t->p >= t->end)
			return NULL;
		if (*t->p == ',') {
			t->p++;
			continue;
		}
		if (*t->p == (obj ? '}' : ']')) {
			t->p++;
			return v;
		}
		return NULL;
	}
}

static struct ujs *value(struct pst *t, int depth)
{
	if (depth > UJS_MAX_DEPTH) {
		t->err = "nested too deep";
		return NULL;
	}
	ws(t);
	if (t->p >= t->end)
		return NULL;
	struct ujs *v;
	switch (*t->p) {
	case '{': return container(t, depth, 1);
	case '[': return container(t, depth, 0);
	case '"': {
		const char *s = string(t);
		if (!s || !(v = node(t)))
			return NULL;
		v->type = UJS_STR;
		v->s = s;
		return v;
	}
	case 't': case 'f': case 'n': {
		int k = lit(t, "true") ? 1 : lit(t, "false") ? 2 : lit(t, "null") ? 3 : 0;
		if (!k || !(v = node(t)))
			return NULL;
		v->type = k == 3 ? UJS_NULL : UJS_BOOL;
		v->b = k == 1;
		return v;
	}
	default:
		return number(t);
	}
}

int ujs_parse(const char *text, size_t len, struct ujs_doc *doc, const char **err)
{
	memset(doc, 0, sizeof(*doc));
	*err = "too big";
	if (len > UJS_MAX_TEXT)
		return -1;
	/* one block: nodes, then the string arena (each string is shorter than its source text). Every value takes at
	   least one byte of text plus a separator, so len / 2 + 2 nodes always suffice */
	size_t cap = len / 2 + 2 < UJS_MAX_NODES ? len / 2 + 2 : UJS_MAX_NODES;
	size_t nodes_sz = sizeof(struct ujs) * cap;
	char *mem = malloc(nodes_sz + len + 1);
	*err = "out of memory";
	if (!mem)
		return -1;
	struct pst t = { .p = text, .end = text + len, .nodes = (struct ujs *)(void *)mem, .cap = (uint32_t)cap,
	                 .str = mem + nodes_sz };
	struct ujs *root = value(&t, 0);
	ws(&t);
	if (!root || t.p != t.end) {
		*err = t.err ? t.err : "malformed";
		free(mem);
		return -1;
	}
	doc->root = root;
	doc->mem = mem;
	*err = NULL;
	return 0;
}

void ujs_free(struct ujs_doc *doc)
{
	free(doc->mem);
	memset(doc, 0, sizeof(*doc));
}

const struct ujs *ujs_get(const struct ujs *o, const char *key)
{
	if (!o || o->type != UJS_OBJ)
		return NULL;
	for (const struct ujs *c = o->child; c; c = c->next)
		if (c->key && !strcmp(c->key, key))
			return c;
	return NULL;
}

const struct ujs *ujs_at(const struct ujs *a, uint32_t i)
{
	if (!a || a->type != UJS_ARR)
		return NULL;
	const struct ujs *c = a->child;
	while (c && i--)
		c = c->next;
	return c;
}

int ujs_u32(const struct ujs *v, uint32_t *out)
{
	if (!v || v->type != UJS_NUM || !v->is_int || v->i < 0 || v->i > (int64_t)UINT32_MAX)
		return -1;
	*out = (uint32_t)v->i;
	return 0;
}

int ujs_is(const struct ujs *v, const char *s)
{
	return v && v->type == UJS_STR && !strcmp(v->s, s);
}
