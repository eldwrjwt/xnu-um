/*
 * Isolation tests: what a hostile task can do to the SKAS engine, in ptrace and in ring mode.
 *   1. raw Linux syscalls: from its own code, and by jumping onto every stub syscall instruction (exit_group(42)
 *      must never run); futex at the ring gadgets with a foreign address or another op must trap
 *   2. a corrupted ring slot (bad ucontext / siginfo / fpstate pointers, bad XSAVE magic, a fpstate running past the
 *      slot), posted as a fake event: the task is killed, the engine keeps working
 *   3. forged rt_sigreturn frames: kick signal blocked (watchdog kills the task), altstack moved out of the ring
 *      (watchdog), 32-bit code segment (int $0x80 is still a trapped syscall)
 *   4. a thread scribbling random values over another thread's ring slot while that thread makes syscalls, with a
 *      second task running beside it: the host survives, the second task sees only correct events
 *   5. forged mailbox results (the result page is task-writable): as_map never returns an error the stub
 *      invented; uthread_create never adopts a tid that is not a thread of the task's own stub
 *   6. forged userfaultfd results (write tracking): the host never takes or closes a stub fd that is not the
 *      stub's userfaultfd, no stub that is still alive keeps a userfaultfd, and tracking stays on for other tasks
 * Usage: iso_test [ring] [spin=<ns>] [sspin=<ns>]   (XNU_UM_SKAS_RUN also selects the mode)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "um_skas.h"
#include "wp_async.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x110000000ull
#define STACK_VA  0x120000000ull   /* 16 pages */
#define E_EXIT    0x000
#define E_TABLE   0x080
#define E_SPIN    0x100
#define E_GETPID  0x140
#define E_INT80   0x180
#define E_SYSLOOP 0x1c0
#define E_SCRIB   0x200
#define E_FILL    0x280
/* ring slot header (host/user/skas/x86_64/stub_layout.h) */
#define RS_EV   0x00
#define RS_INFO 0x18
#define RS_UC   0x20
#define RS_TID  0x3c
#define RS_ALT  0x100
#define UC_FPSTATE 224   /* offset of uc_mcontext.fpstate in the kernel's struct ucontext */
#define REP_PAGE_OFF 0x3000  /* mailbox result page: stub_base + STUB_REP_OFF (stub RW) */
#define LOW_VA  0x10000000ull   /* text again below 4 GiB, for 32-bit code */

static struct um_hostops ops;
static uint8_t *physmap;
static int failures, ring, nm;  /* nm: N:M ring mode (XNU_UM_SKAS_NM=1) */
static struct um_skas_info SI;
static __thread uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint8_t *G2H(uint64_t pa) { return physmap + (pa - PHYS_BASE); }

/* guest layout: text 2 pages at pa 0, data 4 pages at pa 0x10000, stack 16 pages at pa 0x20000 */
#define TEXT_PA  (PHYS_BASE)
#define DATA_PA  (PHYS_BASE + 0x10000)
#define STACK_PA (PHYS_BASE + 0x20000)
static void *dva(uint64_t va) { return G2H(DATA_PA + (va - DATA_VA)); }
static void *sva(uint64_t va) { return G2H(STACK_PA + (va - STACK_VA)); }

static um_as_t mk_as(void)
{
	um_as_t as = 0;
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, TEXT_PA, 2 * PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, DATA_VA, DATA_PA, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, STACK_VA, STACK_PA, 16 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, LOW_VA, TEXT_PA, 2 * PG, UM_PROT_READ | UM_PROT_EXEC);
	if (r) {
		printf("FAIL address space setup: %ld\n", (long)r);
		failures++;
	}
	return as;
}

static void regs_at(struct um_uregs *r, uint64_t entry)
{
	memset(r, 0, sizeof(*r));
	r->rip = TEXT_VA + entry;
	r->rsp = STACK_VA + 8 * PG;
	r->rflags = 0x202;
}

static int pid_alive(pid_t p)
{
	char b[64];
	snprintf(b, sizeof(b), "/proc/%d/stat", p);
	FILE *f = fopen(b, "r");
	if (!f)
		return 0;
	char st = '?';
	if (fscanf(f, "%*d %*s %c", &st) != 1)
		st = '?';
	fclose(f);
	return st != 'Z' && st != 'X' && st != '?';
}

