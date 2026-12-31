/*
 * xnu-um host: minimal XML property-list reader (see plist.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "plist.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct pp { const char *p, *e; char *err; size_t errlen; int depth; };

static void perr(struct pp *s, const char *fmt, ...)
{
	if (!s->err || !s->errlen || s->err[0])
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s->err, s->errlen, fmt, ap);
	va_end(ap);
}

static void skip_ws(struct pp *s)
{
	for (;;) {
		while (s->p < s->e && (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r'))
			s->p++;
		if (s->e - s->p >= 4 && !memcmp(s->p, "<!--", 4)) {
			const char *q = strstr(s->p, "-->");
			s->p = q && q < s->e ? q + 3 : s->e;
			continue;
		}
		if (s->e - s->p >= 2 && (!memcmp(s->p, "<?", 2) || !memcmp(s->p, "<!", 2))) {
			const char *q = memchr(s->p, '>', (size_t)(s->e - s->p));
			s->p = q ? q + 1 : s->e;
			continue;
		}
		return;
	}
}

/* reads "<name attrs>" or "<name/>"; returns 1 = open, 2 = empty element, 3 = close tag, 0 = error */
static int tag(struct pp *s, char *name, size_t nl)
{
	skip_ws(s);
	if (s->p >= s->e || *s->p != '<') { perr(s, "plist: expected '<' at offset %ld", (long)(s->e - s->p)); return 0; }
	s->p++;
	int close = 0;
	if (s->p < s->e && *s->p == '/') { close = 1; s->p++; }
	size_t i = 0;
	while (s->p < s->e && *s->p != '>' && *s->p != '/' && *s->p != ' ' && *s->p != '\t' && *s->p != '\n' && *s->p != '\r') {
		if (i + 1 < nl) name[i++] = *s->p;
		s->p++;
	}
	name[i] = 0;
	int empty = 0;
	while (s->p < s->e && *s->p != '>') { if (*s->p == '/') empty = 1; s->p++; }
	if (s->p >= s->e) { perr(s, "plist: unterminated tag <%s", name); return 0; }
	s->p++;
	return close ? 3 : empty ? 2 : 1;
}

static char *text_until(struct pp *s, const char *endtag, int decode)
{
	size_t el = strlen(endtag);
	const char *q = s->p;
	while (q + el <= s->e && memcmp(q, endtag, el))
		q++;
	if (q + el > s->e) { perr(s, "plist: missing %s", endtag); return NULL; }
	size_t n = (size_t)(q - s->p);
	char *o = malloc(n + 1), *w = o;
	if (!o) return NULL;
	for (const char *r = s->p; r < q;) {
		if (decode && *r == '&') {
			static const struct { const char *e; char c; } ents[] = { { "&lt;", '<' }, { "&gt;", '>' }, { "&amp;", '&' }, { "&quot;", '"' }, { "&apos;", '\'' } };
			int hit = 0;
			for (unsigned k = 0; k < 5; k++) {
				size_t l = strlen(ents[k].e);
				if ((size_t)(q - r) >= l && !memcmp(r, ents[k].e, l)) { *w++ = ents[k].c; r += l; hit = 1; break; }
			}
			if (hit) continue;
			if (q - r > 3 && r[1] == '#') {
				char *end;
				long v = r[2] == 'x' ? strtol(r + 3, &end, 16) : strtol(r + 2, &end, 10);
				if (end < q && *end == ';' && v > 0 && v < 128) { *w++ = (char)v; r = end + 1; continue; }
			}
		}
		*w++ = *r++;
	}
	*w = 0;
	s->p = q + el;
	return o;
}

static struct um_pl *value(struct pp *s);

