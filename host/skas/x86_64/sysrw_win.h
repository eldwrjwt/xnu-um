/*
 * B5 stage 3, part 1: the window of patched library pages (included before the as_batch encoders). A memfd of the host:
 * the trampolines, then one patched copy per libsystem_kernel page with call sites, for the whole VM. The stub opens it
 * read-only like a DAX file, so no mapping of it can ever become writable. The window's "pa" exists only between
 * sysrw_liblink.h and the encoders: XNU never sees it, and never sees a patched byte.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_SYSRW_WIN_H
#define UM_SYSRW_WIN_H
#include "sysrw_lib.h"
#define RWL_TRAMP 0x7ff7fffe0000ull      /* the trampolines' VA: just below the shared region, 5-byte jumps reach it */
#define RWL_TPG   ((32u * (RWL_N + 1) + 4095) / 4096)
#define RWL_WIN   (4096ull * (RWL_TPG + RWL_PAGES))
#define RWL_PA    (1ull << 46)
_Static_assert(RWL_PAGES <= 16, "skas_as.rw_pg");
static struct {
	int on;                          /* XNU_UM_SYSRW=1 XNU_UM_SYSRW_LIB=1 */
	int fd;
	uint8_t *mem;
	pthread_mutex_t lk;
	_Atomic uint64_t base;           /* VA of the library's first page in this boot; 0 = not seen yet */
	uint32_t have, tries;            /* pages built; pages looked at before base was known */
	_Atomic int kok;                 /* 0 no run seen, 1 the kernel has UM_UREGS_FPOK, -1 it has not: nothing is patched */
	uint32_t first[RWL_PAGES + 1];   /* first site of each page */
	_Atomic uint64_t tasks, maps, plain, reverts, off_copy, off_write, off_tramp, off_ask, off_step;
} RL = { .lk = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };
static inline int rwl_pa(uint64_t pa) { return RL.on && pa - RWL_PA < RWL_WIN; }
#endif
