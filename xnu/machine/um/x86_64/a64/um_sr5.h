/*
 * Slide info version 5 (arm64e shared cache, 16 KiB pages) applied to one 4 KiB page at a time.
 * Plain functions: no locks, no VM calls, no allocation. Used by um_a64sr.c.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SR5_H
#define UM_SR5_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define UM_SR5_PAGE   4096u
#define UM_SR5_BLOCK  16384u

/* signs a plain pointer with the shared cache's IA (is_data false) or DA key */
typedef uint64_t (*um_sr5_sign_t)(void *ctx, uint64_t ptr, uint64_t modifier, bool is_data);

struct um_sr5 {
	const uint8_t *starts;          /* the table of 16-bit chain starts in the caller's copy of the slide info */
	uint32_t       nstarts;
	uint64_t       base;            /* slid address of the region's first byte: value_add + slide */
	uint64_t       limit;           /* pointers must be below base + limit */
	um_sr5_sign_t  sign;            /* NULL: signed pointers are written plain (a program whose keys are off) */
	void          *ctx;
};

/* where the chain of one 16 KiB block goes on. next: offset in the block, UM_SR5_BLOCK when it has ended */
struct um_sr5_walk {
	uint32_t next;
	uint32_t sub;                   /* the page of the block that comes next, 0 to 3 */
	bool     bad;
};

/* code signing marks of the source pages read for one page, each a bit mask of VMP_CS_* */
struct um_sr5_marks {
	unsigned validated, tainted, nx;
};

/*
 * Checks slide info of size bytes for a mapping of map_size bytes and fills *s. region_base: unslid address of the region,
 * region_size: its size. False: the slide info must be refused. info is the kernel's own copy and stays valid as long as *s.
 */
bool um_sr5_init(struct um_sr5 *s, const void *info, size_t size, uint64_t map_size, uint64_t region_base,
    uint64_t region_size, uint32_t slide, um_sr5_sign_t sign, void *ctx);

/* start with block number block of the mapping. False: refuse the page */
bool um_sr5_begin(const struct um_sr5 *s, uint32_t block, struct um_sr5_walk *w);

/*
 * The next page of the block, in order from page 0. page: a private copy of the original 4 KiB, 8-byte aligned. uva: its slid user
 * address. write false: only follow the chain. write true: put the corrected pointers into page. False: refuse the wanted page; page may be half
 * written and must be thrown away.
 */
bool um_sr5_page(const struct um_sr5 *s, struct um_sr5_walk *w, void *page, uint64_t uva, bool write);

/* the pages before the wanted one need not be read once this is true */
static inline bool
um_sr5_ended(const struct um_sr5_walk *w)
{
	return w->next == UM_SR5_BLOCK;
}
/* go straight to page sub of the block, only if the chain has ended or goes on in that page or later */
bool um_sr5_skip_to(struct um_sr5_walk *w, uint32_t sub);

/* first is true for the first page read. checked: all of them; tainted, not executable: any of them */
static inline void
um_sr5_mark(struct um_sr5_marks *m, bool first, unsigned validated, unsigned tainted, unsigned nx)
{
	m->validated = first ? validated : m->validated & validated;
	m->tainted = first ? tainted : m->tainted | tainted;
	m->nx = first ? nx : m->nx | nx;
}
#endif
