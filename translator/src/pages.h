/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Where guest memory lies in the host program, page by page, when guest addresses are not host addresses. The translated code reads this table itself
 * (engine/pages.patch), so its form is fixed: a root with one pointer for each 512 MiB, and behind it two words for each 4 KiB page, one for loads
 * and one for stores: host address minus guest address plus 1, or 0 for "not allowed". */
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
 * False: no memory for the table, an address out of range, or a page that is elsewhere now and was not taken away first; then nothing was changed.
 * One caller at a time. A thread in translated code may use the old entry, or a copy of it, until it has come out once, and it may use the new entry of one
 * access and the old one of the next. a64_visit, called after a64_run has returned, waits until all have come out. So:
 *   - a right is taken away (also only the one to write): set, visit, and only then count on it, or give the memory away;
 *   - a page gets other host memory: set to NULL, visit, only then copy the contents, and set the new place. With the visit after the copy a late store
 *     would be lost, and without NULL in between a thread could store to the new place and read its old value from the old one;
 *   - a right is added at the same place: nothing to wait for.
 * While a page is away for such a change an access ends as A64_FAULT: wait for the change, look again, and run the instruction again.
 * a64_copy_in, a64_copy_out and a64_cas4 run outside translated code, where a64_visit does not wait for them: the first two kinds of change lie between
 * a64_pages_change and a64_pages_changed, which keep these away. Not for a thread inside a64_run.
 * a64_fork_before makes such a change of its own, up to a64_fork_after: a lock that the caller holds around changes is taken before it, and nobody
 * calls one of the three while holding a lock that is taken between a64_fork_before and the fork. */
bool a64_pages_set(struct a64_pages *p, uint64_t guest, void *host, uint64_t len, bool write);
void a64_pages_change(struct a64_pages *p);
void a64_pages_changed(struct a64_pages *p);
void a64_pages_use(struct a64_pages *p);	/* for those three functions themselves; many at a time */
void a64_pages_used(struct a64_pages *p);
void a64_pages_forked(struct a64_pages *p);	/* in the child of a fork that was made between change and changed: nobody is there but this thread */
void *a64_pages_at(const struct a64_pages *p, uint64_t guest, bool write);	/* NULL: not allowed. Good up to the end of the page */
#ifdef A64_PAGES_SAME	/* only to measure the lookup: each guest address is its host address, and the host's own page rights decide. Never freed or changed */
struct a64_pages *a64_pages_same(void);
#endif
void *a64_pages_root(const struct a64_pages *p);
uint64_t a64_pages_bytes(const struct a64_pages *p);	/* address space of the second level */

#ifdef __cplusplus
}
#endif
#endif