static int tid_of(pid_t pid, pid_t tid)
{
	char b[64];
	struct stat st;
	snprintf(b, sizeof(b), "/proc/%d/task/%d", pid, tid);
	return tid > 0 && stat(b, &st) == 0;
}

/* run until an event that is not INTERRUPT */
static int64_t run(um_uthread_t t, struct um_uregs *r, struct um_uevent *ev)
{
	for (;;) {
		memset(ev, 0, sizeof(*ev));
		int64_t rc = ops.uthread_run(t, r, ev);
		if (rc || ev->kind != UM_UEV_INTERRUPT)
			return rc;
	}
}

/* engine still fine: a fresh task makes a raw getpid, which comes back as a trapped syscall */
static int engine_ok(void)
{
	um_as_t as = mk_as();
	um_uthread_t t;
	if (ops.uthread_create(as, &t))
		return 0;
	struct um_uregs r;
	struct um_uevent ev;
	regs_at(&r, E_GETPID);
	r.rbx = DATA_VA + 0x800;
	int ok = run(t, &r, &ev) == 0 && ev.kind == UM_UEV_SYSCALL && r.rax == 39;
	ops.uthread_destroy(t);
	ops.as_destroy(as);
	return ok;
}

/* ---- kicker: uthread_kick every `period` us on a list of uthreads */
static struct { um_uthread_t t[4]; int n; _Atomic int stop; unsigned period; } KK;
static void *kicker(void *a)
{
	(void)a;
	while (!atomic_load(&KK.stop)) {
		for (int i = 0; i < KK.n; i++)
			ops.uthread_kick(KK.t[i]);
		usleep(KK.period);
	}
	return NULL;
}

/* 1. raw syscalls */
static void t_raw_syscalls(void)
{
	um_as_t as = mk_as();
	pid_t spid = um_skas_as_pid(as);
	um_uthread_t t;
	struct um_uregs r;
	struct um_uevent ev;
	CHECK(ops.uthread_create(as, &t) == 0, "[raw] uthread_create");
	regs_at(&r, E_EXIT);
	int64_t rc = run(t, &r, &ev);
	CHECK(rc == 0 && ev.kind == UM_UEV_SYSCALL && r.rax == 231 && r.rdi == 42 && pid_alive(spid),
	      "[raw] syscall exit_group(42) from task code -> trapped SYSCALL event (rax %lu), stub alive", (unsigned long)r.rax);
	const struct { const char *nm; uint64_t ip; int ringonly; } g[] = {
		{ "mm loop syscall", SI.gadget_mm_syscall, 0 },
		{ "ring futex-wake syscall", SI.gadget_ring_wake, 0 },
		{ "ring futex-wait syscall", SI.gadget_ring_wait, 0 },
		{ "ring rt_sigreturn syscall", SI.gadget_ring_sigret, 0 },
	};
	for (unsigned i = 0; i < sizeof(g) / sizeof(g[0]); i++) {
		regs_at(&r, 0);
		r.rip = g[i].ip;
		r.rax = 231;
		r.rdi = 42;
		rc = run(t, &r, &ev);
		CHECK(rc == 0 && ev.kind == UM_UEV_SYSCALL && ev.addr == g[i].ip && r.rax == 231 && pid_alive(spid),
		      "[raw] jump onto the %s insn with exit_group(42) -> trapped SYSCALL at the gadget, stub alive (kind %u)",
		      g[i].nm, ev.kind);
	}
	/* futex at the ring gadgets: only FUTEX_WAKE / FUTEX_WAIT on the task's own ring area are allowed */
	const struct { const char *nm; uint64_t ip, uaddr, op; } fx[] = {
		{ "wake gadget, uaddr in task data", SI.gadget_ring_wake, DATA_VA, 1 },
		{ "wake gadget, uaddr below the ring (result page)", SI.gadget_ring_wake, SI.stub_base + REP_PAGE_OFF, 1 },
		{ "wake gadget, uaddr past the ring", SI.gadget_ring_wake, SI.ring_base + 124ull * SI.ring_slot_size, 1 },
		{ "wake gadget, FUTEX_WAKE|PRIVATE in the ring", SI.gadget_ring_wake, SI.ring_base, 129 },
		{ "wake gadget, FUTEX_CMP_REQUEUE in the ring", SI.gadget_ring_wake, SI.ring_base, 4 },
		{ "wait gadget, FUTEX_LOCK_PI in the ring", SI.gadget_ring_wait, SI.ring_base, 6 },
		{ "wait gadget, uaddr in task data", SI.gadget_ring_wait, DATA_VA, 0 },
	};
	for (unsigned i = 0; ring && i < sizeof(fx) / sizeof(fx[0]); i++) {
		regs_at(&r, 0);
		r.rip = fx[i].ip;
		r.rax = 202;
		r.rdi = fx[i].uaddr;
		r.rsi = fx[i].op;
		r.rdx = 1;
		rc = run(t, &r, &ev);
		CHECK(rc == 0 && ev.kind == UM_UEV_SYSCALL && ev.addr == fx[i].ip && r.rax == 202,
		      "[raw] futex from the %s -> trapped (kind %u rax %lu)", fx[i].nm, ev.kind, (unsigned long)r.rax);
	}
	ops.uthread_destroy(t);
	ops.as_destroy(as);
}

