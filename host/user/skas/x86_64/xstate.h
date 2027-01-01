/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * xstate.h - the vector state of a traced thread, for machines whose state is larger than a struct um_uregs holds.
 *
 * Linux takes a state back (PTRACE_SETREGSET) only in its full size. That size has the tile data of AMX in it (11008
 * bytes), whether or not the process may use tiles. um_uregs has room for 4096. The guest is not shown AMX, and a Linux
 * process has no tile data before it asks for them, so that part is always in its initial state: it is left out when a
 * state is read and filled with zeros when one is set. The layout of what stays is the same.
 *
 * Copyright (c) 2026 xnu-um contributors.
 */
#ifndef UM_XSTATE_H
#define UM_XSTATE_H
#include <cpuid.h>
#include <elf.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/uio.h>

#define XS_ROOM 4096u                   /* UM_XSAVE_MAX */
#define XS_FULL_MAX 16384u
#define XS_TILES (3ull << 17)           /* XTILECFG, XTILEDATA */

/* how many bytes of a state of full bytes are used: all, or those below the tiles. CPUID is asked once: in a virtual
   machine each one is an exit, and this runs at every stop of a traced thread */
static inline uint32_t um_xs_used(uint32_t full)
{
	static uint32_t known;
	uint32_t a, b, c, d, end = __atomic_load_n(&known, __ATOMIC_RELAXED);

	if (full <= XS_ROOM)
		return full;
	if (end != 0)
		return end;
	end = 576;
	__cpuid_count(0xd, 0, a, b, c, d);
	const uint64_t on = ((uint64_t)d << 32 | a) & ~XS_TILES;
	for (uint32_t i = 2; i < 63; i++) {
		if (!(on >> i & 1))
			continue;
		__cpuid_count(0xd, i, a, b, c, d);
		if (b + a > end && b + a <= XS_ROOM)
			end = b + a;
	}
	__atomic_store_n(&known, end, __ATOMIC_RELAXED);
	return end;
}

/* the state of the stopped thread tid to x (XS_ROOM bytes). *full: what Linux wants back. Bytes used, or -errno */
static inline int um_xs_get(pid_t tid, uint8_t *x, uint32_t *full)
{
	uint8_t w[XS_FULL_MAX] __attribute__((aligned(64)));
	struct iovec v = { w, sizeof(w) };

	if (ptrace(PTRACE_GETREGSET, tid, NT_X86_XSTATE, &v) < 0)
		return -errno;
	const uint32_t n = um_xs_used((uint32_t)v.iov_len);
	memcpy(x, w, v.iov_len < XS_ROOM ? v.iov_len : XS_ROOM);      /* past n: zeros */
	*full = (uint32_t)v.iov_len;
	return (int)n;
}

/* the first n bytes of x, and the initial state for the rest up to full. 0 or -errno */
static inline int um_xs_set(pid_t tid, const uint8_t *x, uint32_t n, uint32_t full)
{
	uint8_t w[XS_FULL_MAX] __attribute__((aligned(64)));
	struct iovec v = { (void *)(uintptr_t)x, n };

	if (full > n && full <= sizeof(w)) {
		uint64_t bv;
		memcpy(w, x, n);
		memset(w + n, 0, full - n);
		memcpy(&bv, w + 512, 8);
		bv &= ~XS_TILES;
		memcpy(w + 512, &bv, 8);
		v = (struct iovec){ w, full };
	}
	return ptrace(PTRACE_SETREGSET, tid, NT_X86_XSTATE, &v) < 0 ? -errno : 0;
}
#endif
