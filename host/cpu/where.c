/*
 * xnu-um: what the host threads that have a CPU slot do, for the kernel's record of long waits (um_stall).
 *
 * A thread can have a slot and make no progress: in a system call that waits for a lock of Linux, in a page fault, in
 * a spin for a lock whose owner has no CPU, or ready to run while Linux runs others. XNU sees all of these as "runs".
 * For each slot asked for, the host tells its Linux thread's state, how long it ran and how long it was ready without
 * a CPU between two looks, the map call it is in and since when, and its call chain. The chain comes from the thread
 * itself: the signal that also ends a run of user code (SIGURG) finds the question and answers it from its handler.
 * A thread that Linux does not let run, or that waits in a system call which cannot be interrupted, does not answer
 * before that is over.
 *
 * Nothing is recorded before the first question, so a VM without um_stall pays one load for each slot taken and each
 * map call. All data is static and shared by the guest processes.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <um/hostops_b.h>
#include "runtime_int.h"
#include "iplk.h"
#include "where.h"

#define NSLOT 64u

extern const char __ehdr_start[];          /* linker: where this program is loaded */

int um_where_on;
static struct where {
	_Atomic uint64_t who;                    /* process << 32 | thread */
	_Atomic int call;                        /* kind + 1, 0: none */
	_Atomic uint64_t call_at;
	_Atomic uint32_t ask, ans;               /* questions, the last one answered */
	uint64_t asked;                          /* whom */
	_Atomic uint64_t lo, hi, ask_at, ans_at; /* the kernel stack of the thread asked */
	_Atomic uint32_t n;
	_Atomic uint64_t pc[UM_WHERE_PC];
} g_w[NSLOT];

void um_where_claim(uint32_t s)
{
	const uint64_t id = (uint64_t)(uint32_t)getpid() << 32 | (uint32_t)syscall(SYS_gettid);
	if (s >= NSLOT)
		return;
	struct where *w = &g_w[s];
	if (atomic_load_explicit(&w->who, memory_order_relaxed) != id)
		atomic_store_explicit(&w->who, id, memory_order_relaxed);
	/* a signal that found its thread in user code, or without the slot, is used up and answers nothing: that
	   question is over */
	const uint32_t q = atomic_load(&w->ask);
	if (q != atomic_load_explicit(&w->ans, memory_order_relaxed)) {
		atomic_store_explicit(&w->n, 0, memory_order_relaxed);
		atomic_store_explicit(&w->ans, q, memory_order_release);
	}
}

int um_where_call(int kind)
{
	const uint32_t s = um_cpu_self();
	if (s >= NSLOT)
		return -1;
	atomic_store_explicit(&g_w[s].call_at, um_now_ns(), memory_order_relaxed);
	return atomic_exchange_explicit(&g_w[s].call, kind + 1, memory_order_relaxed) - 1;
}

/* Only frames on the two stacks of this thread are read: the kernel's, and the one host calls run on, whose first frame
   leads back to the kernel's (hstack.c) */
void um_where_sig(const void *ucv)
{
	const uint32_t s = um_cpu_self();
	struct where *w;
	uint32_t q, n = 0;
	if (s >= NSLOT || (q = atomic_load(&(w = &g_w[s])->ask)) == atomic_load(&w->ans))
		return;
	const mcontext_t *m = &((const ucontext_t *)ucv)->uc_mcontext;
#ifdef __x86_64__
	uint64_t pc = (uint64_t)m->gregs[REG_RIP], fp = (uint64_t)m->gregs[REG_RBP], sp = (uint64_t)m->gregs[REG_RSP];
#else
	uint64_t pc = m->pc, fp = m->regs[29];
#endif
	const uint64_t lo = atomic_load(&w->lo), hi = atomic_load(&w->hi);
	uint64_t hlo, htop;
	um_hstack_bounds(&hlo, &htop);
#ifdef __x86_64__
	/* In a system call, which starts again at the instruction or has ended after it: syscall() has no frame of its
	   own, and its caller is only at the top of the stack */
	const uint8_t *c = (const uint8_t *)(uintptr_t)pc;
	if (((c[-2] == 0x0f && c[-1] == 0x05) || (c[0] == 0x0f && c[1] == 0x05)) && !(sp & 7) &&
	    ((sp >= hlo && sp + 8 <= htop) || (sp >= lo && sp + 8 <= hi))) {
		atomic_store_explicit(&w->pc[n++], pc, memory_order_relaxed);
		pc = *(const uint64_t *)(uintptr_t)sp;
	}
#endif
#ifdef __aarch64__
	/* The same here: the caller is only in the link register */
	const uint32_t *c = (const uint32_t *)(uintptr_t)pc;
	if (c[-1] == 0xd4000001 || c[0] == 0xd4000001) {
		atomic_store_explicit(&w->pc[n++], pc, memory_order_relaxed);
		pc = m->regs[30];
	}
#endif
	while (n < UM_WHERE_PC) {
		atomic_store_explicit(&w->pc[n++], pc, memory_order_relaxed);
		if ((fp & 7) || !((fp >= hlo && fp + 16 <= htop) || (fp >= lo && fp + 16 <= hi)))
			break;
		const uint64_t *f = (const uint64_t *)(uintptr_t)fp;
		const int host = fp >= hlo && fp < htop;
		if (f[0] <= fp && !(host && f[0] >= lo && f[0] < hi))
			break;
		pc = f[1];
		fp = f[0];
	}
	atomic_store_explicit(&w->n, n, memory_order_relaxed);
	atomic_store_explicit(&w->ans_at, um_now_ns(), memory_order_relaxed);
	atomic_store_explicit(&w->ans, q, memory_order_release);
}