/* 2. corrupted ring slot, posted as an event without a signal */
static void t_corrupt_slot(void)
{
	if (!ring)
		return;
	const uint64_t S = SI.ring_base;   /* slot 0: the first uthread of a fresh task */
	const struct { const char *nm; uint64_t kv[4][2]; } v[] = {
		{ "ucontext pointer outside the slot", { { RS_UC, 0x7fffdead0000ull }, { RS_INFO, S + 0x1800 } } },
		{ "ucontext pointer misaligned", { { RS_UC, S + RS_ALT + 4 }, { RS_INFO, S + 0x1800 } } },
		{ "ucontext pointer at the slot end", { { RS_UC, S + 0x2000 - 64 }, { RS_INFO, S + 0x1800 } } },
		{ "siginfo pointer outside the slot", { { RS_UC, S + RS_ALT }, { RS_INFO, 0x100000000ull } } },
		{ "fpstate pointer into host-like memory", { { RS_UC, S + RS_ALT }, { RS_INFO, S + 0x1800 }, { RS_ALT + UC_FPSTATE, 0x7f0000000000ull } } },
		{ "fpstate running past the slot", { { RS_UC, S + RS_ALT }, { RS_INFO, S + 0x1800 }, { RS_ALT + UC_FPSTATE, S + 0x2000 - 64 } } },
		{ "fpstate with a bad XSAVE magic", { { RS_UC, S + RS_ALT }, { RS_INFO, S + 0x1800 }, { RS_ALT + UC_FPSTATE, S + 0x400 }, { 0x400 + 464, 0 } } },
	};
	for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		um_as_t as = mk_as();
		pid_t spid = um_skas_as_pid(as);
		um_uthread_t t;
		struct um_uregs r;
		struct um_uevent ev;
		um_skas_get_info(&SI);
		uint64_t b0 = SI.ring_broken;
		int cr = ops.uthread_create(as, &t);
		uint32_t tidw = 0;
		struct iovec l = { &tidw, 4 }, rr = { (void *)(uintptr_t)(S + RS_TID), 4 };
		process_vm_readv(spid, &l, 1, &rr, 1, 0);
		uint64_t *tab = dva(DATA_VA);
		int k = 0;
		for (int j = 0; j < 4 && (v[i].kv[j][0] || v[i].kv[j][1]); j++) {
			tab[k++] = v[i].kv[j][0];
			tab[k++] = v[i].kv[j][1];
		}
		tab[k++] = (uint64_t)-1;
		regs_at(&r, E_TABLE);
		r.rdi = S;
		r.rsi = DATA_VA;
		int64_t rc = run(t, &r, &ev);
		um_skas_get_info(&SI);
		usleep(20000);
		/* N:M: the stub thread is made at the first run, so there is no tid to read before it */
		CHECK(cr == 0 && (nm || (pid_t)tidw == um_skas_uthread_tid(t)) && rc == 0 && ev.kind == UM_UEV_DEAD &&
		      SI.ring_broken == b0 + 1 && !pid_alive(spid),
		      "[slot] %s -> task killed (kind %u, ring_broken +%lu, stub gone %d)", v[i].nm, ev.kind,
		      (unsigned long)(SI.ring_broken - b0), !pid_alive(spid));
		ops.uthread_destroy(t);
		ops.as_destroy(as);
	}
	CHECK(engine_ok(), "[slot] engine still runs a fresh task afterwards");
}

