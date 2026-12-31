/*
 * xnu-um host stacks for hostops (BOOTLOG B17).
 *
 * Problem: the kernel calls hostops on whatever stack the calling kernel thread is on, and XNU kernel
 * stacks are 16 KiB. Host code (glibc, hostfs getdents buffers, SKAS register images) does not budget
 * for that and overflowed it (hostfs readdir: SIGSEGV just below the kernel stack).
 *
 * Fix: every entry of the kernel-facing table (g_kops in main.c) except irq_poll is replaced by a
 * thunk (x86_64/hstack.S, arm64/hstack.S). The thunk switches to the calling vCPU thread's host stack
 * (UM_HSTACK_SIZE, default 256 KiB, PROT_NONE guard page below it), calls the real function, and
 * switches back. Host code calling another hostop through the table while already on the host stack
 * (um_hst_depth != 0) runs directly on it.
 *
 * Why one host stack per vCPU thread is enough (and why irq_poll is excluded):
 *  - Kernel code never runs on a host stack. The only hostop that calls back into the kernel on the
 *    caller's thread is irq_poll (-> irq_entry, which may context-switch kernel threads and resume
 *    them later on another vCPU). irq_poll therefore keeps running on the caller's kernel stack; its
 *    host frames are small (drain loop only). cpu_start runs the kernel entry on a new host thread.
 *  - IRQ and kfault upcalls from signals only happen when the interrupted pc is kernel text
 *    (um_addr_is_host_text() rejects host text, including these thunks), so they never nest inside a
 *    hostop that is using the host stack: an IRQ that hits a hostop stays pending (1 ms retry), and
 *    they keep running on the interrupted kernel stack exactly as before.
 *  - So while a hostop is in progress on vCPU n, the kernel thread that called it cannot be switched
 *    out or migrate: blocking hostops (cpu_idle, uthread_run, futex waits inside SKAS) block the vCPU
 *    host thread itself and hold its host stack until they return. When they return the thunk is back
 *    on the kernel stack with depth 0, and the kernel may then switch/migrate freely. The host stack is
 *    per host thread (__thread), never shared between vCPUs.
 *  - Threads without a host stack (none today; um_hst_top == 0) call the real function directly.
 *
 * XNU_UM_HSTACK=0 disables the thunks (debug); XNU_UM_HSTACK_KB=N sets the size (>= 64).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE   /* MAP_ANONYMOUS / MAP_NORESERVE under -std=c11 with older glibc (2.34, gpu's aarch64 report) */
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "runtime_int.h"

#define UM_HST_SLOTS 128 /* must match hstack.S (.rept); 73 used after P-G1, 80 after P-D1; headroom so appended ops need no bump */

__thread uint64_t um_hst_top;   /* 16-byte aligned top of this thread's host stack, 0 = none */
__thread uint32_t um_hst_depth; /* hostops in progress on the host stack */
static __thread uint64_t t_hst_lo, t_hst_guard, t_hst_end;
/* the ktrap register file (cpu.c um_ktrap_dispatch): its own pages above the host stack, untouched until a trap comes,
   so a thread that never traps pays no memory for it (thread-local storage would: fast mode clears every guest
   thread's whole TLS block). XNU_UM_HSTACK=0 still gets the area (stack size 0). */
__thread struct um_uregs *um_ktrap_regs;
#define KTR_SIZE ((sizeof(struct um_uregs) + 4095) & ~4095ull)
uint64_t um_hst_real[UM_HST_SLOTS];
extern const char um_hst_thunk0[]; /* thunk i = um_hst_thunk0 + 16 * i */

static uint64_t g_hst_size = 256u << 10;
static int g_hst_on = 1;

/* P-D1: the last UM_HST_D_SLOTS thunks serve the shape D ops at UM_HOSTOPS_D_OFF (um_hstack_wrap_d) */
#define UM_HST_D_SLOTS (sizeof(struct um_hostops_d_ops) / 8)
_Static_assert((sizeof(struct um_hostops) - offsetof(struct um_hostops, console_write)) / 8 <= UM_HST_SLOTS - UM_HST_D_SLOTS,
               "hstack: too many hostops slots");