static void where_signal(int sig, siginfo_t *si, void *uc)
{
	const int e = errno;
	(void)sig;
	(void)si;
	um_where_sig(uc);
	errno = e;
}

int um_where_init(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = where_signal;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	return sigaction(SIGURG, &sa, NULL);
}

static int where_read(uint64_t who, const char *what, char *b, size_t z)
{
	char n[64];
	snprintf(n, sizeof(n), "/proc/%u/task/%u/%s", (unsigned)(who >> 32), (unsigned)(uint32_t)who, what);
	const int fd = open(n, O_RDONLY | O_CLOEXEC);
	const ssize_t r = fd >= 0 ? read(fd, b, z - 1) : -1;
	if (fd >= 0)
		close(fd);
	b[r > 0 ? r : 0] = 0;
	return r > 0;
}

/* CPU time, time ready without a CPU, page faults so far; state and CPU now. Unknown: 0 and '?' */
static void where_look(uint64_t who, struct um_slot_where *w, uint64_t v[3])
{
	char b[512], *e;
	v[0] = v[1] = v[2] = 0;
	w->state = '?';
	w->cpu = -1;
	if (where_read(who, "schedstat", b, sizeof(b))) {
		v[0] = strtoull(b, &e, 10);
		v[1] = strtoull(e, NULL, 10);
	}
	if (!where_read(who, "stat", b, sizeof(b)) || !(e = strrchr(b, ')')) || e[1] != ' ')
		return;
	w->state = (uint8_t)e[2];
	e += 2;
	/* proc(5): field 3 is the state, 10 minflt, 12 majflt, 39 processor */
	for (int i = 3; i <= 39 && e; i++, e = (e = strchr(e, ' ')) ? e + 1 : NULL) {
		if (i == 10 || i == 12)
			v[2] += strtoull(e, NULL, 10);
		else if (i == 39)
			w->cpu = (int32_t)strtol(e, NULL, 10);
	}
}

int64_t UM_HCALL um_where(struct um_slot_where *v, uint32_t n, uint32_t ask)
{
	static const char *const nm[LK_N] = { "map kernel memory", "move kernel memory", "protect kernel memory",
		"unmap kernel memory", "map user memory", "protect user memory", "unmap user memory",
		"change user memory", "trim: move", "trim: unmap", "trim: drop", "trim: map", "read page tables",
		"read the map list", "clone a process", "track writes", "give memory back", "end a process" };
	uint64_t t[3];
	um_where_on = 1;
	for (uint32_t i = 0; i < n; i++) {
		struct um_slot_where *w = &v[i];
		if (w->slot >= NSLOT)
			return -EINVAL;
		struct where *g = &g_w[w->slot];
		const uint64_t who = atomic_load(&g->who), now = um_now_ns();
		if (ask) {
			w->who = who;
			w->look_ns = now;
			where_look(who, w, t);
			w->run_ns = t[0];
			w->ready_ns = t[1];
			w->faults = t[2];
			if (!who || (atomic_load(&g->ask) != atomic_load(&g->ans) && g->asked == who))
				continue;        /* not known yet; or an earlier question to the same thread is open */
			g->asked = who;
			atomic_store(&g->lo, w->lo);
			atomic_store(&g->hi, w->hi);
			atomic_store(&g->ask_at, now);
			atomic_fetch_add(&g->ask, 1);
			(void)syscall(SYS_tgkill, (int)(who >> 32), (int)(uint32_t)who, SIGURG);
			continue;
		}
		w->n = 0;
		w->call[0] = 0;
		w->ask_ns = 0;
		w->host = (uint64_t)(uintptr_t)__ehdr_start;
		if (who != w->who || !who) {
			w->who = 0;                      /* another thread has the slot by now */
			continue;
		}
		where_look(who, w, t);
		w->look_ns = now - w->look_ns;
		w->run_ns = t[0] - w->run_ns;
		w->ready_ns = t[1] - w->ready_ns;
		w->faults = t[2] - w->faults;
		const int c = atomic_load(&g->call);
		if (c > 0 && c <= LK_N) {
			const uint64_t at = atomic_load(&g->call_at);
			snprintf(w->call, sizeof(w->call), "%s", nm[c - 1]);
			w->call_ns = now > at ? now - at : 0;
		}
		const uint64_t at = atomic_load(&g->ask_at);
		if (atomic_load_explicit(&g->ans, memory_order_acquire) != atomic_load(&g->ask)) {
			w->ask_ns = now > at ? now - at : 0;
			continue;
		}
		const uint64_t an = atomic_load(&g->ans_at);
		w->ask_ns = an > at ? an - at : 0;
		w->n = atomic_load(&g->n);
		for (uint32_t k = 0; k < w->n && k < UM_WHERE_PC; k++)
			w->pc[k] = atomic_load(&g->pc[k]);
	}
	return 0;
}
