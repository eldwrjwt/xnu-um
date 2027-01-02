/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Where guest memory lies in the host program, page by page, when guest addresses are not host addresses. The translated code reads this table itself
 * (engine/pages.patch), so its form is fixed: a root with one pointer for each 512 MiB, and behind it two words for each 4 KiB page, one for loads
 * and one for stores: host address minus guest address, or 0 for "not allowed". */
#ifndef A64_PAGES_H
#define A64_PAGES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A64_PAGE 4096ull
#define A64_LEAF_BITS 29
#define A64_GUEST_BITS 47

struct a64_pages;
struct a64_pages *a64_pages_new(void);		/* nothing is mapped; NULL: no memory */
void a64_pages_free(struct a64_pages *p);	/* no thread may be in translated code */
/* Guest pages [guest, guest + len) are at `host` from now on, to be read, and written if `write`; host NULL: they are nowhere. Everything page aligned.
 * False: no memory for the table, or an address out of range or equal to its host address; then nothing was changed.
 * One caller at a time. Threads in translated code may use the old entry until they have come out once (a64_visit): before the memory
 * behind it is given away, the caller sees to that. */
bool a64_pages_set(struct a64_pages *p, uint64_t guest, void *host, uint64_t len, bool write);
void *a64_pages_at(const struct a64_pages *p, uint64_t guest, bool write);	/* NULL: not allowed. Good up to the end of the page */
void *a64_pages_root(const struct a64_pages *p);
uint64_t a64_pages_bytes(const struct a64_pages *p);	/* address space of the second level */

#ifdef __cplusplus
}
#endif
#endif
