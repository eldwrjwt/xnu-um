/*
 * xnu-um: heap file (boot-arg um_heapf, default 0; in-process mode only). A range of zone memory is backed by a host file of
 * its own. File offset = va - base, mapped once per host process, so a zone page needs no map call. The frame that XNU took
 * for the page stays accounted but holds no host memory. While the page is in the zone its vm_page carries a page number of
 * the heap window, whose physical address means "va - base" (um_phystokv gives the zone address itself).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HEAPF_H
#define UM_HEAPF_H
#include <stdint.h>
#include <stdbool.h>
#include <mach/vm_types.h>
struct vm_page;
__BEGIN_DECLS
extern uint64_t um_hf_base, um_hf_size, um_hf_pa;       /* size 0 = off */
extern uint64_t um_hf_ro, um_hf_ro_size, um_hf_ro_alias; /* the read-only zones: written through the alias */
static inline bool
um_hf_va(uint64_t va)
{
	return __builtin_expect(um_hf_size != 0, 0) && va - um_hf_base < um_hf_size;
}
static inline bool
um_hf_is_pa(uint64_t pa)
{
	return __builtin_expect(um_hf_size != 0, 0) && pa - um_hf_pa < um_hf_size;
}
extern uint32_t um_hf_want;                             /* boot-arg um_heapf: 0 off, 1 zones GEN1, 2 GEN0 to GEN3, 3 all */
/* where the kernel may write the page at window address pa */
static inline uint64_t
um_hf_kv(uint64_t pa)
{
	uint64_t va = um_hf_base + (pa - um_hf_pa);

	return va - um_hf_ro < um_hf_ro_size ? um_hf_ro_alias + (va - um_hf_ro) : va;
}
uint64_t um_pmap_hf_switch(uint64_t va, uint64_t pa);   /* um_pmap.c: page number of a mapped page; returns the old pa, 0 = none */
bool um_hf_start(uint64_t base, uint64_t size, uint64_t ro, uint64_t ro_size, uint64_t moved);         /* once, before the first page of the range is populated */
void um_hf_take(struct vm_page *list, uint64_t va, uint64_t size, bool dirty);      /* pages about to be populated at va */
ppnum_t um_hf_clean(ppnum_t next);                      /* a free page whose frame holds no host memory: a hint */
void um_hf_give_on(struct vm_page *m);
static inline void
um_hf_give(struct vm_page *m)                           /* removed from its object: its own number again */
{
	if (__builtin_expect(um_hf_size != 0, 0)) {
		um_hf_give_on(m);
	}
}
extern uint64_t um_hf_st[4];     /* pages in, pages out, frames emptied, calls for that */
void um_hf_bad(const char *what, uint64_t va, uint64_t pa) __attribute__((noreturn, cold));
__END_DECLS
#endif