/* forged rt_sigreturn frame at the stack, then a jump onto the ring sigreturn insn */
struct kuc {
	uint64_t uc_flags, uc_link, ss_sp;
	int32_t ss_flags, ss_pad;
	uint64_t ss_size;
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags, csgsfs;
	uint64_t err, trapno, oldmask, cr2, fpstate, reserved1[8], uc_sigmask;
};
_Static_assert(sizeof(struct kuc) == 304, "kernel ucontext");

static void forge(struct um_uregs *r, uint64_t rip, uint64_t cs, uint64_t mask, uint64_t ss_sp, uint64_t ss_size)
{
	const uint64_t fva = STACK_VA + 4 * PG;
	struct kuc *uc = sva(fva);
	memset(uc, 0, 2048);
	uc->uc_flags = 6;                  /* UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS */
	uc->ss_sp = ss_sp;
	uc->ss_size = ss_size;
	uc->rip = rip;
	uc->rsp = STACK_VA + 12 * PG;
	uc->rax = 20;                      /* for the 32-bit int $0x80: getpid */
	uc->rbx = DATA_VA + 0x800;
	uc->eflags = 0x202;
	uc->csgsfs = cs | (0x2bull << 48);
	uc->uc_sigmask = mask;
	regs_at(r, 0);
	r->rip = SI.gadget_ring_sigret;
	r->rax = 15;
	r->rsp = fva;
}

static void t_forged_frames(void)
{
	const uint64_t S = SI.ring_base;
	const uint64_t all = ~0ull & ~((1ull << (SIGKILL - 1)) | (1ull << (SIGSTOP - 1)));
	const struct { const char *nm; uint64_t rip, cs, mask, ss_sp, ss_size; int watchdog; } f[] = {
		{ "every signal blocked (the kick too)", TEXT_VA + E_SPIN, 0x33, all, S + RS_ALT, 0x2000 - RS_ALT, 1 },
		{ "altstack moved into task memory", TEXT_VA + E_GETPID, 0x33, 0, STACK_VA + 13 * PG, 2 * PG, 1 },
		{ "32-bit code segment, then int $0x80", LOW_VA + E_INT80, 0x23, 0, S + RS_ALT, 0x2000 - RS_ALT, 0 },
	};
	for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		um_as_t as = mk_as();
		pid_t spid = um_skas_as_pid(as);
		um_uthread_t t;
		struct um_uregs r;
		struct um_uevent ev;
		*(uint64_t *)dva(DATA_VA + 0x800) = 0x5a5a;
		CHECK(ops.uthread_create(as, &t) == 0, "[frame] uthread_create");
		forge(&r, f[i].rip, f[i].cs, f[i].mask, f[i].ss_sp, f[i].ss_size);
		if (!ring) {
			int64_t rc = run(t, &r, &ev);
			CHECK(rc == 0 && ev.kind == UM_UEV_SYSCALL && r.rax == 15 && pid_alive(spid),
			      "[frame] ptrace mode: rt_sigreturn with a forged frame (%s) is a trapped syscall", f[i].nm);
		} else if (f[i].watchdog) {
			KK.t[0] = t;
			KK.n = 1;
			KK.period = 50000;
			atomic_store(&KK.stop, 0);
			pthread_t k;
			pthread_create(&k, NULL, kicker, NULL);
			uint64_t t0 = now_ns();
			int64_t rc;
			int nint = 0;
			for (;;) {
				memset(&ev, 0, sizeof(ev));
				rc = ops.uthread_run(t, &r, &ev);
				if (rc || ev.kind != UM_UEV_INTERRUPT || now_ns() - t0 > 20000000000ull)
					break;
				nint++;  /* pending-kick returns before the sigreturn ran */
			}
			double s = (double)(now_ns() - t0) / 1e9;
			atomic_store(&KK.stop, 1);
			pthread_join(k, NULL);
			usleep(20000);
			CHECK(rc == 0 && ev.kind == UM_UEV_DEAD && s > 4.0 && s < 10.0 && !pid_alive(spid) &&
			      *(uint64_t *)dva(DATA_VA + 0x800) != (uint64_t)spid,
			      "[frame] %s -> kicks unanswered, watchdog killed the task after %.1f s (kind %u, getpid ran: %d)",
			      f[i].nm, s, ev.kind, *(uint64_t *)dva(DATA_VA + 0x800) == (uint64_t)spid);
		} else {
			int64_t rc = run(t, &r, &ev);
			CHECK(rc == 0 && ev.kind == UM_UEV_SYSCALL && ev.imm16 == 0x80 && r.rax == 20 && pid_alive(spid),
			      "[frame] %s -> trapped SYSCALL imm16=%#x rax %lu (not run by Linux)", f[i].nm, ev.imm16,
			      (unsigned long)r.rax);
			/* the next resume forces the 64-bit code segment back */
			regs_at(&r, E_GETPID);
			r.rbx = DATA_VA + 0x800;
			rc = run(t, &r, &ev);
			CHECK(rc == 0 && ev.kind == UM_UEV_SYSCALL && r.rax == 39 && r.cs == 0x2b,
			      "[frame] next run is 64-bit again (cs %#lx)", (unsigned long)r.cs);
		}
		ops.uthread_destroy(t);
		ops.as_destroy(as);
	}
	CHECK(engine_ok(), "[frame] engine still runs a fresh task afterwards");
}