static struct um_pl *container(struct pp *s, enum um_pl_type t, const char *lo)
{
	struct um_pl *n = calloc(1, sizeof(*n)), **tail = &n->child;
	if (!n) return NULL;
	n->type = t;
	n->src_lo = lo;
	const char *endname = t == UM_PL_DICT ? "dict" : "array";
	for (;;) {
		skip_ws(s);
		const char *save = s->p;
		char nm[32];
		int k = tag(s, nm, sizeof(nm));
		if (!k) goto bad;
		if (k == 3) {
			if (strcmp(nm, endname)) { perr(s, "plist: </%s> closes <%s>", nm, endname); goto bad; }
			n->src_hi = s->p;
			return n;
		}
		char *key = NULL;
		if (t == UM_PL_DICT) {
			if (strcmp(nm, "key")) { perr(s, "plist: expected <key> in <dict>, got <%s>", nm); goto bad; }
			if (k == 2) key = strdup("");
			else if (!(key = text_until(s, "</key>", 1))) goto bad;
		} else {
			s->p = save;
		}
		struct um_pl *v = value(s);
		if (!v) { free(key); goto bad; }
		v->key = key;
		*tail = v;
		tail = &v->next;
	}
bad:
	um_pl_free(n);
	return NULL;
}

static struct um_pl *value(struct pp *s)
{
	if (++s->depth > 64) { perr(s, "plist: nesting too deep"); return NULL; }
	skip_ws(s);
	const char *lo = s->p;
	char nm[32];
	int k = tag(s, nm, sizeof(nm));
	struct um_pl *n = NULL;
	if (!k || k == 3) { if (k == 3) perr(s, "plist: unexpected </%s>", nm); goto out; }
	if (!strcmp(nm, "dict") || !strcmp(nm, "array")) {
		enum um_pl_type t = nm[0] == 'd' ? UM_PL_DICT : UM_PL_ARRAY;
		if (k == 2) { n = calloc(1, sizeof(*n)); if (n) { n->type = t; n->src_lo = lo; n->src_hi = s->p; } }
		else n = container(s, t, lo);
		goto out;
	}
	static const struct { const char *nm; enum um_pl_type t; } leaf[] = {
		{ "string", UM_PL_STRING }, { "integer", UM_PL_INTEGER }, { "data", UM_PL_DATA }, { "date", UM_PL_DATE }, { "real", UM_PL_REAL },
	};
	if (!strcmp(nm, "true") || !strcmp(nm, "false")) {
		if (k != 2) { char e2[40]; snprintf(e2, sizeof(e2), "</%s>", nm); free(text_until(s, e2, 0)); }
		n = calloc(1, sizeof(*n));
		if (n) { n->type = UM_PL_BOOL; n->str = strdup(nm); }
		goto done;
	}
	for (unsigned i = 0; i < sizeof(leaf) / sizeof(leaf[0]); i++)
		if (!strcmp(nm, leaf[i].nm)) {
			n = calloc(1, sizeof(*n));
			if (!n) goto out;
			n->type = leaf[i].t;
			if (k == 2) n->str = strdup("");
			else {
				char e2[40];
				snprintf(e2, sizeof(e2), "</%s>", nm);
				if (!(n->str = text_until(s, e2, 1))) { free(n); n = NULL; goto out; }
			}
			goto done;
		}
	perr(s, "plist: unknown element <%s>", nm);
	goto out;
done:
	if (n) { n->src_lo = lo; n->src_hi = s->p; }
out:
	s->depth--;
	return n;
}

struct um_pl *um_pl_parse(const char *text, size_t len, char *err, size_t errlen)
{
	struct pp s = { text, text + len, err, errlen, 0 };
	if (err && errlen) err[0] = 0;
	if (len >= 8 && !memcmp(text, "bplist00", 8)) { perr(&s, "plist: binary plist not supported (convert with plutil -convert xml1)"); return NULL; }
	skip_ws(&s);
	char nm[32];
	const char *save = s.p;
	int k = tag(&s, nm, sizeof(nm));
	if (k == 1 && !strcmp(nm, "plist"))
		return value(&s);
	s.p = save;
	return value(&s);
}

void um_pl_free(struct um_pl *n)
{
	while (n) {
		struct um_pl *nx = n->next;
		um_pl_free(n->child);
		free(n->key);
		free(n->str);
		free(n);
		n = nx;
	}
}

const struct um_pl *um_pl_get(const struct um_pl *d, const char *key)
{
	if (!d || d->type != UM_PL_DICT)
		return NULL;
	for (const struct um_pl *c = d->child; c; c = c->next)
		if (c->key && !strcmp(c->key, key))
			return c;
	return NULL;
}

const char *um_pl_str(const struct um_pl *d, const char *key)
{
	const struct um_pl *v = um_pl_get(d, key);
	return v && v->type == UM_PL_STRING ? v->str : NULL;
}
