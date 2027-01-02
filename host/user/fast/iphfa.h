/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Page tables of the heap file filled ahead (user/fast/inproc.c, XNU_UM_INPROC_HFAHEAD=1; needs the chunk map of
 * iphfc.h, XNU_UM_INPROC_HFCHUNK=1).
 *
 * Every process maps the heap file whole, and a fork does not copy the page tables of a shared mapping: each new
 * process takes one Linux fault for each page of the kernel heap that it touches. Most of these pages are the same in
 * every process. So the host looks at the page map of a process that ends (at most one every so often) and counts, per
 * chunk, in how many of these processes at least one page of it was mapped. A chunk that nearly every such process had
 * is "common"; a new process gets all pages in use of the common chunks mapped at once, with one call per run. A page
 * mapped ahead looks used in the page map, so only processes that got nothing ahead count (the caller keeps some).
 *
 * No lock is taken: a process may be ended at any moment, also here. A page is asked for when its bit in the chunk's
 * map is set, and it may be punched meanwhile. So the caller must have the hole guard of the heap file registered (a
 * userfaultfd in SIGBUS mode): there a hole gives EFAULT and no page, the rest of that run is left out, and the file
 * does not grow. A page punched after it was mapped goes from every process as usual. A common chunk that a process
 * does not use costs that process one page table page at most; a chunk in nearly every process has that page anyway.
 *
 * Per chunk one word: the low 16 bits count the samples that had the chunk, bit 31 says "common". Common from 7 in 8
 * samples on, no longer below 3 in 4 (so it does not go on and off), and only after UM_HFA_MIN samples. At UM_HFA_MAX
 * samples all counts are halved, so what is no longer used fades. A chunk with no page in use counts 0. One caller
 * samples at a time (the caller makes sure); the words are read by all. No malloc, no stdio. Also used by
 * tests/test_iphfa.c. */
#ifndef UM_IPHFA_H
#define UM_IPHFA_H
#include <errno.h>
#include "iphfc.h"

#define UM_HFA_MIN    16u
#define UM_HFA_MAX    64u
#define UM_HFA_COMMON (1u << 31)
#define UM_HFA_SEEN   0xffffu

/* one chunk's words of a process's /proc/PID/pagemap: was any page mapped? */
static inline int um_hfa_touched(const uint64_t *pm)
{
	uint64_t any = 0;
	for (unsigned i = 0; i < UM_HFC_NPG; i++)
		any |= pm[i];
	return (int)(any >> 63);
}

/* one more sample: touched(ctx, i) says whether the process had chunk i (it is asked only for chunks in use). Returns
   the number of common chunks after it */
static inline uint64_t um_hfa_sample(_Atomic uint32_t *word, _Atomic uint32_t *samples, struct um_hfc_chunk *ch,
                                     uint64_t n, int (*touched)(void *ctx, uint64_t i), void *ctx)
{
	uint32_t s = atomic_load_explicit(samples, memory_order_relaxed) + 1;
	const int halve = s >= UM_HFA_MAX;
	uint64_t common = 0;
	for (uint64_t i = 0; i < n; i++) {
		const int live = (atomic_load_explicit(&ch[i].w, memory_order_relaxed) & UM_HFC_CNT) != 0;
		const uint32_t v = atomic_load_explicit(&word[i], memory_order_relaxed);
		uint32_t seen = live ? (v & UM_HFA_SEEN) + (uint32_t)(touched(ctx, i) != 0) : 0, on = live ? v & UM_HFA_COMMON : 0;
		if (halve)
			seen = (seen + 1) / 2;
		const uint32_t s2 = halve ? s / 2 : s;
		if (s2 >= UM_HFA_MIN)
			on = (on ? seen * 4 >= s2 * 3 : seen * 8 >= s2 * 7) ? UM_HFA_COMMON : 0;
		if ((seen | on) != v)
			atomic_store_explicit(&word[i], seen | on, memory_order_relaxed);
		common += on != 0;
	}
	atomic_store_explicit(samples, halve ? s / 2 : s, memory_order_relaxed);
	return common;
}

/* maps ahead the pages in use of the common chunks: map(ctx, off, size) for each run of set bits, with no lock; it
   returns 0 or an errno. EFAULT (a hole: punched meanwhile) leaves out the rest of that run; any other errno ends the
   walk and is returned. *pages: how many were given to map in runs that worked, *holes: runs that met a hole */
static inline int um_hfa_fill(const _Atomic uint32_t *word, const struct um_hfc_chunk *ch, uint64_t n,
                              int (*map)(void *ctx, uint64_t off, uint64_t size), void *ctx, uint64_t *pages,
                              uint64_t *holes)
{
	int e = 0;
	for (uint64_t i = 0; i < n && !e; i++) {
		if (!(atomic_load_explicit(&word[i], memory_order_relaxed) & UM_HFA_COMMON))
			continue;
		uint64_t m[UM_HFC_NPG / 64];
		for (unsigned k = 0; k < UM_HFC_NPG / 64; k++)
			m[k] = atomic_load_explicit(&ch[i].map[k], memory_order_relaxed);
		for (unsigned a = 0; a < UM_HFC_NPG && !e;) {
			if (!(m[a / 64] >> (a % 64) & 1)) {
				a++;
				continue;
			}
			unsigned b = a + 1;
			while (b < UM_HFC_NPG && (m[b / 64] >> (b % 64) & 1))
				b++;
			e = map(ctx, i * UM_HFC_SIZE + a * UM_HFC_PG, (uint64_t)(b - a) * UM_HFC_PG);
			if (!e)
				*pages += b - a;
			else if (e == EFAULT)
				e = 0, ++*holes;
			a = b;
		}
	}
	return e;
}
#endif