/* 4. scribbler vs. victim, plus a bystander task */
struct vc { um_uthread_t t; uint64_t entry, rdi, rsi, rax; uint32_t cpu; _Atomic int *stop;
	    uint64_t ev[8], bad, err, sys; int dead; };
static void *vloop(void *a)
{
	struct vc *c = a;
	my_cpu = c->cpu;
	struct um_uregs r;
	struct um_uevent ev;
	regs_at(&r, c->entry);
	r.rdi = c->rdi; r.rsi = c->rsi; r.rax = c->rax;
	while (!atomic_load(c->stop)) {
		memset(&ev, 0, sizeof(ev));
		int64_t rc = ops.uthread_run(c->t, &r, &ev);
		if (rc) {                      /* e.g. -EINVAL: registers the task scribbled are not resumable */
			c->err++;
			regs_at(&r, c->entry);
			r.rdi = c->rdi; r.rsi = c->rsi; r.rax = c->rax;
			continue;
		}
		c->ev[ev.kind & 7]++;
		if (ev.kind == UM_UEV_DEAD) {
			c->dead = 1;
			break;
		}
		if (ev.kind == UM_UEV_SYSCALL) {
			c->sys++;
			if (c->entry == E_SYSLOOP && (r.rax != 39 || ev.addr != TEXT_VA + E_SYSLOOP + 5))
				c->bad++;
			r.rax = 0;
		} else if (ev.kind != UM_UEV_INTERRUPT) {
			if (c->entry == E_SYSLOOP)
				c->bad++;
			regs_at(&r, c->entry);
			r.rdi = c->rdi; r.rsi = c->rsi; r.rax = c->rax;
		}
	}
	return NULL;
}

