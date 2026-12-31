/*
 * A small bounded JSON reader (RFC 8259 subset: no \u escapes beyond ASCII, numbers as double and int64) for the
 * shader translator's pipeline description. The input is the translator's output, which a hostile guest library can
 * influence, so the parser bounds depth, node count and string size and never trusts a length.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_JSON_H
#define UMTL_JSON_H

#include <stddef.h>
#include <stdint.h>

enum ujs_type { UJS_NULL = 0, UJS_BOOL, UJS_NUM, UJS_STR, UJS_ARR, UJS_OBJ };

struct ujs {
	uint8_t type;
	uint8_t b;                 /* UJS_BOOL */
	uint8_t is_int;            /* UJS_NUM without fraction or exponent, fits int64 */
	int64_t i;
	double d;
	const char *s;             /* UJS_STR (NUL terminated, in the document's arena); object member key */
	const char *key;           /* member key when this node is an object member */
	struct ujs *child, *next;  /* UJS_ARR / UJS_OBJ: first child; siblings */
	uint32_t n;                /* children */
};

struct ujs_doc { struct ujs *root; void *mem; };

/* 0 or -1 (malformed, too deep, too big); err gets a static reason */
int  ujs_parse(const char *text, size_t len, struct ujs_doc *doc, const char **err);
void ujs_free(struct ujs_doc *doc);

const struct ujs *ujs_get(const struct ujs *obj, const char *key);     /* member or NULL */
const struct ujs *ujs_at(const struct ujs *arr, uint32_t i);           /* element or NULL */
int  ujs_u32(const struct ujs *v, uint32_t *out);                       /* 0: integer in [0, 2^32) */
int  ujs_is(const struct ujs *v, const char *str);                      /* string equal to str */

#endif
