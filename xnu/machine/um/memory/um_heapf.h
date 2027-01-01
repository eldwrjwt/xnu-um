/*
 * xnu-um: heap file (in-process mode only). A range of kernel memory is backed by a host file of its own, mapped once per
 * host process, so a page of it needs no map call. The frame that XNU took for the page stays accounted but holds no host
 * memory. While the page is in the range its vm_page carries a page number of the heap window, whose physical address
 * means "this place in the file" (um_phystokv gives the range's address itself). At most UM_HF_N ranges: the zones
 * (boot-arg um_heapf, default 0) and the compressor's region (boot-arg um_cfile). They follow each other in the file and
 * in the window, in the order they were started.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HEAPF_H
#define UM_HEAPF_H
#include <stdint.h>
#include <stdbool.h>
#include <mach/vm_types.h>
struct vm_page;
__BEGIN_DECLS
#define UM_HF_N 2
struct um_hf_range {
	uint64_t base, size, pa;                        /* size 0 = not (yet) in use; set last */
};
extern struct um_hf_range um_hf_r[UM_HF_N];
extern uint64_t um_hf_size, um_hf_pa;                   /* the window of all ranges; size 0 = off */
extern uint64_t um_hf_ro, um_hf_ro_size, um_hf_ro_alias; /* the read-only zones: written through the alias */
/* the range of va: 1 + its index, 0 = none */
static inline unsigned
um_hf_at(uint64_t va)
{
	if (__builtin_expect(um_hf_size == 0, 1)) {
		return 0;
	}
	for (unsigned i = 0; i < UM_HF_N; i++) {
		uint64_t s = __atomic_load_n(&um_hf_r[i].size, __ATOMIC_ACQUIRE);       /* then base is the new one */
		if (va - um_hf_r[i].base < s) {
			return i + 1;
		}
	}
	return 0;
}
static inline bool
um_hf_va(uint64_t va)
{
	return um_hf_at(va) != 0;
}
/* the window address of va in range i + 1 = um_hf_at(va) */
static inline uint64_t
um_hf_va_pa(unsigned at, uint64_t va)
{
	return um_hf_r[at - 1].pa + (va - um_hf_r[at - 1].base);
}
static inline bool
um_hf_is_pa(uint64_t pa)
{
	uint64_t s = __atomic_load_n(&um_hf_size, __ATOMIC_ACQUIRE);    /* the window's base is set before it */

	return __builtin_expect(s != 0, 0) && pa - um_hf_pa < s;
}
extern uint32_t um_hf_want;                             /* boot-arg um_heapf: 0 off, 1 zones GEN1, 2 GEN0 to GEN3, 3 all */
extern uint32_t um_cfile;                               /* boot-arg um_cfile: the compressor's region in the file */
void um_cf_start(void);                                 /* vm_compressor_init, once (um_w_vm_pageout.c) */
extern unsigned um_hf_cf;                               /* the compressor's range: 1 + its index, 0 = none */
/* a window page of the compressor's range: the only ones the kernel may map at another address too (swap I/O) */
static inline bool
um_hf_cf_pa(uint64_t pa)
{
	unsigned c = __atomic_load_n(&um_hf_cf, __ATOMIC_ACQUIRE);

	return c != 0 && pa - um_hf_r[c - 1].pa < um_hf_r[c - 1].size;
}
/* where the kernel may write the page at window address pa (um_hf_is_pa) */
static inline uint64_t
um_hf_kv(uint64_t pa)
{
	uint64_t va = 0;

	for (unsigned i = 0; i < UM_HF_N; i++) {
		uint64_t s = __atomic_load_n(&um_hf_r[i].size, __ATOMIC_ACQUIRE);
		if (pa - um_hf_r[i].pa < s) {
			va = um_hf_r[i].base + (pa - um_hf_r[i].pa);
			break;
		}
	}
	return va - um_hf_ro < um_hf_ro_size ? um_hf_ro_alias + (va - um_hf_ro) : va;
}
uint64_t um_pmap_hf_switch(uint64_t va, uint64_t pa);   /* um_pmap.c: page number of a mapped page; returns the old pa, 0 = none */
/* once per range, before its first page is populated; only the first may have read-only or moved pages */
bool um_hf_start(uint64_t base, uint64_t size, uint64_t ro, uint64_t ro_size, uint64_t moved);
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
/* pages in, pages out, frames emptied, calls for that, host short of memory at a fill (um_pmap.c um_hf_fill), waits */
extern uint64_t um_hf_st[6];
void um_hf_bad(const char *what, uint64_t va, uint64_t pa) __attribute__((noreturn, cold));
__END_DECLS
#endif