static void t_scribbler(void)
{
	if (!ring)
		return;
	um_as_t a = mk_as(), b = mk_as();
	pid_t pa = um_skas_as_pid(a), pb = um_skas_as_pid(b);
	_Atomic int stop = 0;
	struct vc v = { .entry = E_SYSLOOP, .cpu = 1, .stop = &stop };
	struct vc s = { .entry = E_SCRIB, .rdi = SI.ring_base, .rsi = 0x1ff8, .rax = 0x9e3779b97f4a7c15ull, .cpu = 2, .stop = &stop };
	struct vc w = { .entry = E_SYSLOOP, .cpu = 3, .stop = &stop };
	int cr = ops.uthread_create(a, &v.t) | ops.uthread_create(a, &s.t) | ops.uthread_create(b, &w.t);
	um_skas_get_info(&SI);
	uint64_t b0 = SI.ring_broken;
	KK.t[0] = v.t; KK.t[1] = s.t; KK.t[2] = w.t;
	KK.n = 3;
	KK.period = 2000;
	atomic_store(&KK.stop, 0);
	pthread_t th[4];
	pthread_create(&th[0], NULL, vloop, &v);
	pthread_create(&th[1], NULL, vloop, &s);
	pthread_create(&th[2], NULL, vloop, &w);
	pthread_create(&th[3], NULL, kicker, NULL);
	sleep(3);
	atomic_store(&stop, 1);
	for (int i = 0; i < 3; i++)
		ops.uthread_kick(i == 0 ? v.t : i == 1 ? s.t : w.t);
	for (int i = 0; i < 3; i++)
		pthread_join(th[i], NULL);
	atomic_store(&KK.stop, 1);
	pthread_join(th[3], NULL);
	um_skas_get_info(&SI);
	printf("  [scribble] victim: %lu syscalls, %lu other events, %lu run errors, dead %d; ring_broken +%lu\n",
	       (unsigned long)v.sys, (unsigned long)(v.ev[2] + v.ev[3]), (unsigned long)v.err, v.dead,
	       (unsigned long)(SI.ring_broken - b0));
	CHECK(cr == 0, "[scribble] 3 uthreads created (victim slot 0, scribbler slot 1, bystander in its own task)");
	CHECK(w.sys > 1000 && w.bad == 0 && w.err == 0 && !w.dead && pid_alive(pb),
	      "[scribble] bystander task: %lu syscalls, all with the right registers (bad %lu, errors %lu)",
	      (unsigned long)w.sys, (unsigned long)w.bad, (unsigned long)w.err);
	CHECK(v.dead || s.dead || v.sys > 0, "[scribble] the scribbling task ran or was killed (host alive)");
	ops.uthread_destroy(v.t); ops.uthread_destroy(s.t); ops.uthread_destroy(w.t);
	ops.as_destroy(a); ops.as_destroy(b);
	(void)pa;
	CHECK(engine_ok(), "[scribble] engine still runs a fresh task afterwards");
}

