/*
 * xnu-um arm64: which addresses belong to user programs, and the table of an address space over them. The only place
 * that says so: the map operations, the calls made in a guest process, the reserved Linux range, the fault handler and
 * the system call filter of a64inproc.c all use it, and skas_arm64.c.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Two parts, below and above what the kernel and this host occupy. Under 4 GiB every arm64 program has its zero page.
 * The top is all of the 47 bits; XNU itself ends a little lower (MACH_VM_MAX_ADDRESS, 0x7ffffe000000). Linux places its
 * own mappings (stack, vdso, libraries, mmap without an address) at the end of 48 bits, above the top.
 */
#ifndef UM_A64UVA_H
#define UM_A64UVA_H
#include <stdint.h>
#include <stdlib.h>
#include <sys/uio.h>
#include <unistd.h>
#include "um/hostops.h"
#include "inproc.h"

#define UVA_LO   (4ull << 30)
#define UVA_TOP  (1ull << 47)
static const struct { uint64_t lo, hi; } uva_part[2] = { { UVA_LO, UM_KWIN_BASE }, { IP_END, UVA_TOP } };
_Static_assert(UVA_LO < UM_KWIN_BASE && UM_KWIN_END <= IP_END && IP_END < UVA_TOP, "user parts");

/* [va, va + size) lies in one of the parts as a whole */
static inline int uva_ok(uint64_t va, uint64_t size)
{
	for (int i = 0; i < 2; i++)
		if (va >= uva_part[i].lo && va < uva_part[i].hi)
			return size && size <= uva_part[i].hi - va;
	return 0;
}

/* the table: one entry per 16 KiB page; leaves of 2,048 entries (32 MiB), 256 leaves (8 GiB), 16,384 of those. The
   first level is one block of 128 KiB, large enough for the heap of guest processes (ipsync.c) to back only the pages
   that are used */
#define GSHIFT 14                       /* Darwin's page */
#define GSIZE (1ull << GSHIFT)
#define UVA_LEAF 2048u
#define UVA_MID 256u
#define UVA_1ST 16384u
#define UVA_MSHIFT (GSHIFT + 11 + 8)
_Static_assert(UVA_TOP == (uint64_t)UVA_1ST << UVA_MSHIFT && UVA_MID * UVA_LEAF == 1u << (UVA_MSHIFT - GSHIFT),
    "the table covers every user address");
typedef void ***uva_tab;
static inline uva_tab uva_tab_new(void) { return calloc(UVA_1ST, sizeof(void **)); }
/* the entry (es bytes) of va; NULL: it does not exist, or with make: no memory */
static inline void *uva_ent(uva_tab t, uint64_t va, size_t es, int make)
{
	if (va >= UVA_TOP)
		return NULL;
	void ***m = &t[va >> UVA_MSHIFT];
	if (!*m && (!make || !(*m = calloc(UVA_MID, sizeof(void *)))))
		return NULL;
	void **l = &(*m)[(va >> (GSHIFT + 11)) % UVA_MID];
	if (!*l && (!make || !(*l = calloc(UVA_LEAF, es))))
		return NULL;
	return (char *)*l + (va >> GSHIFT) % UVA_LEAF * es;
}
/* va has no entry: the next address that can have one */
static inline uint64_t uva_skip(uva_tab t, uint64_t va)
{
	return (va | ((1ull << (va < UVA_TOP && t[va >> UVA_MSHIFT] ? GSHIFT + 11 : UVA_MSHIFT)) - 1)) + 1;
}
static inline void uva_tab_free(uva_tab t)
{
	for (unsigned i = 0; t && i < UVA_1ST; i++) {
		for (unsigned k = 0; t[i] && k < UVA_MID; k++)
			free(t[i][k]);
		free(t[i]);
	}
	free(t);
}
/* The number in the brk at pc: Linux's signal does not say it. Read with a system call, because another thread of the
   program may take the page away; 0 then. */
static inline uint32_t a64_brk_number(uint64_t pc)
{
	uint32_t insn = 0;
	struct iovec l = { &insn, 4 }, r = { (void *)(uintptr_t)pc, 4 };
	return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == 4 ? insn >> 5 & 0xffff : 0;
}
#endif