void um_hstack_thread_init(void)
{
	if (um_ktrap_regs)
		return;
	long pg = sysconf(_SC_PAGESIZE);
	uint64_t guard = (uint64_t)pg, size = g_hst_on ? (g_hst_size + guard - 1) & ~(guard - 1) : 0;
	const uint64_t rs = (KTR_SIZE + guard - 1) & ~(guard - 1);   /* the trap register file, above the stack */
	uint8_t *p = mmap(NULL, size + guard + rs, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED || mprotect(p + guard, size + rs, PROT_READ | PROT_WRITE))
		um_host_abort("cannot allocate the hostops host stack");
	t_hst_guard = (uint64_t)(uintptr_t)p;
	t_hst_lo = (uint64_t)(uintptr_t)p + guard;
	t_hst_end = t_hst_lo + size + rs;
	um_ktrap_regs = (struct um_uregs *)(uintptr_t)(t_hst_lo + size);
	um_hst_top = g_hst_on ? (t_hst_lo + size) & ~15ull : 0;
}

/* inproc: a thread that brings its own host stack (t_hst_end stays 0: fini leaves it alone). Its top pages become
   the trap register file (whole pages, so that the area shares no page with the stack) */
void um_hstack_thread_set(uint64_t lo, uint64_t top)
{
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE), rs = (KTR_SIZE + pg - 1) & ~(pg - 1);
	top = (top - rs) & ~(pg - 1);
	um_ktrap_regs = (struct um_uregs *)(uintptr_t)top;
	t_hst_guard = t_hst_lo = lo;
	um_hst_top = g_hst_on ? top : 0;
}

/* the calling thread's host stack [lo, top), 0 / 0 if none (shape B half memory accounting) */
void um_hstack_bounds(uint64_t *lo, uint64_t *top)
{
	*lo = um_hst_top ? t_hst_lo : 0;   /* XNU_UM_HSTACK=0: only the trap register file is mapped, no stack */
	*top = um_hst_top;
}

/* a host thread that ran kernel code and is about to exit (B1 kernel halves): give its host stack back */
void um_hstack_thread_fini(void)
{
	if (!t_hst_end || um_hst_depth)
		return;
	munmap((void *)(uintptr_t)t_hst_guard, (size_t)(t_hst_end - t_hst_guard));
	um_hst_top = 0;
	um_ktrap_regs = NULL;
	t_hst_lo = t_hst_guard = t_hst_end = 0;
}

int um_hstack_describe(uint64_t addr, char *buf, size_t len)
{
	if (!um_hst_top)
		return 0;
	if (addr >= t_hst_guard && addr < t_hst_lo)
		return snprintf(buf, len, "hostops host stack overflow (guard page; stack [%#llx, %#llx), depth %u)",
		                (unsigned long long)t_hst_lo, (unsigned long long)um_hst_top, um_hst_depth), 1;
	return 0;
}

void um_hstack_wrap(struct um_hostops *k)
{
	const char *e = getenv("XNU_UM_HSTACK");
	if (e && !strcmp(e, "0")) {
		g_hst_on = 0;
		um_log("hostops host-stack thunks disabled (XNU_UM_HSTACK=0)");
		return;
	}
	e = getenv("XNU_UM_HSTACK_KB");
	if (e && atol(e) >= 64)
		g_hst_size = (uint64_t)atol(e) << 10;
	uint64_t *f = (uint64_t *)(void *)&k->console_write;
	uint64_t *irq_poll = (uint64_t *)(void *)&k->irq_poll;
	unsigned n = (unsigned)((sizeof(struct um_hostops) - offsetof(struct um_hostops, console_write)) / 8);
	for (unsigned i = 0; i < n; i++) {
		if (!f[i] || &f[i] == irq_poll)
			continue;
		um_hst_real[i] = f[i];
		f[i] = (uint64_t)(uintptr_t)(um_hst_thunk0 + 16 * i);
	}
	/* the calling thread (main) may run kernel code later only via vCPU threads, which allocate their own */
}

/* P-D1: same for the shape D ops (call after um_hstack_wrap; no-op when the thunks are off) */
void um_hstack_wrap_d(struct um_hostops_d_ops *d)
{
	if (!g_hst_on)
		return;
	uint64_t *f = (uint64_t *)(void *)d;
	for (unsigned i = 0, b = UM_HST_SLOTS - (unsigned)UM_HST_D_SLOTS; i < UM_HST_D_SLOTS; i++) {
		if (!f[i])
			continue;
		um_hst_real[b + i] = f[i];
		f[i] = (uint64_t)(uintptr_t)(um_hst_thunk0 + 16 * (b + i));
	}
}