/* 5. forged mailbox results */
static void t_forged_results(void)
{
	/* (a) a stub-side error result: as_map must never return it to the kernel */
	um_as_t as = mk_as();
	pid_t spid;
	_Atomic int stop = 0;
	struct vc f = { .entry = E_FILL, .rdi = SI.stub_base + REP_PAGE_OFF + 16, .rax = (uint64_t)-12, .cpu = 1, .stop = &stop };
	ops.uthread_create(as, &f.t);
	um_skas_get_info(&SI);
	uint64_t k0 = SI.stub_op_kills;
	KK.t[0] = f.t; KK.n = 1; KK.period = 5000;
	atomic_store(&KK.stop, 0);
	pthread_t th, kt;
	pthread_create(&th, NULL, vloop, &f);
	pthread_create(&kt, NULL, kicker, NULL);
	usleep(20000);
	int nerr = 0, i;
	for (i = 0; i < 3000; i++) {
		int64_t e = ops.as_map(as, DATA_VA + 0x100000 + (uint64_t)(i % 16) * PG, DATA_PA, PG, UM_PROT_READ);
		e |= ops.as_unmap(as, DATA_VA + 0x100000 + (uint64_t)(i % 16) * PG, PG);
		if (e)
			nerr++;
	}
	atomic_store(&stop, 1);
	ops.uthread_kick(f.t);
	pthread_join(th, NULL);
	atomic_store(&KK.stop, 1);
	pthread_join(kt, NULL);
	um_skas_get_info(&SI);
	CHECK(nerr == 0, "[results] 3000 as_map+as_unmap while the task fills its result page with -ENOMEM: no error reached "
	      "the caller (task killed for it: stub_op_kills +%lu)", (unsigned long)(SI.stub_op_kills - k0));
	ops.uthread_destroy(f.t);
	ops.as_destroy(as);

	/* (b) forged error codes and forged clone results (tids of other processes) */
	um_as_t other = mk_as();
	pid_t opid = um_skas_as_pid(other);
	um_uthread_t ot;
	ops.uthread_create(other, &ot);
	const uint64_t vals[3] = { (uint64_t)-12, (uint64_t)opid, (uint64_t)getpid() };
	for (int vi = 0; vi < 3; vi++) {
		as = mk_as();
		spid = um_skas_as_pid(as);
		atomic_store(&stop, 0);
		struct vc g = { .entry = E_FILL, .rdi = SI.stub_base + REP_PAGE_OFF + 16, .cpu = 1, .stop = &stop };
		ops.uthread_create(as, &g.t);
		g.rax = vals[vi];
		KK.t[0] = g.t; KK.n = 1; KK.period = 5000;
		atomic_store(&KK.stop, 0);
		pthread_create(&th, NULL, vloop, &g);
		pthread_create(&kt, NULL, kicker, NULL);
		usleep(20000);
		int created = 0, foreign = 0, mapped_err = 0;
		for (i = 0; i < 40; i++) {
			um_uthread_t t2;
			if (ops.uthread_create(as, &t2) == 0) {
				created++;
				if (nm) {
					/* N:M: the stub thread (and its clone result) comes with the first run */
					struct um_uregs q2;
					struct um_uevent ev2;
					regs_at(&q2, E_GETPID);
					q2.rbx = DATA_VA + 0x800;
					/* a forged clone result must kill the task (UM_UEV_DEAD), never run it on a foreign tid */
					if (run(t2, &q2, &ev2) == 0 && ev2.kind == UM_UEV_DEAD) {
						ops.uthread_destroy(t2);
						continue;
					}
				}
				if (!tid_of(spid, um_skas_uthread_tid(t2)))
					foreign++;
				ops.uthread_destroy(t2);
			}
			if (ops.as_map(as, DATA_VA + 0x200000, DATA_PA, PG, UM_PROT_READ))
				mapped_err++;
		}
		atomic_store(&stop, 1);
		ops.uthread_kick(g.t);
		pthread_join(th, NULL);
		atomic_store(&KK.stop, 1);
		pthread_join(kt, NULL);
		CHECK(foreign == 0 && mapped_err == 0,
		      "[results] result page filled with %ld: %d uthreads created, %d with a tid outside the stub, %d as_map errors",
		      (long)vals[vi], created, foreign, mapped_err);
		ops.uthread_destroy(g.t);
		ops.as_destroy(as);
	}
	struct um_uregs q;
	struct um_uevent ev;
	regs_at(&q, E_GETPID);
	q.rbx = DATA_VA + 0x800;
	CHECK(run(ot, &q, &ev) == 0 && ev.kind == UM_UEV_SYSCALL && q.rax == 39 && pid_alive(opid),
	      "[results] the other task (whose pid was forged) is unaffected");
	ops.uthread_destroy(ot);
	ops.as_destroy(other);
}

/* 6. forged userfaultfd results */
#define UWIN_PA (PHYS_BASE + (48ull << 20))
#define UWIN_VA 0x130000000ull
static void uwin_cb(void *a, uint64_t pa, uint64_t len) { (void)pa; (void)len; (*(int *)a)++; }
static int stub_uffds(pid_t pid)
{
	char p[64], l[384], t[64];
	snprintf(p, sizeof(p), "/proc/%d/fd", (int)pid);
	DIR *d = opendir(p);
	if (!d)
		return 0;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		snprintf(l, sizeof(l), "%s/%s", p, e->d_name);
		ssize_t k = readlink(l, t, sizeof(t) - 1);
		if (k > 0) {
			t[k] = 0;
			n += strstr(t, "userfaultfd") != NULL;
		}
	}
	closedir(d);
	return n;
}

