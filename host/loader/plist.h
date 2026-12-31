/*
 * xnu-um host: minimal XML property-list reader for kext Info.plist files (dict, array, string,
 * integer, true/false, data, date, real). Binary plists are rejected. Nodes point into a private
 * copy of the text; values keep their raw text (entities decoded for strings and keys).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_PLIST_H
#define UM_PLIST_H
#include <stddef.h>
#include <stdint.h>

enum um_pl_type { UM_PL_DICT = 1, UM_PL_ARRAY, UM_PL_STRING, UM_PL_INTEGER, UM_PL_BOOL, UM_PL_DATA, UM_PL_DATE, UM_PL_REAL };

struct um_pl {
	enum um_pl_type type;
	char *key;               /* when a dict member */
	char *str;               /* STRING/INTEGER/DATA/DATE/REAL text; BOOL: "true"/"false" */
	struct um_pl *child;     /* DICT/ARRAY members */
	struct um_pl *next;
	const char *src_lo, *src_hi; /* this element's text in the source document (for re-emitting) */
};

/* parse; returns the root node (NULL + err on failure). The source text must outlive the tree. */
struct um_pl *um_pl_parse(const char *text, size_t len, char *err, size_t errlen);
void um_pl_free(struct um_pl *n);
const struct um_pl *um_pl_get(const struct um_pl *dict, const char *key);
const char *um_pl_str(const struct um_pl *dict, const char *key); /* STRING member or NULL */

#endif
