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
/* the window: trampolines of ring tasks, patched pages (all tasks), the same trampolines with the in-process entry */
#define RWL_IPTR  (4096ull * (RWL_TPG + RWL_PAGES))
#define RWL_WIN   (RWL_IPTR + 4096ull * RWL_TPG)
#define RWL_PA    (1ull << 46)
_Static_assert(RWL_PAGES <= 16, "skas_as.rw_pg");
static struct {
	int on;                          /* either kind of task below */
	int ring, ip;                    /* ring tasks (XNU_UM_SYSRW=1 XNU_UM_SYSRW_LIB=1), in-process tasks (XNU_UM_INPROC_SYSRW=1) */
	int fd, mfd;                     /* the file; what the tasks' mappings are made from (in-process: opened read-only) */
	uint8_t *mem;
	pthread_mutex_t lk;
	_Atomic uint64_t base;           /* VA of the library's first page in this boot; 0 = not seen yet */
	uint32_t have, tries;            /* pages built; pages looked at before base was known */
	_Atomic int kok;                 /* 0 no run seen, 1 the kernel has UM_UREGS_FPOK, -1 it has not: nothing is patched */
	uint32_t first[RWL_PAGES + 1];   /* first site of each page */
	_Atomic uint64_t tasks, maps, plain, reverts, off_copy, off_write, off_tramp, off_ask, off_step;
} RL = { .lk = PTHREAD_MUTEX_INITIALIZER, .fd = -1, .mfd = -1 };
/* in-process: every guest process runs this code, so the copy the host reads is in its (shared) bss, not in a private mapping */
static uint8_t rwl_buf[RWL_WIN] __attribute__((aligned(4096)));
extern const char um_ip_tramp[], um_ip_tramp_pk[];
extern uint32_t um_ip_upkru, um_ip_rw;
static inline int rwl_pa(uint64_t pa) { return RL.on && pa - RWL_PA < RWL_WIN; }
#endif