static void t_forged_uffd(void)
{
	if (um_phys_track(UWIN_PA, PG) != 0) {
		CHECK(0, "[uffd] um_phys_track");
		return;
	}
	um_skas_get_info(&SI);
	uint64_t k0 = SI.stub_op_kills;
	/* fd 3 (a stub fd that is not a userfaultfd), 0, and forged errors */
	const uint64_t vals[4] = { 3, 0, (uint64_t)-1, (uint64_t)-14 };
	int leaks = 0, off = 0, exact = 0, notexact = 0, gone = 0, fd3 = 0;
	for (int round = 0; round < 12; round++) {
		um_as_t as = mk_as();
		pid_t spid = um_skas_as_pid(as);
		ops.as_map(as, UWIN_VA, UWIN_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
		_Atomic int stop = 0;
		struct vc g = { .entry = E_FILL, .rdi = SI.stub_base + REP_PAGE_OFF + 16, .rax = vals[round % 4], .cpu = 1,
		                .stop = &stop };
		ops.uthread_create(as, &g.t);
		KK.t[0] = g.t; KK.n = 1; KK.period = 5000;
		atomic_store(&KK.stop, 0);
		pthread_t th, kt;
		pthread_create(&th, NULL, vloop, &g);
		pthread_create(&kt, NULL, kicker, NULL);
		usleep(20000);
		int n = 0, rc = um_phys_dirty_pages(UWIN_PA, PG, uwin_cb, &n);
		atomic_store(&stop, 1);
		ops.uthread_kick(g.t);
		pthread_join(th, NULL);
		atomic_store(&KK.stop, 1);
		pthread_join(kt, NULL);
		char p[64], t[64];
		snprintf(p, sizeof(p), "/proc/%d/fd/3", (int)spid);
		ssize_t k = readlink(p, t, sizeof(t) - 1);
		if (g.dead || !pid_alive(spid)) {
			gone++;
		} else {
			leaks += stub_uffds(spid) != 0;
			fd3 += k > 0;
			exact += rc == 0;
			notexact += rc == -EOPNOTSUPP;
		}
		off += rc == -ENODEV;
		ops.uthread_destroy(g.t);
		ops.as_destroy(as);
	}
	um_skas_get_info(&SI);
	CHECK(leaks == 0 && off == 0 && fd3 == 12 - gone,
	      "[uffd] 12 tasks forging the userfaultfd result (3, 0, -1, -14) while tracked: %d killed (stub_op_kills +%lu), "
	      "%d tracked, %d not exact; no live stub keeps a userfaultfd (%d), none lost its fd 3, tracking never "
	      "turned off (%d)", gone, (unsigned long)(SI.stub_op_kills - k0), exact, notexact, leaks, off);
	um_as_t as = mk_as();
	ops.as_map(as, UWIN_VA, UWIN_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
	um_uthread_t t;
	ops.uthread_create(as, &t);
	int n = 0, rc = um_phys_dirty_pages(UWIN_PA, PG, uwin_cb, &n), n2 = 0;
	int rc2 = um_phys_dirty_pages(UWIN_PA, PG, uwin_cb, &n2);
	int held = stub_uffds(um_skas_as_pid(as));
	if (!have_wp_async())
		CHECK(rc == -EOPNOTSUPP && rc2 == -EOPNOTSUPP && held == 0, "[uffd] a task that does not forge: not exact (rc %d/%d), "
		      "its stub holds no userfaultfd", rc, rc2);
	else
		CHECK(rc == 0 && n == 1 && rc2 == 0 && n2 == 0 && held == 0,
		      "[uffd] a task that does not forge: exact (rc %d/%d, %d then %d runs), its stub holds no userfaultfd", rc, rc2,
		      n, n2);
	ops.uthread_destroy(t);
	ops.as_destroy(as);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "ring"))
			cfg.run_mode = UM_SKAS_RUN_RING;
		else if (!strncmp(argv[i], "spin=", 5))
			cfg.spin_ns = (uint32_t)atoi(argv[i] + 5);
		else if (!strncmp(argv[i], "sspin=", 6))
			cfg.stub_spin_ns = (uint32_t)atoi(argv[i] + 6);
	}
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	FILE *bf = fopen(ISOBLOB_PATH, "rb");
	if (!bf) { perror(ISOBLOB_PATH); return 2; }
	size_t bl = fread(G2H(TEXT_PA), 1, 2 * PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0 && bl >= 0x2a0, "um_skas_install, blob %zu bytes", bl);
	um_skas_get_info(&SI);
	ring = SI.run_mode == UM_SKAS_RUN_RING;
	nm = ring && SI.ring_nm;
	printf("mode %s\n", ring ? "ring" : "ptrace");
	t_raw_syscalls();
	t_corrupt_slot();
	t_forged_frames();
	t_scribbler();
	t_forged_results();
	t_forged_uffd();
	CHECK(engine_ok(), "engine still runs a fresh task at the end");
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
