/*
 * xnu-um SKAS engine, x86_64 backend: Darwin user threads run in Linux stub processes under
 * PTRACE_SEIZE + PTRACE_SYSEMU (the classic UML SKAS path).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Threads:
 *  - one "spawner" thread: parent of the zygote (UM_SKAS_SPAWN_ZYGOTE, default) or of every stub
 *    (UM_SKAS_SPAWN_FORK), so PR_SET_PDEATHSIG is stable. The zygote is a stub-window-only process
 *    that forks new stubs, so as_create cost does not grow with the host's own memory size
 *  - one tracer thread per uthread (ptrace requests are only accepted from the tracing thread; the
 *    vCPU thread hands run requests to it through two futex counters)
 *  - in UM_SKAS_MM_PTRACE mode one tracer thread per address space for the mm thread
 * See ../README.md for the rules of the design, ../um_skas.h for the interface.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/fs.h>              /* PAGEMAP_SCAN */
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <linux/userfaultfd.h>     /* write tracking of the display's VRAM */
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/rseq.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/ucontext.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <cpuid.h>
#include <sys/auxv.h>
#include <malloc.h>                /* mallinfo2: XNU_UM_SKAS_ALLOC */

#include "stubgone.h"
#include "um/hostops_b.h"
#include "runtime_int.h"
#include "inproc.h"
#include "um_skas.h"
#include "stub_layout.h"
#include "stubgone.h"
#include "iplk.h"
#include "ipdrop.h"
#include "um_falloc.h"

#ifndef NT_X86_XSTATE
#define NT_X86_XSTATE 0x202
#endif
#ifndef PTRACE_SYSEMU
#define PTRACE_SYSEMU 31
#endif

#define KICK_SIG SIGURG          /* default action "ignore": harmless if it ever hits an untraced thread */
_Static_assert(KICK_SIG == 23, "stub.S STUB_KICK_SIG");
#define AS_MAGIC 0x534b415341535f31ull   /* "SKASAS_1" */
#define UT_MAGIC 0x534b415355545f31ull   /* "SKASUT_1" */

extern const char um_skas_stub_start[], um_skas_stub_end[], um_skas_stub_entry[],
	um_skas_stub_mm_wait[], um_skas_stub_mm_syscall[], um_skas_stub_thread_entry[],
	um_skas_stub_park[], um_skas_stub_park_syscall[], um_skas_stub_park_end[],
	um_skas_stub_exit[], um_skas_stub_exit_syscall[], um_skas_stub_segv[],
	um_skas_stub_segv_syscall[], um_skas_stub_restorer[], um_skas_stub_inj[], um_skas_stub_inj_clone[],
	um_skas_stub_ready[], um_skas_stub_ready_syscall[], um_skas_stub_zygote[],
	um_skas_stub_ring_boot[], um_skas_stub_sig[], um_skas_stub_ring_wake_syscall[], um_skas_stub_ring_wait_syscall[],
	um_skas_stub_ring_mwait_syscall[],
	um_skas_stub_ring_restorer[], um_skas_stub_ring_sigret_syscall[];
#define STUB_VA(sym) ((uint64_t)STUB_BASE + (uint64_t)((sym) - um_skas_stub_start))

/* ------------------------------------------------------------------ engine state */
/* as_batch callers of one task contend for as->lock while it is held across the mailbox trip. Then the
   mm thread spins for the next batch and the caller for the completion (mb_post, mb_collect), for CSPIN_HOT
   batches after each contended lock; uncontended tasks never spin. */
#define CSPIN_NS_DEFAULT 20000u
#define CSPIN_HOT        32u

static struct {
	int inited;
	struct um_hostops *ops;
	int physmem_fd, code_fd;
	uint64_t phys_base, phys_size, page_size;
	uint32_t fault_mode, mm_mode, spin_ns;
	uint32_t run_mode;              /* UM_SKAS_RUN_* in effect */
	int defer;                      /* as ops of a stopped single-thread task go with its resume */
	int defer_mt;                   /* (XNU_UM_AS_DEFER=1|check): also queue while no uthread of a multi-thread
	                                   task is in user mode (run_n == 0); the next resume of any of them drains */
	int defer_check;                /* XNU_UM_AS_DEFER=check: assert at every user-mode entry that nothing is queued */
	uint32_t stub_spin_iters;       /* ring mode: stub handler spin (pause loop iterations) before FUTEX_WAIT */
	uint32_t nap_ns;                /* ring mode: tell the stub to sleep at once when XNU is expected to take longer */
	uint32_t tspin_ns, tspin_iters; /* ring mode: stub spin-through budget (XNU_UM_SKAS_ASPIN_NS, 0 = off) */
	uint32_t wspin_ns;              /* ring mode: extra vCPU spin after waking a sleeping stub thread */
	uint32_t slice_ns;              /* custom EEVDF slice of the spawner (so of every stub thread); 0 = default */
	int slice_rc;                   /* its sched_setattr result (0 or -errno), 1 = not tried */
	int aspin;                      /* ring mode: skip the vCPU spin for uthreads whose user runs outlast it */
	int coloc;                      /* ring mode: run each stub thread on the CPU of the vCPU thread that runs it */
	int nm;                         /* ring mode N:M: uthreads borrow a stub thread of their task for each run */
	uint32_t nm_steal_ns;           /* N:M: take over another uthread's slot only after it was idle this long */
	uint32_t mm_spin_iters;         /* mailbox: mm thread spin on MB_SEQ after a batch (XNU_UM_SKAS_MMSPIN_NS) */
	uint32_t mb_spin_iters;         /* mailbox: caller spin on MR_DONE before blocking on the pipe (XNU_UM_SKAS_MBSPIN_NS) */
	uint32_t cspin_iters;           /* mailbox: both spins, for a batch posted while as_batch callers wait for as->lock
	                                   (XNU_UM_SKAS_CSPIN_NS, default CSPIN_NS_DEFAULT) */
	uint64_t xfeatures;             /* ring mode: XSAVE features of the sigframe image (fx_sw_bytes.xfeatures) */
	uint32_t (*cpu_self)(void);
	int (*e2d)(int);
	_Atomic uint32_t xsave_size;
	pid_t host_pid;
	/* spawner */
	pthread_t spawner, reaper;
	pthread_mutex_t sp_lock;
	pthread_cond_t sp_cv;
	int sp_busy, sp_done;
	int sp_fds[3];  /* mb_fd, done_wr, zygote control fd (-1 = make a stub) */
	struct skas_as *sp_ip;          /* inproc: make this address space's guest process instead */
	long sp_result;
	/* zygote */
	uint32_t spawn_mode;
	pthread_mutex_t z_lock;
	int z_fd;                       /* host end of the control socket, -1 = no zygote */
	pid_t z_pid;
} G = { .sp_lock = PTHREAD_MUTEX_INITIALIZER, .sp_cv = PTHREAD_COND_INITIALIZER,
	.z_lock = PTHREAD_MUTEX_INITIALIZER, .z_fd = -1 };

static struct um_skas_percpu {
	_Atomic uint64_t cur;      /* (pid << 32) | tid of the uthread running on this vCPU, 0 = none */
	_Atomic uint32_t kick;
	uint32_t pad[13];
} PC[UM_MAX_CPUS] __attribute__((aligned(64)));

/* ------------------------------------------------------------------ small helpers */
/* futex words only this process uses outside fast mode: private there (as live), shared in fast mode, where guest
   processes share the host's data (src59). Words shared with stub processes never use it. */
#define SK_FXP (um_ip_on ? 0 : FUTEX_PRIVATE_FLAG)
static long sys_futex(void *uaddr, int op, uint32_t val, const struct timespec *ts)
{
	return syscall(SYS_futex, uaddr, op, val, ts, NULL, 0);
}

static void futex_wake_all(_Atomic uint32_t *w)
{
	sys_futex((void *)w, FUTEX_WAKE | SK_FXP, INT32_MAX, NULL);
}

/* bytes of an snprintf'd stats line to write: snprintf returns the untruncated length, so a line longer than its
   buffer would write stack bytes after the NUL */
static size_t line_len(int n, size_t cap)
{
	return n <= 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ fine profile (XNU_UM_SKAS_STATS)
   Phases of one uthread_run (vCPU thread V, tracer thread T):
     handoff in   V call -> T awake                 apply   T: SETREGS + FP push
     guest        T: SYSEMU/CONT -> stop (native user time + Linux trap/signal delivery)
     decode       T: GETREGS, siginfo, FP fetch, fault classification   handoff out  T done -> V awake
   kernel(kind)   V: uthread_run return -> next uthread_run of the same uthread on the same vCPU (XNU's handling
                  of that event when no other thread ran in between). Per-vCPU time is also split into
                  uthread_run / cpu_idle / hfs_* / the rest (XNU kernel code). */
enum { PF_HIN, PF_APPLY, PF_GUEST, PF_DECODE, PF_HOUT, PF_PRECISE, PF_XGET, PF_XSET, PF_KERN0, PF_N = PF_KERN0 + 8 };
/* EXCEPTION events by host signal and si_code (profile mode): which guest exceptions are frequent, with one rip each */
static _Atomic uint64_t pf_exc_n[32][8], pf_exc_rip[32][8];
static void prof_exc(int sig, int code, uint64_t rip)
{
	unsigned s = (unsigned)sig & 31, c = code == SI_KERNEL ? 7 : (unsigned)code & 7;  /* SI_KERNEL (#GP) -> 7 */
	if (atomic_fetch_add(&pf_exc_n[s][c], 1) == 0)
		atomic_store(&pf_exc_rip[s][c], rip);
}
static const char *const pf_name[PF_N] = { "handoff in", "apply regs+FP", "guest+trap", "decode", "handoff out",
	"  precise fault", "  FP fetch", "  FP push", "kern after kind0", "kern after SYSCALL", "kern after FAULT",
	"kern after EXCEPT", "kern after INTR", "kern after DEAD", "kern after k6", "kern after k7" };
static int prof_on;
static _Atomic uint64_t rg_resumes, rg_swake, rg_hsleep, rg_naps;  /* ring mode, profile mode only */
static _Atomic uint64_t rg_tspin, rg_tnap, rg_tnew;   /* events spun through / napped / first of a class */
static _Atomic uint64_t rg_spins, rg_spin_ns, rg_spin_miss, rg_spin_skip;   /* vCPU spins in ring_wait_ev */
static _Atomic uint64_t pf_n[PF_N], pf_ns[PF_N];
static inline void pf_add(int i, uint64_t ns)
{
	atomic_fetch_add_explicit(&pf_n[i], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&pf_ns[i], ns, memory_order_relaxed);
}
#define PF_T() (prof_on ? mono_ns() : 0)

/* wait until *w != seen; optional spin first */
static void futex_wait_change(_Atomic uint32_t *w, uint32_t seen, uint32_t spin_ns)
{
	if (spin_ns) {
		uint64_t end = mono_ns() + spin_ns;
		unsigned i = 0;
		while (atomic_load_explicit(w, memory_order_acquire) == seen) {
			__builtin_ia32_pause();
			if ((++i & 63) == 0 && mono_ns() > end)
				break;
		}
	}
	while (atomic_load_explicit(w, memory_order_acquire) == seen)
		sys_futex((void *)w, FUTEX_WAIT | SK_FXP, seen, NULL);
}

static int skas_e2d(int e)
{
	return G.e2d ? G.e2d(e) : um_skas_errno_l2d(e);
}

int um_skas_errno_l2d(int e)
{
	if (e >= 1 && e <= 34 && e != 11)
		return e;  /* EPERM..ERANGE are identical on Linux and Darwin, except EAGAIN */
	switch (e) {
	case 11: return 35;   /* EAGAIN */
	case 35: return 11;   /* EDEADLK */
	case 36: return 63;   /* ENAMETOOLONG */
	case 37: return 77;   /* ENOLCK */
	case 38: return 78;   /* ENOSYS */
	case 39: return 66;   /* ENOTEMPTY */
	case 40: return 62;   /* ELOOP */
	case 75: return 84;   /* EOVERFLOW */
	case 95: return 45;   /* EOPNOTSUPP -> ENOTSUP */
	case 110: return 60;  /* ETIMEDOUT */
	case 125: return 89;  /* ECANCELED */
	default: return 5;    /* EIO */
	}
}

int um_skas_check_op(const struct um_as_op *op, uint64_t phys_base, uint64_t phys_size, uint64_t pgsz)
{
	if (op->op < 1 || op->op > 3)
		return -EINVAL;
	if ((op->va | op->size) & (pgsz - 1))
		return -EINVAL;
	if (op->size == 0 || op->va >= STUB_BASE || op->size > STUB_BASE - op->va)
		return -EINVAL;  /* never touch the stub window or anything above it */
	if (op->op != 2 && (op->prot & ~(UM_PROT_READ | UM_PROT_WRITE | UM_PROT_EXEC)))
		return -EINVAL;
	if (op->op == 1) {
		if (op->pa & (pgsz - 1))
			return -EINVAL;
		if (op->pa < phys_base || op->pa - phys_base > phys_size || op->size > phys_size - (op->pa - phys_base))
			return -EINVAL;
	}
	return 0;
}

/* ------------------------------------------------------------------ BPF programs */
#define LD_ABS(off)        (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (off))
#define RET(v)             (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, (v))
#define JEQ(k, t, f)       (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (k), (t), (f))
#define JGE(k, t, f)       (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (k), (t), (f))
#define SD_NR      offsetof(struct seccomp_data, nr)
#define SD_ARCH    offsetof(struct seccomp_data, arch)
#define SD_IP_LO   offsetof(struct seccomp_data, instruction_pointer)
#define SD_IP_HI   (offsetof(struct seccomp_data, instruction_pointer) + 4)
#define SD_ARG0_LO offsetof(struct seccomp_data, args[0])
#define SD_ARG0_HI (offsetof(struct seccomp_data, args[0]) + 4)
/* the one userfaultfd(2) the mm filter allows (see build_mm_filter, tk_open_locked) */
#define UFFD_STUB_FLAGS (O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY)

/* mm thread (and, inherited, every Darwin thread): only a few syscalls, only from the stub code. */
static int build_mm_filter(struct sock_filter *f)
{
	static const uint32_t allowed[] = { SYS_write, SYS_mmap, SYS_mprotect, SYS_munmap, SYS_clone,
		SYS_exit, SYS_exit_group, SYS_futex, SYS_seccomp, SYS_restart_syscall,
		SYS_openat, SYS_close /* DAX file fds */,
		SYS_rt_sigreturn, SYS_sigaltstack /* ring threads (further limited by the Darwin filter) */ };
	const uint64_t lo = STUB_BASE + STUB_CODE_OFF, hi = STUB_BASE + STUB_CODE_SIZE;
	/* the mailbox syscall (UM_SKAS_MM_MAILBOX) and the injection gadget (UM_SKAS_MM_PTRACE) */
	const uint64_t uffd_ip = STUB_VA(um_skas_stub_mm_syscall) + 2, uffd_ip2 = STUB_VA(um_skas_stub_inj) + 2;
	int n = 0;
	f[n++] = LD_ABS(SD_ARCH);
	f[n++] = JEQ(AUDIT_ARCH_X86_64, 1, 0);
	/* ring mode: Darwin's int $0x80 reaches seccomp (no SYSEMU): trap it like any other syscall */
	f[n++] = RET(G.run_mode == UM_SKAS_RUN_RING ? SECCOMP_RET_TRAP : SECCOMP_RET_KILL_PROCESS);
	f[n++] = LD_ABS(SD_IP_HI);
	f[n++] = JEQ((uint32_t)(lo >> 32), 1, 0);
	f[n++] = RET(SECCOMP_RET_TRAP);
	f[n++] = LD_ABS(SD_IP_LO);
	f[n++] = JGE((uint32_t)lo, 1, 0);
	f[n++] = RET(SECCOMP_RET_TRAP);
	f[n++] = JGE((uint32_t)hi, 0, 1);
	f[n++] = RET(SECCOMP_RET_TRAP);
	/* userfaultfd only from the two mm-op syscall instructions (an op the host asked for) and only with exactly
	   UFFD_STUB_FLAGS, so always UFFD_USER_MODE_ONLY: no kernel-mode fault handling. Anything else fails with EPERM
	   (the host turns tracking off). Darwin threads never get here: their own filter traps it first. */
	f[n++] = LD_ABS(SD_NR);
	f[n++] = JEQ(SYS_userfaultfd, 0, 9);               /* -> the allowlist below */
	f[n++] = LD_ABS(SD_IP_LO);                         /* (the high half was checked above) */
	f[n++] = JEQ((uint32_t)uffd_ip, 1, 0);
	f[n++] = JEQ((uint32_t)uffd_ip2, 0, 4);            /* -> EPERM */
	f[n++] = LD_ABS(SD_ARG0_LO);
	f[n++] = JEQ((uint32_t)UFFD_STUB_FLAGS, 0, 2);     /* -> EPERM */
	f[n++] = LD_ABS(SD_ARG0_HI);
	f[n++] = JEQ(0, 1, 0);                             /* -> ALLOW : EPERM */
	f[n++] = RET(SECCOMP_RET_ERRNO | EPERM);
	f[n++] = RET(SECCOMP_RET_ALLOW);
	f[n++] = LD_ABS(SD_NR);
	const int na = (int)(sizeof(allowed) / sizeof(allowed[0]));
	for (int i = 0; i < na; i++)
		f[n++] = JEQ(allowed[i], (uint8_t)(na - i), 0);  /* jump to ALLOW */
	f[n++] = RET(SECCOMP_RET_TRAP);
	f[n++] = RET(SECCOMP_RET_ALLOW);
	return n;
}

/* Darwin threads: under SYSEMU no syscall reaches seccomp at all. This filter only matters for code the
   stub runs untraced (park futex, thread exit), for vsyscall-page emulation (which bypasses ptrace),
   and if the tracer ever vanished. */
static int build_dw_filter(struct sock_filter *f)
{
	const struct { uint64_t ip; uint32_t nr; } pt[] = {
		{ STUB_VA(um_skas_stub_park_syscall) + 2, SYS_futex },
		{ STUB_VA(um_skas_stub_park_syscall) + 2, SYS_restart_syscall },
		{ STUB_VA(um_skas_stub_ready_syscall) + 2, SYS_futex },
		{ STUB_VA(um_skas_stub_ready_syscall) + 2, SYS_restart_syscall },
		{ STUB_VA(um_skas_stub_exit_syscall) + 2, SYS_exit },
	};
	const int np = (int)(sizeof(pt) / sizeof(pt[0]));
	int n = 0;
	f[n++] = LD_ABS(SD_ARCH);
	f[n++] = JEQ(AUDIT_ARCH_X86_64, 1, 0);
	f[n++] = RET(SECCOMP_RET_KILL_PROCESS);
	f[n++] = LD_ABS(SD_IP_HI);                         /* the stub code page has one high half */
	f[n++] = JEQ((uint32_t)(STUB_BASE >> 32), 1, 0);
	f[n++] = RET(SECCOMP_RET_TRAP);
	for (int i = 0; i < np; i++) {                     /* 4 insns per (ip, nr) pair; ALLOW is the last insn */
		f[n++] = LD_ABS(SD_IP_LO);
		f[n++] = JEQ((uint32_t)pt[i].ip, 0, 2);
		f[n++] = LD_ABS(SD_NR);
		f[n++] = JEQ(pt[i].nr, (uint8_t)(4 * (np - i) - 3), 0);
	}
	f[n++] = RET(SECCOMP_RET_TRAP);
	f[n++] = RET(SECCOMP_RET_ALLOW);
	return n;
}

/* Ring threads: this filter is the syscall interception itself. Everything traps (SIGSYS -> the ring
   handler -> the host) except, from the exact instructions of the handler only:
     - futex(FUTEX_WAKE) and futex(FUTEX_WAIT) [+ restart_syscall], on an address inside this task's own ring
       area (its own mailbox memfd: the only waiters there are its own threads and the vCPUs serving it);
     - rt_sigreturn.
   Not even thread exit is allowed (a ring thread is parked and reused, never ended alone). So a Darwin thread
   that jumps into stub code gains nothing but a spurious wakeup or wait on its own ring, or a sigreturn into
   registers it chose itself. Other futex ops (requeue, PI, wake_op) and other addresses trap. */
enum { RL_WAKE, RL_WAIT, RL_SIGRET, RL_UADDR, RL_TRAP, RL_ALLOW, RL_N };
struct bpf_asm { struct sock_filter *f; int n, lab[RL_N], fix[32], fixl[32][2], nfix; };

/* conditional jump (jt/jf: label, or -1 = the next insn) */
static void ba_j(struct bpf_asm *a, uint16_t code, uint32_t k, int lt, int lf)
{
	a->fix[a->nfix] = a->n;
	a->fixl[a->nfix][0] = lt;
	a->fixl[a->nfix][1] = lf;
	a->nfix++;
	a->f[a->n++] = (struct sock_filter)BPF_JUMP(code, k, 0, 0);
}

static int ba_end(struct bpf_asm *a)
{
	for (int i = 0; i < a->nfix; i++) {
		struct sock_filter *j = &a->f[a->fix[i]];
		for (int w = 0; w < 2; w++) {
			int l = a->fixl[i][w];
			int off = l < 0 ? 0 : a->lab[l] - (a->fix[i] + 1);
			if (off < 0 || off > 255)
				return -1;
			if (w == 0)
				j->jt = (uint8_t)off;
			else
				j->jf = (uint8_t)off;
		}
	}
	return a->n;
}

#define SD_ARG_LO(i) (offsetof(struct seccomp_data, args) + 8 * (i))
#define SD_ARG_HI(i) (offsetof(struct seccomp_data, args) + 8 * (i) + 4)

static int build_dwr_filter(struct sock_filter *f)
{
	struct bpf_asm a = { .f = f };
	const uint64_t r0 = STUB_BASE + STUB_RING_OFF, r1 = STUB_BASE + STUB_END_OFF;
	_Static_assert(((STUB_BASE + STUB_RING_OFF) >> 32) == ((STUB_BASE + STUB_END_OFF - 1) >> 32), "ring: one high half");
	_Static_assert((STUB_BASE >> 32) == ((STUB_BASE + STUB_CODE_SIZE) >> 32), "code: one high half");
	const uint16_t JEQK = BPF_JMP | BPF_JEQ | BPF_K, JGEK = BPF_JMP | BPF_JGE | BPF_K;
	f[a.n++] = LD_ABS(SD_ARCH);
	ba_j(&a, JEQK, AUDIT_ARCH_X86_64, -1, RL_TRAP);      /* int $0x80 & co. are Darwin traps too */
	f[a.n++] = LD_ABS(SD_IP_HI);
	ba_j(&a, JEQK, (uint32_t)(STUB_BASE >> 32), -1, RL_TRAP);
	f[a.n++] = LD_ABS(SD_IP_LO);
	ba_j(&a, JEQK, (uint32_t)(STUB_VA(um_skas_stub_ring_wake_syscall) + 2), RL_WAKE, -1);
	ba_j(&a, JEQK, (uint32_t)(STUB_VA(um_skas_stub_ring_wait_syscall) + 2), RL_WAIT, -1);
	ba_j(&a, JEQK, (uint32_t)(STUB_VA(um_skas_stub_ring_mwait_syscall) + 2), RL_WAIT, -1);  /* the wait for the mm thread */
	ba_j(&a, JEQK, (uint32_t)(STUB_VA(um_skas_stub_ring_sigret_syscall) + 2), RL_SIGRET, RL_TRAP);
	a.lab[RL_WAKE] = a.n;                              /* futex(uaddr, FUTEX_WAKE, ...) */
	f[a.n++] = LD_ABS(SD_NR);
	ba_j(&a, JEQK, SYS_futex, -1, RL_TRAP);
	f[a.n++] = LD_ABS(SD_ARG_LO(1));
	ba_j(&a, JEQK, FUTEX_WAKE, RL_UADDR, RL_TRAP);
	a.lab[RL_WAIT] = a.n;                              /* futex(uaddr, FUTEX_WAIT, ...), restart_syscall */
	f[a.n++] = LD_ABS(SD_NR);
	ba_j(&a, JEQK, SYS_restart_syscall, RL_ALLOW, -1);
	ba_j(&a, JEQK, SYS_futex, -1, RL_TRAP);
	f[a.n++] = LD_ABS(SD_ARG_LO(1));
	ba_j(&a, JEQK, FUTEX_WAIT, RL_UADDR, RL_TRAP);
	a.lab[RL_SIGRET] = a.n;
	f[a.n++] = LD_ABS(SD_NR);
	ba_j(&a, JEQK, SYS_rt_sigreturn, RL_ALLOW, RL_TRAP);
	a.lab[RL_UADDR] = a.n;                             /* uaddr in [ring start, ring end) of this stub */
	f[a.n++] = LD_ABS(SD_ARG_HI(0));
	ba_j(&a, JEQK, (uint32_t)(r0 >> 32), -1, RL_TRAP);
	f[a.n++] = LD_ABS(SD_ARG_LO(0));
	ba_j(&a, JGEK, (uint32_t)r0, -1, RL_TRAP);
	ba_j(&a, JGEK, (uint32_t)r1, RL_TRAP, RL_ALLOW);
	a.lab[RL_TRAP] = a.n;
	f[a.n++] = RET(SECCOMP_RET_TRAP);
	a.lab[RL_ALLOW] = a.n;
	f[a.n++] = RET(SECCOMP_RET_ALLOW);
	return ba_end(&a);
}

static int build_code_memfd(void)
{
	size_t blob = (size_t)(um_skas_stub_end - um_skas_stub_start);
	if (blob > STUB_DATA_OFF)
		return -E2BIG;
	static uint8_t img[STUB_CODE_SIZE];
	memset(img, 0xcc, sizeof(img));  /* int3 filler */
	memcpy(img, um_skas_stub_start, blob);
	struct sock_filter *mmf = (struct sock_filter *)(img + STUB_MM_FILTER_OFF);
	struct sock_filter *dwf = (struct sock_filter *)(img + STUB_DW_FILTER_OFF);
	struct sock_filter *dwr = (struct sock_filter *)(img + STUB_DWR_FILTER_OFF);
	memset(img + STUB_DATA_OFF, 0, STUB_CODE_SIZE - STUB_DATA_OFF);
	int nmm = build_mm_filter(mmf), ndw = build_dw_filter(dwf), ndwr = build_dwr_filter(dwr);
	if (ndwr < 0 || nmm * 8 > STUB_DWR_FILTER_OFF - STUB_MM_FILTER_OFF || ndwr * 8 > STUB_DW_FILTER_OFF - STUB_DWR_FILTER_OFF)
		return -E2BIG;
	struct sock_fprog *p3 = (struct sock_fprog *)(img + STUB_DWR_FPROG_OFF);
	p3->len = (unsigned short)ndwr;
	p3->filter = (struct sock_filter *)(uintptr_t)(STUB_BASE + STUB_DWR_FILTER_OFF);
	struct sock_fprog *p1 = (struct sock_fprog *)(img + STUB_MM_FPROG_OFF);
	struct sock_fprog *p2 = (struct sock_fprog *)(img + STUB_DW_FPROG_OFF);
	p1->len = (unsigned short)nmm;
	p1->filter = (struct sock_filter *)(uintptr_t)(STUB_BASE + STUB_MM_FILTER_OFF);
	p2->len = (unsigned short)ndw;
	p2->filter = (struct sock_filter *)(uintptr_t)(STUB_BASE + STUB_DW_FILTER_OFF);

	int fd = memfd_create("um-skas-stub", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0)
		return -errno;
	if (pwrite(fd, img, sizeof(img), 0) != (ssize_t)sizeof(img) ||
	    fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0) {
		int e = errno ? errno : EIO;
		close(fd);
		return -e;
	}
	return fd;
}

/* ------------------------------------------------------------------ stub process creation */
struct kernel_sigaction_x { void *handler; unsigned long flags; void *restorer; uint64_t mask; };

/* Ring mode: one handler (um_skas_stub_sig) on the thread's sigaltstack for every event signal. While
   it waits for the host, the other event signals are blocked; SIGSEGV keeps SA_NODEFER and is never in a mask,
   because the ptrace-mode precise-fault path (tracer-injected SIGSEGV that never returns) must not leave
   signals blocked. Raw syscalls only (runs in the stub child). */
static long ring_sigactions(void)
{
	static const int sigs[] = { SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, KICK_SIG };
	uint64_t mask = 0;
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		if (sigs[i] != SIGSEGV)
			mask |= 1ull << (sigs[i] - 1);
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		struct kernel_sigaction_x ka = {
			(void *)(uintptr_t)STUB_VA(um_skas_stub_sig),
			SA_SIGINFO | SA_ONSTACK | 0x04000000 /* SA_RESTORER */ | (sigs[i] == SIGSEGV ? SA_NODEFER : 0),
			(void *)(uintptr_t)STUB_VA(um_skas_stub_ring_restorer), mask };
		long r = syscall(SYS_rt_sigaction, sigs[i], &ka, NULL, 8);
		if (r < 0)
			return r;
	}
	return 0;
}

/* GPU window: [pa, pa + size) backed by the GPU memfd (host fd `fd`, STUB_FD_GPU in every stub) at offset
   pa - GW.pa. Set by um_skas_set_gpu() before um_skas_install (the zygote inherits the fd at its start). */
static struct {
	uint64_t pa, size;
	int fd;
	_Atomic uint64_t maps;
} GW = { 0, 0, -1, 0 };

/* native window: [pa, pa + size) backed by the native memfd (STUB_FD_NAT in every stub) at pa - NW.pa; any
   prot. Set by um_skas_set_native() before um_skas_install, like the GPU window. */
static struct {
	uint64_t pa, size;
	int fd;
	_Atomic uint64_t maps;
} NW = { 0, 0, -1, 0 };

/* PCI slot memory window: [pa, pa + size) backed by the slot device's memfd (STUB_FD_PCI in every stub) at
   pa - PW.pa; read/write, never executable. Set by um_skas_set_pcimem() before um_skas_install, like the GPU window. */
static struct {
	uint64_t pa, size;
	int fd;
	_Atomic uint64_t maps;
} PW = { 0, 0, -1, 0 };

/* stub_child helper: fd g (>= 64, already dup'd) becomes fd `to`; raw syscalls only */
static long stub_fd_to(long g, int to)
{
	if (g < 0)
		return 0;
	long r = syscall(SYS_dup2, g, to);
	syscall(SYS_close_range, g, g, 0);
	return r == to ? 0 : -1;
}

/* stub_child helper: after close_range(0, 63), close every fd >= 64 except the n in k[] (< 0 = unused); raw
   syscalls and plain loops only (no libc in the fork()-like child) */
static void close_except(long *k, int n)
{
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && k[j - 1] > k[j]; j--) {
			long t = k[j];
			k[j] = k[j - 1];
			k[j - 1] = t;
		}
	unsigned long lo = 64;
	for (int i = 0; i < n; i++) {
		if (k[i] < 64)
			continue;
		if ((unsigned long)k[i] > lo)
			syscall(SYS_close_range, lo, (unsigned long)k[i] - 1, 0);
		lo = (unsigned long)k[i] + 1;
	}
	syscall(SYS_close_range, lo, ~0u, 0);
}

/* Runs in the fork()-like child (copy of the host image, single thread). Raw syscalls only. */
static void __attribute__((noreturn)) stub_child(int physmem_fd, int done_wr, int code_fd, int mb_fd, pid_t host_pid,
						 int ctl_fd)
{
#define CX(e) do { if ((long)(e) < 0) syscall(SYS_exit_group, 120 + __LINE__ % 100); } while (0)
	syscall(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
	if (syscall(SYS_getppid) != host_pid)
		syscall(SYS_exit_group, 1);
	syscall(SYS_setsid);  /* no terminal job-control signals (^C) for stubs */
	/* glibc registered rseq for the parent thread and fork-like clones inherit it; the area is about to
	   be unmapped, so the kernel would SIGSEGV us on the next preemption. The registered length is not
	   always __rseq_size (glibc >= 2.40 registers 32 bytes but reports the feature size), try both. */
	if (__rseq_size) {
		void *ra = (char *)__builtin_thread_pointer() + __rseq_offset;
		if (syscall(SYS_rseq, ra, 32, 1 /* RSEQ_FLAG_UNREGISTER */, 0x53053053) < 0 &&
		    syscall(SYS_rseq, ra, __rseq_size, 1, 0x53053053) < 0)
			syscall(SYS_exit_group, 119);  /* visible failure instead of a random SIGSEGV later */
	}
	stack_t ss = { .ss_flags = SS_DISABLE };
	syscall(SYS_sigaltstack, &ss, NULL);
	struct kernel_sigaction_x ksa = { SIG_DFL, 0, NULL, 0 };
	for (int s = 1; s <= 64; s++)
		if (s != SIGKILL && s != SIGSTOP)
			syscall(SYS_rt_sigaction, s, &ksa, NULL, 8);
	/* ring mode: the kick signal stays blocked in the mm thread (and so in every new thread) until the host's
	   first resume of a ring thread clears uc_sigmask; ptrace-mode threads get it cleared by their tracer */
	uint64_t mask0 = G.run_mode == UM_SKAS_RUN_RING ? 1ull << (KICK_SIG - 1) : 0;
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask0, NULL, 8);
	/* 1, not 0: with a piped core_pattern (systemd-coredump) the kernel ignores RLIMIT_CORE 0 and starts the dump
	   (reading, and so allocating, the stub's sparse memfd mappings); 1 is the "no piped dump" value */
	struct rlimit rl = { 1, 1 };
	syscall(SYS_setrlimit, RLIMIT_CORE, &rl);
	CX(syscall(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));

	if (ctl_fd >= 0) {
		/* zygote: keep physmem -> 3 and the control socket -> ZY_CTL_FD; private data page at REP */
		long a = syscall(SYS_fcntl, physmem_fd, F_DUPFD, 64);
		long c = syscall(SYS_fcntl, code_fd, F_DUPFD, 64);
		long z = syscall(SYS_fcntl, ctl_fd, F_DUPFD, 64);
		long g = GW.fd >= 0 ? syscall(SYS_fcntl, GW.fd, F_DUPFD, 64) : -1;
		long nf = NW.fd >= 0 ? syscall(SYS_fcntl, NW.fd, F_DUPFD, 64) : -1;
		long pf = PW.fd >= 0 ? syscall(SYS_fcntl, PW.fd, F_DUPFD, 64) : -1;
		CX(a); CX(c); CX(z);
		if (GW.fd >= 0)
			CX(g);
		if (NW.fd >= 0)
			CX(nf);
		if (PW.fd >= 0)
			CX(pf);
		syscall(SYS_close_range, 0, 63, 0);
		long keep[6] = { a, c, z, g, nf, pf };
		close_except(keep, 6);
		CX(syscall(SYS_dup2, a, STUB_FD_PHYSMEM));
		CX(syscall(SYS_dup2, z, ZY_CTL_FD));
		CX(stub_fd_to(g, STUB_FD_GPU));  /* inherited by every stub the zygote forks */
		CX(stub_fd_to(nf, STUB_FD_NAT));
		CX(stub_fd_to(pf, STUB_FD_PCI));
		CX(syscall(SYS_mmap, STUB_BASE + STUB_CODE_OFF, STUB_CODE_SIZE, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, c, 0));
		CX(syscall(SYS_mmap, STUB_BASE + STUB_REP_OFF, 0x1000, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
		CX(syscall(SYS_mmap, STUB_BASE + STUB_SCRATCH_OFF, STUB_NSLOTS * STUB_SLOT_SIZE, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
		syscall(SYS_close_range, a, a, 0);
		syscall(SYS_close_range, c, c, 0);
		syscall(SYS_close_range, z, z, 0);
		struct kernel_sigaction_x ign = { SIG_IGN, 0, NULL, 0 };  /* auto-reap the stubs */
		CX(syscall(SYS_rt_sigaction, SIGCHLD, &ign, NULL, 8));
		struct kernel_sigaction_x zsegv = {
			(void *)(uintptr_t)STUB_VA(um_skas_stub_segv),
			SA_SIGINFO | SA_NODEFER | 0x04000000 /* SA_RESTORER */,
			(void *)(uintptr_t)STUB_VA(um_skas_stub_restorer), 0 };
		CX(syscall(SYS_rt_sigaction, SIGSEGV, &zsegv, NULL, 8));  /* inherited by every stub */
		if (G.run_mode == UM_SKAS_RUN_RING)
			CX(ring_sigactions());
		((void (*)(void))(uintptr_t)STUB_VA(um_skas_stub_zygote))();
		__builtin_unreachable();
	}

	/* keep exactly: physmem -> 3, done pipe -> 4 (code/mb only until mapped) */
	long a = syscall(SYS_fcntl, physmem_fd, F_DUPFD, 64);
	long b = syscall(SYS_fcntl, done_wr, F_DUPFD, 64);
	long c = syscall(SYS_fcntl, code_fd, F_DUPFD, 64);
	long d = syscall(SYS_fcntl, mb_fd, F_DUPFD, 64);
	long g = GW.fd >= 0 ? syscall(SYS_fcntl, GW.fd, F_DUPFD, 64) : -1;
	long nf = NW.fd >= 0 ? syscall(SYS_fcntl, NW.fd, F_DUPFD, 64) : -1;
	long pf = PW.fd >= 0 ? syscall(SYS_fcntl, PW.fd, F_DUPFD, 64) : -1;
	CX(a); CX(b); CX(c); CX(d);
	if (GW.fd >= 0)
		CX(g);
	if (NW.fd >= 0)
		CX(nf);
	if (PW.fd >= 0)
		CX(pf);
	syscall(SYS_close_range, 0, 63, 0);
	long keep[7] = { a, b, c, d, g, nf, pf };
	close_except(keep, 7);
	CX(syscall(SYS_dup2, a, STUB_FD_PHYSMEM));
	CX(syscall(SYS_dup2, b, STUB_FD_DONE));
	CX(stub_fd_to(g, STUB_FD_GPU));
	CX(stub_fd_to(nf, STUB_FD_NAT));
	CX(stub_fd_to(pf, STUB_FD_PCI));

	CX(syscall(SYS_mmap, STUB_BASE + STUB_CODE_OFF, STUB_CODE_SIZE, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, c, 0));
	CX(syscall(SYS_mmap, STUB_BASE + STUB_REQ_OFF, 0x1000, PROT_READ, MAP_SHARED | MAP_FIXED, d, 0));
	CX(syscall(SYS_mmap, STUB_BASE + STUB_REP_OFF, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, d, 0x1000));
	CX(syscall(SYS_mmap, STUB_BASE + STUB_RING_OFF, RING_NSLOTS * RING_SLOT_SIZE, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_FIXED, d, MB_RING_FOFF));
	CX(syscall(SYS_mmap, STUB_BASE + STUB_SCRATCH_OFF, STUB_NSLOTS * STUB_SLOT_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
	syscall(SYS_close_range, a, a, 0);
	syscall(SYS_close_range, b, b, 0);
	syscall(SYS_close_range, c, c, 0);
	syscall(SYS_close_range, d, d, 0);

	struct kernel_sigaction_x segv = {
		(void *)(uintptr_t)STUB_VA(um_skas_stub_segv),
		SA_SIGINFO | SA_NODEFER | 0x04000000 /* SA_RESTORER */,
		(void *)(uintptr_t)STUB_VA(um_skas_stub_restorer), 0 };
	CX(syscall(SYS_rt_sigaction, SIGSEGV, &segv, NULL, 8));
	if (G.run_mode == UM_SKAS_RUN_RING)
		CX(ring_sigactions());

	((void (*)(void))(uintptr_t)STUB_VA(um_skas_stub_entry))();
	__builtin_unreachable();
#undef CX
}

static long ip_spawn_here(struct skas_as *as);
static void *spawner_main(void *arg)
{
	(void)arg;
	pthread_setname_np(pthread_self(), "skas-spawner");
	G.slice_rc = 1;
	if (G.slice_ns) {
		/* sched_attr.sched_runtime: an EEVDF slice request (Linux 6.12+, no privilege needed, clamped to
		   0.1..100 ms). clone and fork inherit it, so every stub (direct or zygote-forked) and every thread
		   it starts (ring threads, the mm thread) get it. Shorter than the 2.8 ms default = an earlier
		   virtual deadline at each wakeup, so a woken stub thread is picked before a long-slice spinner. */
		struct {
			uint32_t size, policy;
			uint64_t flags;
			int32_t nice;
			uint32_t prio;
			uint64_t runtime, deadline, period;
			uint32_t umin, umax;
		} sa;
		memset(&sa, 0, sizeof sa);
		G.slice_rc = syscall(SYS_sched_getattr, 0, &sa, sizeof sa, 0) ? -errno : 0;
		if (!G.slice_rc && sa.policy == SCHED_OTHER) {
			sa.size = sizeof sa;
			sa.flags = 0;
			sa.runtime = G.slice_ns;
			G.slice_rc = syscall(SYS_sched_setattr, 0, &sa, 0) ? -errno : 0;
		}
		memset(&sa, 0, sizeof sa);
		syscall(SYS_sched_getattr, 0, &sa, sizeof sa, 0);
		fprintf(stderr, "skas: stub slice %u ns requested: %s, the spawner now runs with %llu ns\n", G.slice_ns,
			G.slice_rc ? strerror(-G.slice_rc) : "ok", (unsigned long long)sa.runtime);
	}
	pthread_mutex_lock(&G.sp_lock);
	for (;;) {
		while (!G.sp_busy || G.sp_done)
			pthread_cond_wait(&G.sp_cv, &G.sp_lock);
		/* exit_signal 0: the host gets no SIGCHLD; reap with __WALL */
		long pid = G.sp_ip ? ip_spawn_here(G.sp_ip) : syscall(SYS_clone, 0ul, 0ul, NULL, NULL, 0ul);
		if (pid == 0)
			stub_child(G.physmem_fd, G.sp_fds[1], G.code_fd, G.sp_fds[0], G.host_pid, G.sp_fds[2]);
		G.sp_result = pid < 0 ? -errno : pid;
		G.sp_done = 1;
		pthread_cond_broadcast(&G.sp_cv);
	}
	return NULL;
}

/* fork-like clone of the host from the spawner thread (stub, or the zygote when ctl_fd >= 0) */
static long spawn_direct(int mb_fd, int done_wr, int ctl_fd, struct skas_as *ip)
{
	pthread_mutex_lock(&G.sp_lock);
	while (G.sp_busy)
		pthread_cond_wait(&G.sp_cv, &G.sp_lock);
	G.sp_busy = 1;
	G.sp_done = 0;
	G.sp_fds[0] = mb_fd;
	G.sp_fds[1] = done_wr;
	G.sp_fds[2] = ctl_fd;
	G.sp_ip = ip;
	pthread_cond_broadcast(&G.sp_cv);
	while (!G.sp_done)
		pthread_cond_wait(&G.sp_cv, &G.sp_lock);
	long r = G.sp_result;
	G.sp_busy = 0;
	G.sp_done = 0;
	pthread_cond_broadcast(&G.sp_cv);
	pthread_mutex_unlock(&G.sp_lock);
	return r;
}

static void zygote_stop_locked(void)
{
	if (G.z_fd < 0)
		return;
	close(G.z_fd);  /* EOF: the zygote exits */
	G.z_fd = -1;
	kill(G.z_pid, SIGKILL);
	int st;
	while (waitpid(G.z_pid, &st, __WALL) < 0 && errno == EINTR)
		;
}

static int zygote_start(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0)
		return -errno;
	long pid = spawn_direct(-1, -1, sv[1], NULL);
	close(sv[1]);
	if (pid < 0) {
		close(sv[0]);
		return (int)pid;
	}
	G.z_fd = sv[0];
	G.z_pid = (pid_t)pid;
	return 0;
}

/* ask the zygote for a stub; returns its pid, or -errno. -EPIPE: the zygote is unusable. */
static long zygote_spawn(int mb_fd, int done_wr)
{
	long r;
	pthread_mutex_lock(&G.z_lock);
	if (G.z_fd < 0) {
		pthread_mutex_unlock(&G.z_lock);
		return -EPIPE;
	}
	char one = 1;
	struct iovec iov = { &one, 1 };
	union { struct cmsghdr h; char b[CMSG_SPACE(2 * sizeof(int))]; } cm;
	memset(&cm, 0, sizeof(cm));
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm.b, .msg_controllen = sizeof(cm.b) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(2 * sizeof(int));
	int fds[2] = { mb_fd, done_wr };
	memcpy(CMSG_DATA(c), fds, sizeof(fds));
	ssize_t k;
	do
		k = sendmsg(G.z_fd, &m, MSG_NOSIGNAL);
	while (k < 0 && errno == EINTR);
	int64_t pid = 0;
	if (k == 1) {
		do
			k = recv(G.z_fd, &pid, sizeof(pid), 0);
		while (k < 0 && errno == EINTR);
	}
	if (k != (ssize_t)sizeof(pid) || (pid < 0 && pid != -EAGAIN && pid != -ENOMEM)) {
		zygote_stop_locked();  /* broken: fall back to direct spawning from now on */
		r = -EPIPE;
	} else {
		r = (long)pid;
	}
	pthread_mutex_unlock(&G.z_lock);
	return r;
}

/* returns pid (>0) or -errno; *pidfd >= 0 when the stub is not our child (zygote-spawned) */
static long spawn_stub(int mb_fd, int done_wr, int *pidfd)
{
	*pidfd = -1;
	if (G.spawn_mode == UM_SKAS_SPAWN_ZYGOTE) {
		long pid = zygote_spawn(mb_fd, done_wr);
		if (pid > 0) {
			/* race-free: the stub cannot exit before the as_create handshake, which needs it alive */
			int fd = (int)syscall(SYS_pidfd_open, (pid_t)pid, 0);
			if (fd < 0) {
				int e = errno;
				kill((pid_t)pid, SIGKILL);
				return -e;
			}
			*pidfd = fd;
			return pid;
		}
		if (pid != -EPIPE)
			return pid;
	}
	return spawn_direct(mb_fd, done_wr, -1, NULL);
}

/* ------------------------------------------------------------------ handles
   um_as_t / um_uthread_t are (generation << 32 | slot + 1), not pointers. A freed object's memory is
   soon reused by malloc for the next one, so with pointer handles a caller that kept a destroyed handle
   (a late deferred pmap flush, a kick or run on a terminated thread) would silently act on the NEW
   address space or thread. With generations a stale handle never matches: the call fails with EINVAL
   and is logged. Slots are reused in FIFO order once HT_QUAR freed slots wait (the generation already makes a
   reused slot's old handles stale; the quarantine only keeps a just-freed slot idle for HT_QUAR more frees), else
   a fresh one is taken. So the touched part of the tables (16 B per slot each, and pt_main's v[]) follows the live
   count + HT_QUAR, not every handle ever made (up to 65536 slots, ~2.5 MiB, 16-24 B per
   address space / uthread). Lookup is lock-free.
   Aliasing: a stale handle matches again only when its slot's 32-bit generation (which skips 0) has wrapped,
   i.e. after 2^32 - 1 reuses of that one slot while the caller still holds the handle. Each reuse needs at
   least HT_QUAR - 1 = 4095 later frees (FIFO), so at least ~1.8e13 frees in all: ~204 days at 1e6 frees/s,
   centuries at real rates (skas_test checks that a reused slot still refuses the old handle). The quarantine
   holds while fresh slots remain, i.e. until the live count has once come near HT_N - HT_QUAR = 61440; after
   that a freed slot can come back sooner, still guarded by its generation. */
#define HT_N 65536u
#define HT_QUAR 4096u
/* The free FIFO is a list threaded through the slots (nxt[i] = the slot freed after i), not a ring over HT_N
   entries: a ring's write position walks all HT_N entries (256 KiB per table) whatever the live count, which
   touched 4 B of new memory per free until it wrapped (.bss would grow with every round). nxt[] is only touched
   for slots that were ever taken, like slot[] and gen[]. */
struct htab {
	pthread_mutex_t lk;
	void *_Atomic slot[HT_N];
	_Atomic uint32_t gen[HT_N];
	uint32_t nxt[HT_N];
	uint32_t head, tail, count, fresh;
};
static struct htab HA = { .lk = PTHREAD_MUTEX_INITIALIZER }, HU = { .lk = PTHREAD_MUTEX_INITIALIZER };
static _Atomic uint64_t stale_handles, busy_runs;
/* XNU_UM_SKAS_ALLOC census (counted always, printed only when asked): address spaces made / finally freed,
   uthreads made / buried (their memory is freed 256 burials later, GY) */
static _Atomic uint64_t al_as_made, al_as_final, al_ut_made, al_ut_buried, al_as_gone;   /* gone: the kernel let it go */
static _Atomic uint32_t al_pt_vcap;           /* pt_main's v[] capacity (entries of 8 B) */
static _Atomic uint64_t al_sh_ents;           /* shadow-run capacity summed over live address spaces */
static _Atomic uint64_t al_sh_used;           /* shadow runs in use (sh_n) summed over live address spaces */
/* hostfs counters for the census; weak so libumskas links without hostfs (tests). hostfs_mem_stats is proposed to
   handle-table capacity, fold (case-insensitive name) tables in use and their heap bytes. */
extern uint64_t hostfs_open_handles(void) __attribute__((weak));
extern void hostfs_mem_stats(uint64_t *tab_cap, uint64_t *fold_tables, uint64_t *fold_bytes) __attribute__((weak));
extern void hostfs_fold_stats(uint64_t *tables, uint64_t *bytes, uint64_t *max_bytes, uint64_t *evictions)
    __attribute__((weak));
extern void hostfs_fold_counts(uint64_t *finds, uint64_t *found, uint64_t *builds, uint64_t *stale,
    uint64_t *way_evictions) __attribute__((weak));

static uint64_t ht_add(struct htab *t, void *p)
{
	pthread_mutex_lock(&t->lk);
	uint32_t i;
	if (t->fresh < HT_N && t->count < HT_QUAR) {
		i = t->fresh++;
	} else if (t->count) {
		i = t->head;
		t->head = t->nxt[i];   /* stale when count reaches 0: head is set again by the next free */
		t->count--;
	} else {
		pthread_mutex_unlock(&t->lk);
		return 0;
	}
	uint32_t g = atomic_load(&t->gen[i]) + 1;
	if (!g)
		g = 1;
	atomic_store(&t->gen[i], g);
	atomic_store(&t->slot[i], p);
	pthread_mutex_unlock(&t->lk);
	return (uint64_t)g << 32 | (i + 1);
}

static void *ht_get(struct htab *t, uint64_t h)
{
	uint32_t i = (uint32_t)h - 1;
	if (!h || i >= HT_N)
		return NULL;
	void *p = atomic_load(&t->slot[i]);
	if (!p || atomic_load(&t->gen[i]) != (uint32_t)(h >> 32))
		return NULL;
	return p;
}

/* idempotent: only removes the slot if it still holds p */
static void ht_del(struct htab *t, uint64_t h, void *p)
{
	uint32_t i = (uint32_t)h - 1;
	if (!h || i >= HT_N)
		return;
	pthread_mutex_lock(&t->lk);
	if (atomic_load(&t->slot[i]) == p && atomic_load(&t->gen[i]) == (uint32_t)(h >> 32)) {
		atomic_store(&t->slot[i], NULL);
		if (t->count)
			t->nxt[t->tail] = i;
		else
			t->head = i;
		t->tail = i;
		t->count++;
	}
	pthread_mutex_unlock(&t->lk);
}

static void stale_log(const char *what, uint64_t h)
{
	if (!h)
		return;
	if (atomic_fetch_add(&stale_handles, 1) < 20)
		fprintf(stderr, "skas: %s on a stale or unknown handle %#lx (already destroyed?): ignored, returns EINVAL\n",
			what, (unsigned long)h);
}

/* ------------------------------------------------------------------ address spaces */
enum { MB_ST_NONE, MB_ST_POSTED, MB_ST_DONE, MB_ST_FAILED, MB_ST_GONE };  /* struct mb_rec state */
static __thread uint32_t mb_tid;  /* this thread's tid, for the batch records (cached) */
#define SKAS_DAX_FDS 256    /* per stub; an evicted fd is closed (its mappings stay), a new open no longer merges */
struct skas_as {
	uint64_t magic;
	uint64_t h;                  /* our handle (see ht_add) */
	pid_t pid;
	int mb_fd, done_rd;
	int pidfd;                   /* zygote-spawned stub (not our child): wait for its exit here */
	_Atomic(struct skas_ut *) pre; /* pool: first uthread, created ahead of time */
	struct skas_as *reap_next;   /* reaper queue link */
	uint8_t *mb;                 /* host RW view: [0,4K) requests, [4K,8K) results */
	pthread_mutex_t lock;
	uint32_t seq;
	/* mailbox batch records (as->lock held), for the log line of an ignored completion byte: the batch just
	   posted (bc) and the one before it (bp). pseq is bp's sequence: the only other value MR_DONE can hold
	   while the stub runs batch seq. */
	uint32_t pseq;
	uint64_t mb_posts, mb_bytes;  /* batches posted, completion bytes read (extra bytes = the difference) */
	struct mb_rec { uint32_t seq, n, chain, tid, eintr, state; uint64_t op0; } bc, bp;
	_Atomic uint32_t lkw;       /* as_batch callers waiting for lock (contended spin, mb_post) */
	uint32_t mb_cont;            /* the posted batch had waiters: its caller spins for the completion */
	uint32_t hot;                /* batches left to spin for after a contended as->lock (as->lock held) */
	_Atomic int refs;
	_Atomic int dead;
	_Atomic uint64_t slots;      /* precise-fault scratch slots in use */
	/* UM_SKAS_MM_PTRACE */
	pthread_t mmt;
	int mmt_started;
	_Atomic uint32_t mreq, mdone;
	const uint64_t (*mops)[7];
	uint32_t mn, mnexec;
	int64_t *mres;
	int mrc, mquit;
	struct user_regs_struct mgp;
	/* ring mode (under lock): slots with a stub thread, those of them parked without a uthread (reused by
	   the next uthread_create), the thread ids; liveness pidfd */
	uint64_t ring_used[2], ring_idle[2];
	int32_t ring_tid[RING_NSLOTS];
	/* per slot: the frame offsets of its last event (ring_frame), and G.coloc's affinity (CPU + 1, 0 = none) */
	uint32_t ring_uc[RING_NSLOTS], ring_fpo[RING_NSLOTS];
	int32_t ring_pin1[RING_NSLOTS];
	/* under rw_lk: patched library pages mapped now, trampolines mapped, original pages for good */
	pthread_mutex_t rw_lk;
	uint32_t rw_map;
	uint8_t rw_tr, rw_off;
	struct { uint64_t pa; uint8_t prot; } rw_pg[16];
	uint8_t ring_rwk[RING_NSLOTS];   /* how the slot's thread is parked (rw_kind) */
	/* NAP hint per slot: when its stub thread last handed an event to XNU (mono ns, 0 = none) and that event's class
	   in kt_ewma[]. Per slot, not per uthread: the stub spins for the next resume of its slot, which in N:M mode can
	   be another uthread's. */
	uint64_t ring_kt_t[RING_NSLOTS];
	uint32_t ring_kt_idx[RING_NSLOTS];
	/* N:M (G.nm): a slot is leased by one uthread_run at a time (busy); owner = the uthread whose state the
	   slot's frame holds (NULL = none). Under lock, except the lease fast path (CAS on busy, then owner check). */
	_Atomic uint32_t ring_busy[RING_NSLOTS];
	struct skas_ut *_Atomic ring_owner[RING_NSLOTS];
	uint64_t ring_idle_t[RING_NSLOTS];  /* N:M: end of the slot's last run (mono ns); written by its lessee */
	_Atomic int gone;            /* dead, and its exit has been seen (as_wait_gone) */
	int wpidfd;                  /* = pidfd, or an own pidfd_open() of a fork-spawned stub; -1 = none */
	/* DAX: stub fds of host files, by extent id (under lock) */
	/* gen: the as_batch (dx_gen) that last encoded an op naming this fd. A batch's ops are sent only after all of
	   them are encoded, so an eviction must not close an fd the current batch named: the open would get the same
	   fd number, and the earlier op would map the new file */
	struct { uint64_t id; int fd; uint32_t gen; } dx[SKAS_DAX_FDS];
	uint32_t dx_n, dx_hand, dx_gen;
	uint32_t dx_opens;           /* stub file opens of this task (statistics) */
	/* check mode (XNU_UM_SKAS_CHECK): what the kernel asked for, applied in order (under lock) */
	struct sh_run *sh;
	uint32_t sh_n, sh_cap;
	uint32_t ck_reports;
	/* (ring + mailbox mode, under lock). While the task's only uthread (sole) is stopped, nothing runs in
	   the stub that could see a mapping, so as_batch only encodes its ops into dq. The next resume of a uthread of
	   the task sends dq with MB_CHAIN = its slot: the stub's mm thread applies the ops and then resumes the ring
	   thread itself, so the host waits once per fault (for the next event) instead of twice. Any other mailbox use
	   sends dq first. chain = ops of such a batch whose completion byte is not read yet (0 = none in flight). */
	struct skas_ut *sole;            /* the task's only uthread (a ring one), else NULL */
	_Atomic int *sole_running;       /* &sole->running */
	_Atomic uint32_t nut;            /* live uthreads (changed under lock; reads it without) */
	_Atomic uint32_t dq_n;
#ifdef UM_SKAS_TEST_HOOKS
	uint32_t th_seq;                 /* TEST ONLY: sequence of the queue content */
#endif
	_Atomic uint32_t chain;          /* read without the lock by a resume that must wait for it */
	_Atomic uint32_t dq_hard, chain_hard; /* non-additive ops among dq / the batch in flight */
	_Atomic uint64_t add_lo, add_hi; /* VA span of additive ops not yet known applied (add_hi 0 = none) */
	_Atomic uint32_t batch_in;       /* as_batch2 calls inside the host (entry barrier) */
	_Atomic uint32_t batch_wq;       /* futex word, bumped when batch_in drops to 0 with waiters */
	_Atomic uint32_t batch_waiters;
	uint64_t dq[MB_MAXOPS][7];
	/* page-table trim (XNU_UM_SKAS_PTTRIM, see pt_trim_locked). The shadow (sh) is kept then too. */
	_Atomic int run_n;               /* uthreads of the task in user mode right now (run_enter / run_leave) */
	_Atomic int trimming;            /* a trim holds as->lock: a resume waits for it (run_enter) */
	_Atomic int ran;                 /* a uthread ran since the trim thread last looked */
	_Atomic uint32_t map_gen;        /* map ops so far (under lock) */
	uint32_t trim_gen;               /* map_gen at the last trim */
	uint32_t idle_passes, dirty;     /* trim thread only */
	int sh_bad;                      /* the shadow missed an op (out of memory): never trim this task */
	/* write tracking of the TK window (see tk_note_locked): this task's mappings of it (under lock), the host's
	   copy of its userfaultfd and its pagemap fd (tracker only, under TK.lk) */
	struct tk_run *tk;
	uint32_t tk_n;
	int tk_over, tk_listed;
	int tk_uffd, tk_pm;
	int tk_bad;                      /* no userfaultfd for this task (its stub failed or forged the op): not exact */
	struct skas_as *tk_next;
	/* eviction (XNU_UM_SKAS_PTEVICT): the stub has none of the task's trimmable runs mapped, only the shadow
	   knows them; set and cleared under lock, read without it by run_enter */
	_Atomic int evicted;
	uint32_t ev_kept;                /* runs the eviction left mapped (GPU, DAX without a stub fd): under lock */
	uint32_t map_n, map_look;        /* inproc: map ops since this process's mappings were counted, and when to count again (ip_look) */
	struct ipp *ip;                  /* inproc: a guest process with the kernel mapped (user/fast/inproc.c), else NULL */
};
static int ip_call(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, int64_t *res);
#define IP_PROT_COPY 1u                  /* op[5] of an mprotect: UM_AS_OP_COPY */
static __thread struct skas_as *ip_lk;   /* the address space whose lock is held around this thread's work (um_skas_ip_room) */

static struct skas_as *as_get(um_as_t h)
{
	struct skas_as *as = ht_get(&HA, h);
	if (!as || as->magic != AS_MAGIC)
		return NULL;
	return as;
}

/* SIGKILL the stub. Zygote-spawned stubs are reaped by the zygote as soon as they die, so their pid can
   be reused (e.g. by the next pool stub): signal through the pidfd, never by pid. */
static void as_kill(struct skas_as *as)
{
	if (as->pidfd >= 0)
		syscall(SYS_pidfd_send_signal, as->pidfd, SIGKILL, NULL, 0);
	else
		kill(as->pid, SIGKILL);
}

/* core/abort.c in the host program; libumskas is also linked without the runtime (tests/skas): then print and abort */
void __attribute__((noreturn, weak)) um_host_abort(const char *msg);
static void __attribute__((noreturn)) skas_host_abort(const char *msg)
{
	if (um_host_abort)
		um_host_abort(msg);
	fprintf(stderr, "%s\n", msg);
	abort();
}

/* The task is dead. XNU frees its pages on the strength of what we return (UM_UEV_DEAD, or an op that is dropped or failed), so
   no thread of the stub may run user code any more by then. After UM_UEV_DEAD the removals of the teardown may never come
   here at all: with no thread in user mode they stay queued in the pmap, and pmap_destroy drops them.
   Ordinary exits do not wait: every stub thread is parked, and none runs user code without a uthread_run.
   Nothing the stub needs in order to die is held or done by the caller: a killed task needs no service from us, and a
   thread asleep in the kernel does not come back to user code. One full wait per task.
   op 0: from the run path, before XNU hears that the task is dead: no lock is held, and the removals that follow find it
   gone. op 1: an op came first (another vCPU, or the op itself failed): as->lock, and maybe XNU's pmap lock, are held.
   op 2: as_destroy in an abnormal case (a uthread in user mode, or the task was dead and not gone yet): no lock.
   Every path that tells XNU of a death waits here first (UM_BOOTEXT_STUB_GONE): the run paths (ring_run1, tracer_run),
   the op paths (stub_op_error, mm_call_locked, the dq drop, and as_batch_host's exit for kills that return nothing,
   e.g. a bad DAX open) and as_destroy's abnormal cases. Kills by the write tracker (tk_open_locked) tell XNU nothing:
   it hears of them through one of those paths. */
static _Atomic uint64_t gone_waits[3], gone_ns[3], gone_max_ns[3];
static _Atomic uint64_t destroy_running, destroy_dead;   /* as_destroy with run_n != 0 / dead and not gone (always counted) */
static _Atomic uint64_t destroy_calls;                   /* every as_destroy (task exits): the base for the waits above */
static void as_wait_gone(struct skas_as *as, int op)
{
	if (atomic_load(&as->gone))
		return;
	if (as->ip)         /* it may be the caller itself; and a guest process that dies this way stops the VM anyway */
		skas_host_abort("inproc: a map operation for a process that is already dead");
	const uint64_t t0 = mono_ns();
	as_kill(as);        /* some callers set dead first */
	for (int w = 1; !um_stub_wait_gone(as->pid, as->pidfd >= 0 ? as->pidfd : as->wpidfd,
	     G.run_mode != UM_SKAS_RUN_RING || G.mm_mode == UM_SKAS_MM_PTRACE, 1000); w++) {
		fprintf(stderr, "skas: stub %d: killed %d s ago and still not gone\n", as->pid, w);
		if (w == 30)        /* the caller may hold the pmap lock: a clear end instead of a VM that hangs */
			skas_host_abort("skas: a killed stub did not exit within 30 s: its memory cannot be given to anybody else");
	}
	atomic_store(&as->gone, 1);
	const uint64_t d = mono_ns() - t0;
	uint64_t m = atomic_load(&gone_max_ns[op]);
	const int longest = d > m;
	while (d > m && !atomic_compare_exchange_weak(&gone_max_ns[op], &m, d))
		;
	atomic_fetch_add(&gone_ns[op], d);
	if (atomic_fetch_add(&gone_waits[op], 1) < 20 || longest)
		fprintf(stderr, "skas: stub %d: waited %llu us for its end before its pages are free (%s)\n", as->pid,
			(unsigned long long)(d / 1000), op == 2 ? "in as_destroy, no lock" : op ? "in an op, locks held" : "run path, no lock");
}

static int wait_stopped(pid_t tid, int *st)
{
	for (;;) {
		pid_t r = waitpid(tid, st, __WALL);
		if (r == tid)
			return 0;
		if (r < 0 && errno == EINTR)
			continue;
		return r < 0 ? -errno : -ECHILD;
	}
}

/* run one batch of raw syscalls in the stub; returns 0, or -errno (Linux) of the failing op */
/* post a batch to the stub's mm thread (as->lock held, mailbox free). chain: ring slot + 1 to resume after it. */
static uint32_t mb_post(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, uint32_t chain)
{
	uint8_t *req = as->mb;
	if (n)
		memcpy(req + MB_OPS, ops, (size_t)n * MB_OPSZ);
	*(volatile uint32_t *)(req + MB_N) = n;
	*(volatile uint32_t *)(req + MB_CHAIN) = chain;
	/* while other as_batch callers wait for as->lock, the next batch follows within microseconds: the mm thread
	   spins for it and this caller for the completion (both bounded; uncontended batches cost no spin) */
	uint32_t sp = G.mm_spin_iters;
	as->mb_cont = 0;
	if (G.cspin_iters && (as->hot || atomic_load_explicit(&as->lkw, memory_order_relaxed))) {
		as->mb_cont = 1;
		if (as->hot)
			as->hot--;
	}
	if (as->mb_cont && sp < G.cspin_iters)
		sp = G.cspin_iters;
	*(volatile uint32_t *)(req + MB_SPIN) = sp;
	as->pseq = as->seq;
	uint32_t seq = ++as->seq;
	if (!seq)
		seq = ++as->seq;           /* never 0: RS_CMD 0 means "no batch to wait for" */
	as->mb_posts++;
	as->bp = as->bc;
	as->bc = (struct mb_rec){ .seq = seq, .n = n, .chain = chain, .tid = mb_tid ? mb_tid : (mb_tid = (uint32_t)syscall(SYS_gettid)),
	                          .state = MB_ST_POSTED, .op0 = n ? ops[0][0] : ~0ull };
	atomic_store_explicit((_Atomic uint32_t *)(req + MB_SEQ), seq, memory_order_release);
	sys_futex(req + MB_SEQ, FUTEX_WAKE, 1, NULL);
	return seq;
}

#define MB_SEQ_LOG_MAX   1000   /* log lines for ignored bytes (each one is logged up to this many) */
static _Atomic uint64_t mb_seq_skips, mb_seq_fails, mb_seq_slow, mb_extra_bytes;
static _Atomic uint64_t mb_fbyte_only;   /* batches failed by the completion byte alone (results showed none) */
#ifdef UM_SKAS_TEST_HOOKS
static _Atomic int th_forge_res;         /* TEST ONLY: pid of a stub whose next collect zeroes the result words first */
static _Atomic int th_forge_arm;         /* TEST ONLY: pid whose next failed chain (th_fail_chain) sets th_forge_res */
static _Atomic uint32_t th_fail_chain;   /* TEST ONLY: op k-1 of the next chain posted with a resume fails (EINVAL) */
void um_skas_test_forge_results(um_as_t h) { struct skas_as *as = as_get(h); atomic_store(&th_forge_arm, as ? as->pid : 0); }
void um_skas_test_fail_chain(uint32_t k) { atomic_store(&th_fail_chain, k); }
#endif
static const char *const mb_st_name[] = { "none", "posted", "collected", "failed", "gone" };
/* the stub's pending and blocked signal masks (ShdPnd, SigPnd of its mm thread = the stub's main thread,
   SigBlk), for the log line of an ignored byte only: parsed as data, bounded */
static void mb_sigs(pid_t pid, char *out, size_t on)
{
	char p[64], buf[2048];
	out[0] = 0;
	snprintf(p, sizeof p, "/proc/%d/status", (int)pid);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	ssize_t k = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (k <= 0)
		return;
	buf[k] = 0;
	size_t o = 0;
	static const char *const keys[] = { "SigPnd:", "ShdPnd:", "SigBlk:" };
	for (unsigned i = 0; i < 3; i++) {
		const char *s = strstr(buf, keys[i]);
		if (!s)
			continue;
		s += strlen(keys[i]);
		while (*s == '\t' || *s == ' ')
			s++;
		size_t l = strcspn(s, "\n");
		if (l > 16)
			l = 16;
		int w = snprintf(out + o, on - o, "%s%.*s=%.*s", o ? " " : "", (int)(strlen(keys[i]) - 1), keys[i], (int)l, s);
		if (w < 0 || (size_t)w >= on - o)
			break;
		o += (size_t)w;
	}
}

/* 1 when the stub has exited (its pidfd is readable); 0 when alive or unknown */
static int mb_stub_gone(struct skas_as *as)
{
	int fd = as->pidfd >= 0 ? as->pidfd : as->wpidfd;
	if (fd < 0)
		return kill(as->pid, 0) < 0 && errno == ESRCH;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	return poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

/* wait for the completion byte of the posted batch of n ops; results into res */
static int mb_collect(struct skas_as *as, uint32_t n, int64_t *res)
{
	uint8_t *rep = as->mb + 0x1000;
	char b;
	/* A short trip ends before the caller would even be asleep: spin on the advisory MR_DONE first (the task can
	   write it, so it only ends the spin; completion is still the pipe byte, written right after it), then poll
	   the pipe without sleeping for a few rounds. A forged MR_DONE just costs the spin. */
	uint32_t sp = G.mb_spin_iters;
	if (as->mb_cont && sp < G.cspin_iters)
		sp = G.cspin_iters;
	if (sp) {
		const uint32_t seq = as->seq;
		uint32_t i = 0;
		while (i < sp && *(volatile uint32_t *)(rep + MR_DONE) != seq) {
			__builtin_ia32_pause();
			i++;
		}
		if (i < sp) {
			struct pollfd pf = { .fd = as->done_rd, .events = POLLIN };
			for (int k = 0; k < 32 && poll(&pf, 1, 0) == 0; k++)
				__builtin_ia32_pause();
		}
	}
	/* The byte alone does not prove it is this batch's: the batch counts as complete only when MR_DONE also holds the
	   sequence just posted. While the stub runs batch seq, MR_DONE holds seq or the one before it (pseq), nothing
	   else. A byte read while MR_DONE is pseq is one left over from an earlier batch: it is counted, logged with
	   that batch's record, and the wait goes on. Time alone never fails the batch (a stub can be off its CPU for
	   seconds on a loaded host): the wait ends with the byte, with the stub gone (-ESRCH), or with a proven
	   violation (-EIO, the caller kills the task): MR_DONE neither seq nor pseq (forged: the result page is
	   task-writable). The number of leftover bytes is no proof: when the spin above sees MR_DONE == seq first, a
	   leftover byte is taken as this batch's (correctly: the batch is complete) and this batch's own byte is the
	   next leftover, so they can pile up. Each stub's extra bytes are counted exactly at its teardown. */
	uint32_t skips = 0, eintr = 0, waited_s = 0;
	/* the mm thread writes byte 2 instead of 1 when an op of the batch failed. Unlike MR_RES, the byte cannot
	   be forged (only the mm thread writes the pipe), so a 2 fails the batch even when the results show no error.
	   A leftover byte can shift the bytes by one batch: a 2 seen during this wait, matched or skipped, counts (at
	   worst a failure is reported one batch late, still before that later batch is trusted) */
	int fbyte = 0;
	for (;;) {
		if (skips) {
			struct pollfd pf = { .fd = as->done_rd, .events = POLLIN };
			int pr = poll(&pf, 1, 1000);
			if (pr < 0 && errno == EINTR) {
				eintr++;
				continue;
			}
			if (pr == 0) {
				if (mb_stub_gone(as)) {
					atomic_store(&as->dead, 1);
					as->bc.state = MB_ST_GONE;
					return -ESRCH;
				}
				if (++waited_s % 10 == 0 && atomic_fetch_add(&mb_seq_slow, 1) < 20)
					fprintf(stderr, "skas: stub %d: still waiting for batch seq %u after %u s (stub alive, MR_DONE %u)\n",
						as->pid, as->seq, waited_s, *(volatile uint32_t *)(rep + MR_DONE));
				continue;
			}
		}
		ssize_t r = read(as->done_rd, &b, 1);
		if (r == 1) {
			as->mb_bytes++;
			fbyte |= b == 2;
			const uint32_t d = *(volatile uint32_t *)(rep + MR_DONE);
			if (d == as->seq)
				break;
			skips++;
			const uint64_t tot = atomic_fetch_add(&mb_seq_skips, 1) + 1;
			const int bad = d != as->pseq;
			if (tot <= MB_SEQ_LOG_MAX || bad) {
				char sg[160];
				mb_sigs(as->pid, sg, sizeof sg);
				fprintf(stderr, "skas: stub %d: completion byte #%llu with MR_DONE %u while waiting for seq %u (%u ops, "
					"tid %u, chain %u, op0 %lld): %s; previous batch seq %u: %u ops, op0 %lld, tid %u, chain %u, "
					"collect %s, %u EINTR; this wait: skip %u, %u EINTR; stub %s\n",
					as->pid, (unsigned long long)tot, d, as->seq, as->bc.n, as->bc.tid, as->bc.chain,
					(long long)as->bc.op0, bad ? "VIOLATION, task killed" : "ignored", as->bp.seq, as->bp.n,
					(long long)as->bp.op0, as->bp.tid, as->bp.chain,
					as->bp.state < 5 ? mb_st_name[as->bp.state] : "?", as->bp.eintr, skips, eintr, sg);
			}
			if (bad) {
				atomic_fetch_add(&mb_seq_fails, 1);
				as->bc.state = MB_ST_FAILED;
				as->bc.eintr = eintr;
				return -EIO;
			}
			continue;
		}
		if (r < 0 && errno == EINTR) {
			eintr++;
			continue;
		}
		atomic_store(&as->dead, 1);  /* EOF: stub is gone */
		as->bc.state = MB_ST_GONE;
		as->bc.eintr = eintr;
		return -ESRCH;
	}
	as->bc.state = MB_ST_DONE;
	as->bc.eintr = eintr;
	if (!res)
		n = 0;
	uint32_t nexec = *(volatile uint32_t *)(rep + MR_NEXEC);
	if (nexec > n)
		nexec = n;
#ifdef UM_SKAS_TEST_HOOKS
	if (as->pid > 0 && atomic_compare_exchange_strong(&th_forge_res, &(int){ as->pid }, 0))
		for (uint32_t i = 0; i < nexec; i++)
			*(volatile int64_t *)(rep + MR_RES + 8 * i) = 0;
#endif
	int rc = 0;
	for (uint32_t i = 0; i < nexec; i++) {
		res[i] = *(volatile int64_t *)(rep + MR_RES + 8 * i);
		if (!rc && (uint64_t)res[i] >= (uint64_t)-4095)
			rc = (int)res[i];
	}
	for (uint32_t i = nexec; i < n; i++)
		res[i] = -EIO;
	if (rc)
		return rc;
	if (nexec != n)
		return -EIO;
	if (fbyte) {                         /* an op failed, though the (task-writable) results say none did */
		atomic_fetch_add(&mb_fbyte_only, 1);
		return -EBADMSG;
	}
	return 0;
}

/* ------------------------------------------------------------------ as_batch profile (XNU_UM_SKAS_STATS)
   Where a batch's time goes: waiting for as->lock, under it, and the mailbox round trip; of that, the stub mm
   thread's own time (TSC stamps, MR_T0/T1) and each syscall's (MR_OPC, by class). The round trip minus the stub's
   time is the handoff (wakeup of the mm thread, completion pipe). A syscall slower here than alone waits for the
   stub's mmap_lock (its threads' faults, or another op). */
enum { AB_BATCH, AB_LOCKW, AB_HELD, AB_MB, AB_EXEC, AB_NAMES };
enum { AO_MMAP, AO_MPROT, AO_MUNMAP, AO_OTHER, AO_N };
static _Atomic uint64_t ab_n[AB_NAMES], ab_ns[AB_NAMES], ab_contended, ab_deferred, ab_lockw_max;
static _Atomic uint64_t ao_n[AO_N], ao_cyc[AO_N], ao_max[AO_N], ao_slow[AO_N];
static double tsc_per_ns;   /* profile mode: calibrated at install */
static inline uint64_t rd_tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}
static void amax(_Atomic uint64_t *m, uint64_t v)
{
	uint64_t o = atomic_load_explicit(m, memory_order_relaxed);
	while (v > o && !atomic_compare_exchange_weak(m, &o, v))
		;
}
static inline void ab_add(int i, uint64_t ns)
{
	atomic_fetch_add_explicit(&ab_n[i], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&ab_ns[i], ns, memory_order_relaxed);
}

static int mm_call_mailbox(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, int64_t *res)
{
	if (as->ip)
		return ip_call(as, ops, n, res);
	if (!prof_on) {
		mb_post(as, ops, n, 0);
		return mb_collect(as, n, res);
	}
	uint8_t *rep = as->mb + 0x1000;
	*(volatile uint32_t *)(rep + MR_PROF) = 1;
	const uint64_t t0 = mono_ns();
	mb_post(as, ops, n, 0);
	int r = mb_collect(as, n, res);
	ab_add(AB_MB, mono_ns() - t0);
	if (r != -ESRCH && tsc_per_ns > 0) {
		uint64_t a = *(volatile uint64_t *)(rep + MR_T0), b = *(volatile uint64_t *)(rep + MR_T1);
		if (b > a && b - a < (uint64_t)(tsc_per_ns * 1e9))
			ab_add(AB_EXEC, (uint64_t)((double)(b - a) / tsc_per_ns));
		uint32_t ne = *(volatile uint32_t *)(rep + MR_NEXEC);
		for (uint32_t i = 0; i < ne && i < n; i++) {
			uint64_t c = *(volatile uint64_t *)(rep + MR_OPC + 8 * i);
			if (c > (uint64_t)(tsc_per_ns * 1e9))
				continue;                    /* forged or torn: skip */
			int k = ops[i][0] == SYS_mmap ? AO_MMAP : ops[i][0] == SYS_mprotect ? AO_MPROT :
			        ops[i][0] == SYS_munmap ? AO_MUNMAP : AO_OTHER;
			atomic_fetch_add_explicit(&ao_n[k], 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&ao_cyc[k], c, memory_order_relaxed);
			amax(&ao_max[k], c);
			if ((double)c > 20000.0 * tsc_per_ns)   /* > 20 us: a wait, not the work */
				atomic_fetch_add_explicit(&ao_slow[k], 1, memory_order_relaxed);
		}
	}
	return r;
}

static _Atomic uint64_t G_stub_op_kills;  /* tasks killed because their stub reported an op error */
static _Atomic uint64_t dq_ops, dq_chains, dq_flushes;
static _Atomic uint64_t dq_mt_ops, dq_waits, dq_ck_entries, dq_ck_bad;   /* deferred queue counters */
static _Atomic uint64_t dq_add_busy, dq_refaults, dq_rerefaults;                       /* the same for additive batches */

/* a stub-side error of an as op batch (as->lock held). The result page is writable by the task's Darwin threads,
   so the error can be forged, and the kernel treats an as_batch error as its own bug (panic): it never reaches
   the kernel. A gone stub (-ESRCH) needs nothing; any other failure (forged, or real, e.g. the stub's VMA limit)
   kills just this task, whose uthreads then run into UM_UEV_DEAD. */
static void stub_op_error(struct skas_as *as, uint32_t n, int r, const char *how)
{
	if (!r)
		return;
	if (r == -ESRCH) {
		as_wait_gone(as, 1);
		return;
	}
	static _Atomic int logged;
	if (atomic_fetch_add(&logged, 1) < 20)
		fprintf(stderr, "skas: as_batch%s on pid %d: %u ops, stub reported error %d (Linux errno)%s: task killed\n",
			how, as->pid, n, -r, r == -ENOMEM ? " (VMA limit vm.max_map_count?)" : "");
	atomic_fetch_add(&G_stub_op_kills, 1);
	atomic_store(&as->dead, 1);
	as_kill(as);
	as_wait_gone(as, 1);
}

/* as->lock held: read the completion of a chained batch still in flight (the mailbox is free afterwards).
   INVARIANT: no thread of the task reaches user code before the host has read the result of a batch queued
   for it. as_batch returns 0 when it queues, so XNU may reuse a frame before the stub has run the op; that is safe
   only because of this invariant (a failed op kills the task here, and as_wait_gone waits until no stub thread can
   run, before any thread or op goes on). Who keeps it: the resumed thread's ring handler (waits for RS_MMD, and posts
   an interrupt event instead of returning when MR_FSEQ names its batch), every other resume and every later batch
   (they collect the chain here first), and the queue rule (non-additive ops only while run_n == 0). */
static void chain_collect_locked(struct skas_as *as)
{
	if (!as->chain)
		return;
	uint32_t n = as->chain;
	int64_t res[MB_MAXOPS];
	stub_op_error(as, n, mb_collect(as, n, res), " (sent with a resume)");
	as->chain = 0;                       /* after the completion: an unlocked reader waits until it is applied */
	atomic_store(&as->chain_hard, 0);
	if (!atomic_load(&as->dq_n))
		atomic_store(&as->add_hi, 0);
}

#ifdef UM_SKAS_TEST_HOOKS
/* TEST ONLY (dqrace_test): queue content sequence numbers and a log of every queue event, so the test can check that
   each content went to the stub exactly once (a total count of flushes and chains cannot tell a third content, e.g. one
   queued while all uthreads are back in the kernel, from a content sent twice) */
enum { TQ_QUEUE = 1, TQ_FLUSH = 2, TQ_CHAIN = 3, TQ_DEADDROP = 4 };
struct tq_ev { uint32_t kind, pid, seq, n, line, lock_mine, run_n0, run_n1; const char *fn; };
#define TQ_N 65536u
static struct tq_ev tq_log[TQ_N];
static _Atomic uint32_t tq_pos, tq_gseq;
static uint32_t tq_add(uint32_t kind, struct skas_as *as, uint32_t n, int line, const char *fn)
{
	const uint32_t i = atomic_fetch_add(&tq_pos, 1);
	struct tq_ev *e = &tq_log[i % TQ_N];
	e->kind = kind;
	e->pid = (uint32_t)as->pid;
	e->seq = as->th_seq;
	e->n = n;
	e->line = (uint32_t)line;
	e->fn = fn;
#ifdef __GLIBC__
	e->lock_mine = as->lock.__data.__owner == (int)syscall(SYS_gettid);
#else
	e->lock_mine = 2;                    /* unknown */
#endif
	e->run_n0 = e->run_n1 = (uint32_t)atomic_load(&as->run_n);
	return i;
}
uint32_t um_skas_test_tq_pos(void);
int um_skas_test_tq_get(uint32_t i, uint32_t out[8], const char **fn);
uint32_t um_skas_test_tq_pos(void)
{
	return atomic_load(&tq_pos);
}
/* event i: kind, pid, seq, n, line, lock_mine, run_n0, run_n1; -1 once it is overwritten */
int um_skas_test_tq_get(uint32_t i, uint32_t out[8], const char **fn)
{
	if (atomic_load(&tq_pos) - i > TQ_N)
		return -1;
	const struct tq_ev *e = &tq_log[i % TQ_N];
	out[0] = e->kind; out[1] = e->pid; out[2] = e->seq; out[3] = e->n;
	out[4] = e->line; out[5] = e->lock_mine; out[6] = e->run_n0; out[7] = e->run_n1;
	*fn = e->fn;
	return 0;
}
#endif

/* as->lock held, mailbox mode: apply the queued ops now (before any other use of the mailbox) */
#ifdef UM_SKAS_TEST_HOOKS
/* TEST ONLY (dqrace_test; libumskas-test.a only, never in xnu-um): hold every queue flush that has ops for
   th_flush_us between its start and the stub call, and count those flushes */
static _Atomic uint32_t th_flush_us, th_flush_in;
void um_skas_test_flush_hold(uint32_t us);
uint32_t um_skas_test_flush_entered(void);
void um_skas_test_flush_hold(uint32_t us)
{
	atomic_store(&th_flush_us, us);
}
uint32_t um_skas_test_flush_entered(void)
{
	return atomic_load(&th_flush_in);
}
static void th_flush_hold(void)
{
	atomic_fetch_add(&th_flush_in, 1);
	const uint32_t us = atomic_load(&th_flush_us);
	if (us)
		usleep(us);
}
#endif

#ifdef UM_SKAS_TEST_HOOKS
#define dq_flush_locked(as) dq_flush_locked_at(as, __LINE__, __func__)
static void dq_flush_locked_at(struct skas_as *as, int line, const char *fn)
#else
static void dq_flush_locked(struct skas_as *as)
#endif
{
	chain_collect_locked(as);
	uint32_t n = atomic_load(&as->dq_n);
	if (!n)
		return;
	atomic_fetch_add(&dq_flushes, 1);
#ifdef UM_SKAS_TEST_HOOKS
	if (atomic_load(&as->dead))
		tq_add(TQ_DEADDROP, as, n, line, fn);
#endif
	if (!atomic_load(&as->dead)) {
#ifdef UM_SKAS_TEST_HOOKS
		const uint32_t ti = tq_add(TQ_FLUSH, as, n, line, fn);
		th_flush_hold();
		tq_log[ti % TQ_N].run_n1 = (uint32_t)atomic_load(&as->run_n);
#endif
		int64_t res[MB_MAXOPS];
		stub_op_error(as, n, mm_call_mailbox(as, (const uint64_t (*)[7])as->dq, n, res), " (queued)");
		atomic_store(&as->add_hi, 0);   /* applied: no additive op is pending any more */
	} else {
		as_wait_gone(as, 1);               /* dropped */
	}
	/* the queue reads empty only now, once its ops are applied or no thread of the stub can run any
	   more (stub_op_error returns after as_wait_gone). A resume on another vCPU reads dq_n without as->lock
	   (ring_run1, run_enter, the traced run); while it is nonzero, that resume waits for the lock, i.e. for this
	   apply. If dq_n were cleared first, such a resume could run user code on mappings XNU already counted
	   as unmapped or write-protected, on pages it may already have reused. as->lock is held throughout, so no op
	   can be queued meanwhile and then lost by these stores. */
	atomic_store(&as->dq_hard, 0);
	atomic_store(&as->dq_n, 0);
}

/* UM_SKAS_MM_PTRACE: the per-AS tracer injects each syscall */
static int inject_one(struct skas_as *as, const uint64_t op[7], int64_t *res)
{
	struct user_regs_struct g = as->mgp;
	g.rip = op[0] == SYS_clone ? STUB_VA(um_skas_stub_inj_clone) : STUB_VA(um_skas_stub_inj);
	g.rax = op[0];
	g.rdi = op[1]; g.rsi = op[2]; g.rdx = op[3]; g.r10 = op[4]; g.r8 = op[5]; g.r9 = op[6];
	g.orig_rax = (uint64_t)-1;
	if (ptrace(PTRACE_SETREGS, as->pid, 0, &g) < 0)
		return -errno;
	if (ptrace(PTRACE_CONT, as->pid, 0, 0) < 0)
		return -errno;
	int st;
	if (wait_stopped(as->pid, &st) < 0 || !WIFSTOPPED(st)) {
		atomic_store(&as->dead, 1);
		return -ESRCH;
	}
	if (WSTOPSIG(st) != SIGTRAP)
		return -EIO;
	if (ptrace(PTRACE_GETREGS, as->pid, 0, &g) < 0)
		return -errno;
	*res = (int64_t)g.rax;
	return 0;
}

static void *mm_tracer_main(void *arg)
{
	struct skas_as *as = arg;
	uint32_t seen = 0;
	for (;;) {
		futex_wait_change(&as->mreq, seen, 0);
		seen = atomic_load(&as->mreq);
		if (as->mquit)
			break;
		int rc = 0;
		uint32_t i;
		for (i = 0; i < as->mn; i++) {
			int r = inject_one(as, as->mops[i], &as->mres[i]);
			if (r) {  /* injection itself failed (stub gone): stop */
				rc = r;
				break;
			}
			if (!rc && (uint64_t)as->mres[i] >= (uint64_t)-4095)
				rc = (int)as->mres[i];  /* op error: report the first, keep going */
		}
		for (uint32_t j = i; j < as->mn; j++)
			as->mres[j] = rc ? rc : -EIO;
		as->mnexec = i;
		as->mrc = rc;
		atomic_fetch_add(&as->mdone, 1);
		futex_wake_all(&as->mdone);
	}
	return NULL;
}

static int mm_tracer_attach(struct skas_as *as)
{
	if (ptrace(PTRACE_SEIZE, as->pid, 0, PTRACE_O_EXITKILL) < 0)
		return -errno;
	for (int tries = 0; tries < 20000; tries++) {
		int st;
		if (ptrace(PTRACE_INTERRUPT, as->pid, 0, 0) < 0)
			return -errno;
		if (wait_stopped(as->pid, &st) < 0 || !WIFSTOPPED(st))
			return -ESRCH;
		if (ptrace(PTRACE_GETREGS, as->pid, 0, &as->mgp) < 0)
			return -errno;
		if (as->mgp.rip >= STUB_VA(um_skas_stub_mm_wait) && as->mgp.rip <= STUB_VA(um_skas_stub_mm_syscall))
			return 0;
		ptrace(PTRACE_CONT, as->pid, 0, 0);
		usleep(100);
	}
	return -ETIMEDOUT;
}

struct mm_attach_ctx { struct skas_as *as; _Atomic uint32_t done; int rc; };

static void *mm_tracer_boot(void *arg)
{
	struct mm_attach_ctx *c = arg;
	pthread_setname_np(pthread_self(), "skas-mmtracer");
	struct skas_as *as = c->as;
	c->rc = mm_tracer_attach(as);
	int rc = c->rc;
	atomic_store(&c->done, 1);
	futex_wake_all(&c->done);
	if (rc == 0)
		mm_tracer_main(as);
	return NULL;
}

/* caller holds as->lock. All ops are attempted (in order); returns the first error. */
static int mm_call_locked(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, int64_t *res)
{
	if (G.mm_mode != UM_SKAS_MM_PTRACE && (as->chain || atomic_load(&as->dq_n)))
		dq_flush_locked(as);       /* keep the stub's op order */
	if (atomic_load(&as->dead)) {
		as_wait_gone(as, 1);
		return -ESRCH;
	}
	int rc = 0;
	while (n) {
		uint32_t k = n > MB_MAXOPS ? MB_MAXOPS : n;
		int r;
		if (G.mm_mode == UM_SKAS_MM_PTRACE) {
			as->mops = ops;
			as->mn = k;
			as->mres = res;
			uint32_t d = atomic_load(&as->mdone);
			atomic_fetch_add(&as->mreq, 1);
			futex_wake_all(&as->mreq);
			futex_wait_change(&as->mdone, d, G.spin_ns);
			r = as->mrc;
		} else {
			r = mm_call_mailbox(as, ops, k, res);
		}
		if (!rc)
			rc = r;
		if (r == -ESRCH) {
			as_wait_gone(as, 1);
			break;
		}
		ops += k;
		res += k;
		n -= k;
	}
	return rc;
}

static int mm_call(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, int64_t *res)
{
	pthread_mutex_lock(&as->lock);
	int rc = mm_call_locked(as, ops, n, res);
	pthread_mutex_unlock(&as->lock);
	return rc;
}

/* Teardown off the vCPU path: as_destroy and uthread_destroy return right away; the waiting for the stub
   (thread) to exit happens in the reaper thread / the uthread's own tracer thread. */
static struct {
	pthread_mutex_t lk;
	pthread_cond_t cv;
	struct skas_as *head;
	int started;
	_Atomic int pending;         /* address spaces + uthreads whose teardown has not finished */
} RP = { .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void as_final(struct skas_as *as);

static void *reaper_main(void *arg)
{
	(void)arg;
	pthread_setname_np(pthread_self(), "skas-reaper");
	pthread_mutex_lock(&RP.lk);
	for (;;) {
		while (!RP.head)
			pthread_cond_wait(&RP.cv, &RP.lk);
		struct skas_as *as = RP.head;
		RP.head = as->reap_next;
		pthread_mutex_unlock(&RP.lk);
		as_final(as);
		atomic_fetch_sub(&RP.pending, 1);
		pthread_mutex_lock(&RP.lk);
	}
	return NULL;
}

static void as_put(struct skas_as *as)
{
	if (atomic_fetch_sub(&as->refs, 1) != 1)
		return;
	as_final(as);
}

/* like as_put, but a final teardown is queued to the reaper (inline if there is none) */
static void as_put_async(struct skas_as *as)
{
	if (atomic_fetch_sub(&as->refs, 1) != 1)
		return;
	if (!as->ip)
		as_kill(as);
	if (!RP.started) {
		as_final(as);
		return;
	}
	atomic_fetch_add(&RP.pending, 1);
	pthread_mutex_lock(&RP.lk);
	as->reap_next = RP.head;
	RP.head = as;
	pthread_cond_signal(&RP.cv);
	pthread_mutex_unlock(&RP.lk);
}

static void as_final(struct skas_as *as)
{
	if (as->ip) {
		um_ip_finish(as->ip);       /* waits until no thread of it is in the kernel */
		um_ip_reuse_drain();
		free(as->mb);
		goto rest;
	}
	as_kill(as);
	if (as->mmt_started) {
		as->mquit = 1;
		atomic_fetch_add(&as->mreq, 1);
		futex_wake_all(&as->mreq);
		pthread_join(as->mmt, NULL);  /* tracer exit detaches; the zombie cascades to us */
	}
	if (as->pidfd >= 0) {
		struct pollfd p = { as->pidfd, POLLIN, 0 };
		while (poll(&p, 1, -1) < 0 && errno == EINTR)
			;
		close(as->pidfd);
	} else {
		int st;
		while (waitpid(as->pid, &st, __WALL) < 0 && errno == EINTR)
			;
	}
	{   /* the stub has exited: every byte it wrote is read or still in the pipe; one per batch is expected */
		int left = 0;
		if (ioctl(as->done_rd, FIONREAD, &left) < 0)
			left = 0;
		const int64_t x = (int64_t)(as->mb_bytes - as->mb_posts) + left;
		if (x > 0 && G.mm_mode != UM_SKAS_MM_PTRACE) {
			const uint64_t tot = atomic_fetch_add(&mb_extra_bytes, (uint64_t)x) + (uint64_t)x;
			if (tot <= MB_SEQ_LOG_MAX)
				fprintf(stderr, "skas: stub %d: %lld extra completion bytes over its life (%llu batches, %llu bytes read, %d "
					"left): %llu so far\n", as->pid, (long long)x, (unsigned long long)as->mb_posts,
					(unsigned long long)as->mb_bytes, left, (unsigned long long)tot);
		}
	}
	close(as->done_rd);
	if (um_ip_on)
		um_ip_mbx_unmap(as->mb, MB_FILE_SIZE);
	else
		munmap(as->mb, MB_FILE_SIZE);
	close(as->mb_fd);
rest:
	atomic_fetch_sub_explicit(&al_sh_ents, as->sh_cap, memory_order_relaxed);
	atomic_fetch_sub_explicit(&al_sh_used, as->sh_n, memory_order_relaxed);
	free(as->sh);
	free(as->tk);
	if (as->wpidfd >= 0 && as->wpidfd != as->pidfd)
		close(as->wpidfd);
	pthread_mutex_destroy(&as->lock);
	ht_del(&HA, as->h, as);
	as->magic = 0;
	free(as);
	atomic_fetch_add_explicit(&al_as_final, 1, memory_order_relaxed);
}

static int64_t as_create_real(um_as_t *out)
{
	if (!G.inited || !out)
		return -22;
	struct skas_as *as = calloc(1, sizeof(*as));
	if (!as)
		return -12;
	as->pidfd = -1;
	as->wpidfd = -1;
	as->tk_uffd = as->tk_pm = -1;
	int e = 0, pfd[2] = { -1, -1 };
	as->mb_fd = memfd_create("um-skas-mbox", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	/* requests, results, ring slots (sparse: a ring slot costs its touched pages only). Sealed at its size: the
	   host reads it through a mapping, which must never SIGBUS */
	if (as->mb_fd < 0 || ftruncate(as->mb_fd, MB_FILE_SIZE) < 0 ||
	    fcntl(as->mb_fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0)
		goto fail_errno;
	as->mb = um_ip_on ? um_ip_mbx_map(as->mb_fd, MB_FILE_SIZE) :
	    mmap(NULL, MB_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, as->mb_fd, 0);
	if (as->mb == MAP_FAILED) {
		as->mb = NULL;
		goto fail_errno;
	}
	if (pipe2(pfd, O_CLOEXEC) < 0)
		goto fail_errno;
	pthread_mutex_init(&as->lock, NULL);
	long pid = spawn_stub(as->mb_fd, pfd[1], &as->pidfd);
	close(pfd[1]);
	as->done_rd = pfd[0];
	if (pid < 0) {
		e = (int)-pid;
		goto fail;
	}
	as->pid = (pid_t)pid;
	if (G.run_mode == UM_SKAS_RUN_RING)
		as->wpidfd = as->pidfd >= 0 ? as->pidfd : (int)syscall(SYS_pidfd_open, as->pid, 0);
	as->magic = AS_MAGIC;
	atomic_store(&as->refs, 1);
	atomic_fetch_add_explicit(&al_as_made, 1, memory_order_relaxed);
	as->h = ht_add(&HA, as);
	if (!as->h) {
		as_put(as);
		return -12;
	}

	if (G.mm_mode == UM_SKAS_MM_PTRACE) {
		/* the tracer thread must do the SEIZE itself */
		struct mm_attach_ctx c = { .as = as };
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setstacksize(&at, 256 * 1024);
		e = pthread_create(&as->mmt, &at, mm_tracer_boot, &c);
		pthread_attr_destroy(&at);
		if (e) {
			as_put(as);
			return -skas_e2d(e);
		}
		as->mmt_started = 1;
		futex_wait_change(&c.done, 0, 0);
		if (c.rc) {
			as->mquit = 1;
			as_put(as);
			return -skas_e2d(-c.rc);
		}
	} else {
		/* empty batch: returns once the stub has unmapped the host image, installed its filter and
		   reached its request loop */
		int64_t dummy;
		pthread_mutex_lock(&as->lock);
		int rc = mm_call_mailbox(as, NULL, 0, &dummy);
		pthread_mutex_unlock(&as->lock);
		if (rc) {
			as_put(as);
			return -skas_e2d(-rc);
		}
	}
	*out = as->h;
	return 0;
fail_errno:
	e = errno;
fail:
	if (pfd[0] >= 0) close(pfd[0]);
	if (as->mb && um_ip_on) um_ip_mbx_unmap(as->mb, MB_FILE_SIZE);
	else if (as->mb) munmap(as->mb, MB_FILE_SIZE);
	if (as->mb_fd >= 0) close(as->mb_fd);
	free(as);
	return -skas_e2d(e);
}

static int64_t skas_uthread_destroy(um_uthread_t h);
static void ring_wake_all(struct skas_as *as);
struct skas_ut;
static int64_t skas_uthread_destroy_ptr(struct skas_ut *t);
static void ip_down_check(struct skas_as *as);
static void batch_barrier_wait(struct skas_as *as);  /* see as_batch2 */

#ifdef UM_SKAS_TEST_HOOKS
/* TEST ONLY (um_skas_test_dead_exit_hold): the next ring run whose wait ends without a stub event (as_destroy's
   dead) says so and is held there for hold ms; as_destroy waits for that (up to 1 s) before it reads run_n. Makes
   the order of the vCPU's run_n drop and as_destroy's read deterministic. */
static _Atomic int tdx_hold_ms, tdx_at, tdx_fired;
static void tdx_vcpu(void)
{
	const int ms = atomic_exchange(&tdx_hold_ms, 0);
	if (ms <= 0)
		return;
	atomic_fetch_add(&tdx_fired, 1);
	atomic_store(&tdx_at, 1);
	usleep((useconds_t)ms * 1000);
}
static void tdx_destroy(void)
{
	if (!atomic_load(&tdx_hold_ms) && !atomic_load(&tdx_at))
		return;
	for (int i = 0; i < 1000 && !atomic_load(&tdx_at); i++)
		usleep(1000);
	atomic_store(&tdx_at, 0);
}
#define TDX_VCPU() tdx_vcpu()
#define TDX_DESTROY() tdx_destroy()
#else
#define TDX_VCPU() ((void)0)
#define TDX_DESTROY() ((void)0)
#endif

static int64_t skas_as_destroy(um_as_t h)
{
	struct skas_as *as = as_get(h);
	if (!as) {
		stale_log("as_destroy", h);
		return -22;
	}
	if (atomic_load(&as->batch_in))
		batch_barrier_wait(as);  /* no as_batch2 of this AS is still inside the host */
	ht_del(&HA, h, as);  /* the handle is dead for the caller from here on */
	atomic_fetch_add_explicit(&destroy_calls, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&al_as_gone, 1, memory_order_relaxed);
	struct skas_ut *pre = atomic_exchange(&as->pre, NULL);
	if (pre)
		skas_uthread_destroy_ptr(pre);
	if (as->ip) {
		/* no user thread of it runs user code from here on; the reaper kills the process once no thread of it is in
		   the kernel */
		ip_down_check(as);
		as_put_async(as);
		return 0;
	}
	/* UM_BOOTEXT_STUB_GONE: XNU may free the task's pages as soon as this returns. An ordinary exit does not wait:
	   every stub thread is parked and is never resumed (no uthread_run comes for a destroyed AS). Two abnormal cases
	   wait for the stub's end: a uthread of the task is in user mode right now, or the task was already dead (killed
	   by a path that did not wait) and its stub is not gone yet. */
	const int was_dead = atomic_exchange(&as->dead, 1);
	/* run_n is read before the kill and the wake: a uthread drops it only once its stub thread is stopped in stub code
	   or the stub is gone (ring_run1 waits for the end first when its wait ends on dead), never because of this kill.
	   Dekker with run_enter's increment and dead re-check (all seq_cst). */
	TDX_DESTROY();
	const int running = atomic_load(&as->run_n) != 0;
	as_kill(as);
	ring_wake_all(as);
	const int dead_live = was_dead && !atomic_load(&as->gone);
	if (running)
		atomic_fetch_add(&destroy_running, 1);
	if (dead_live)
		atomic_fetch_add(&destroy_dead, 1);
	if (running || dead_live)
		as_wait_gone(as, 2);
	as_put_async(as);
	return 0;
}

/* ------------------------------------------------------------------ check mode
   XNU_UM_SKAS_CHECK=<bits> (or cfg.check): keep a shadow of every as_* op per address space and
     1: compare it with the stub's /proc/<pid>/maps at every FAULT event and when as_create returns
     2: ... at every uthread_run event
     always (when on): the page holding the `syscall` of a SYSCALL event, and the faulting instruction of a
        data FAULT, must be mapped executable in the shadow (the thread executed it natively)
   Mismatches go to stderr ("skas check: ..."), the first 20 per address space in detail; counters in
   um_skas_get_info(). Debug only: a /proc read per check. */
struct sh_run { uint64_t s, e, pa; uint32_t prot, pad; };

static struct {
	uint32_t mode;
	dev_t pm_dev;
	ino_t pm_ino;
	_Atomic uint64_t checks, mismatches, exec_bad, rsp_unmapped;
	uint32_t inject;                /* XNU_UM_SKAS_FAULTINJ=<n>: drop every n-th unmap op (tests only) */
	_Atomic uint64_t inj_count, injected;
} CK;

static int sh_reserve(struct skas_as *as, uint32_t extra)
{
	if (as->sh_n + extra <= as->sh_cap)
		return 0;
	uint32_t cap = as->sh_cap ? as->sh_cap : 64;
	while (cap < as->sh_n + extra)
		cap *= 2;
	struct sh_run *p = realloc(as->sh, cap * sizeof(*p));
	if (!p)
		return -1;
	as->sh = p;
	atomic_fetch_add_explicit(&al_sh_ents, cap - as->sh_cap, memory_order_relaxed);
	as->sh_cap = cap;
	return 0;
}

/* first run with e > va */
static uint32_t sh_find(const struct skas_as *as, uint64_t va)
{
	uint32_t lo = 0, hi = as->sh_n;
	while (lo < hi) {
		uint32_t m = (lo + hi) / 2;
		if (as->sh[m].e <= va)
			lo = m + 1;
		else
			hi = m;
	}
	return lo;
}

/* split so that a and b are run boundaries; returns the index of the first run inside [a, b) */
static uint32_t sh_split(struct skas_as *as, uint64_t a, uint64_t b)
{
	for (int k = 0; k < 2; k++) {
		uint64_t x = k ? b : a;
		uint32_t i = sh_find(as, x);
		if (i < as->sh_n && as->sh[i].s < x) {
			if (sh_reserve(as, 1))
				return UINT32_MAX;
			memmove(&as->sh[i + 1], &as->sh[i], (as->sh_n - i) * sizeof(*as->sh));
			as->sh_n++;
			as->sh[i + 1].s = x;
			as->sh[i + 1].pa = as->sh[i].pa + (x - as->sh[i].s);
			as->sh[i].e = x;
		}
	}
	return sh_find(as, a);
}

static int pt_kind(uint64_t pa);

/* runs i and i + 1 continue each other (va, pa, prot, same kind of backing): make them one */
static void sh_merge(struct skas_as *as, uint32_t i)
{
	if (i + 1 >= as->sh_n)
		return;
	struct sh_run *x = &as->sh[i], *y = &as->sh[i + 1];
	if (x->e != y->s || x->prot != y->prot || x->pa + (x->e - x->s) != y->pa || pt_kind(x->pa) != pt_kind(y->pa))
		return;
	x->e = y->e;
	memmove(y, y + 1, (as->sh_n - i - 2) * sizeof(*as->sh));
	as->sh_n--;
}

static void sh_apply1(struct skas_as *as, const struct um_as_op *op)
{
	uint64_t a = op->va, b = op->va + op->size;
	uint32_t i = sh_split(as, a, b);
	if (i == UINT32_MAX) {
		as->sh_bad = 1;
		return;
	}
	uint32_t j = i;
	while (j < as->sh_n && as->sh[j].e <= b)
		j++;
	if (op->op == 3) {
		for (uint32_t k = i; k < j; k++)
			as->sh[k].prot = op->prot;
		return;
	}
	if (j > i) {                     /* nothing to drop: no memmove (as->sh may still be NULL, UBSan) */
		memmove(&as->sh[i], &as->sh[j], (as->sh_n - j) * sizeof(*as->sh));
		as->sh_n -= j - i;
	}
	if (op->op == 1) {
		if (sh_reserve(as, 1)) {
			as->sh_bad = 1;
			return;
		}
		memmove(&as->sh[i + 1], &as->sh[i], (as->sh_n - i) * sizeof(*as->sh));
		as->sh[i] = (struct sh_run){ a, b, op->pa, op->prot, 0 };
		as->sh_n++;
		sh_merge(as, i);             /* keeps the shadow about as long as the stub's VMA list */
		if (i)
			sh_merge(as, i - 1);
	}
}

/* every change of sh_n happens in here (split, merge, drop, insert); the census counts the net change */
static void sh_apply(struct skas_as *as, const struct um_as_op *op)
{
	const uint32_t n0 = as->sh_n;
	sh_apply1(as, op);
	if (as->sh_n != n0)
		atomic_fetch_add_explicit(&al_sh_used, (uint64_t)as->sh_n - n0, memory_order_relaxed);
}

static int sh_lookup(struct skas_as *as, uint64_t va, uint32_t *prot)
{
	uint32_t i = sh_find(as, va);
	if (i < as->sh_n && as->sh[i].s <= va) {
		*prot = as->sh[i].prot;
		return 1;
	}
	return 0;
}

/* append (s, e, pa, prot) to a canonical list, merging with the previous run when contiguous */
static void ck_push(struct sh_run *v, uint32_t *n, uint32_t cap, uint64_t s0, uint64_t e, uint64_t pa, uint32_t prot)
{
	if (*n && v[*n - 1].e == s0 && v[*n - 1].prot == prot && v[*n - 1].pa + (v[*n - 1].e - v[*n - 1].s) == pa) {
		v[*n - 1].e = e;
		return;
	}
	if (*n < cap)
		v[(*n)++] = (struct sh_run){ s0, e, pa, prot, 0 };
}

#define CK_FOREIGN 0x80000000u  /* a mapping that is not physmem */

/* compare the shadow with /proc/<pid>/maps below STUB_BASE. Caller holds as->lock. */
static void ck_maps(struct skas_as *as, const char *why, pid_t tid, uint64_t addr)
{
	if (!CK.mode || atomic_load(&as->dead))
		return;
	atomic_fetch_add(&CK.checks, 1);
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/maps", as->pid);
	FILE *f = fopen(path, "re");
	if (!f)
		return;
	uint32_t cap = as->sh_n + 4096, nl = 0, ns = 0;
	struct sh_run *lv = malloc(cap * sizeof(*lv)), *sv = malloc((as->sh_n + 1) * sizeof(*sv));
	char line[512];
	int overflow = 0;
	uint32_t vmas = 0;
	while (lv && sv && fgets(line, sizeof(line), f)) {
		vmas++;
		unsigned long s0, e, off, ino;
		unsigned maj, mnr;
		char perm[8];
		if (sscanf(line, "%lx-%lx %7s %lx %x:%x %lu", &s0, &e, perm, &off, &maj, &mnr, &ino) != 7)
			continue;
		if (s0 >= STUB_BASE)
			continue;
		uint32_t prot = (perm[0] == 'r' ? UM_PROT_READ : 0) | (perm[1] == 'w' ? UM_PROT_WRITE : 0) |
				(perm[2] == 'x' ? UM_PROT_EXEC : 0);
		int pm = perm[3] == 's' && ino == (unsigned long)CK.pm_ino && makedev(maj, mnr) == CK.pm_dev;
		if (nl == cap)
			overflow = 1;
		ck_push(lv, &nl, cap, s0, e, pm ? G.phys_base + off : 0, pm ? prot : prot | CK_FOREIGN);
	}
	fclose(f);
	if (vmas > 60000 && as->ck_reports++ < 20)  /* vm.max_map_count is 65530 by default: munmap/mprotect splits fail */
		fprintf(stderr, "skas check: pid %d has %u VMAs, close to vm.max_map_count; a split munmap/mprotect can fail "
			"with ENOMEM and leave a stale mapping\n", as->pid, vmas);
	if (!lv || !sv || overflow) {
		free(lv);
		free(sv);
		return;
	}
	for (uint32_t i = 0; i < as->sh_n; i++)
		ck_push(sv, &ns, as->sh_n + 1, as->sh[i].s, as->sh[i].e, as->sh[i].pa, as->sh[i].prot);
	int bad = nl != ns;
	for (uint32_t i = 0; !bad && i < nl; i++)
		bad = memcmp(&lv[i], &sv[i], sizeof(lv[i])) != 0;
	if (bad) {
		atomic_fetch_add(&CK.mismatches, 1);
		if (as->ck_reports++ < 20) {
			fprintf(stderr, "skas check: MISMATCH pid %d (%s, tid %d, addr %#lx): host has %u runs, kernel asked for %u\n",
				as->pid, why, tid, (unsigned long)addr, nl, ns);
			/* print the differing runs (merge walk) */
			uint32_t i = 0, j = 0, shown = 0;
			while ((i < nl || j < ns) && shown < 12) {
				if (i < nl && j < ns && !memcmp(&lv[i], &sv[j], sizeof(lv[i]))) { i++; j++; continue; }
				if (j >= ns || (i < nl && lv[i].s < sv[j].s)) {
					fprintf(stderr, "skas check:   host only   [%#lx, %#lx) pa %#lx prot %#x\n", (unsigned long)lv[i].s,
						(unsigned long)lv[i].e, (unsigned long)lv[i].pa, lv[i].prot);
					i++;
				} else if (i >= nl || sv[j].s < lv[i].s) {
					fprintf(stderr, "skas check:   kernel only [%#lx, %#lx) pa %#lx prot %#x\n", (unsigned long)sv[j].s,
						(unsigned long)sv[j].e, (unsigned long)sv[j].pa, sv[j].prot);
					j++;
				} else {
					fprintf(stderr, "skas check:   differ      host [%#lx, %#lx) pa %#lx prot %#x / kernel [%#lx, %#lx) pa %#lx prot %#x\n",
						(unsigned long)lv[i].s, (unsigned long)lv[i].e, (unsigned long)lv[i].pa, lv[i].prot,
						(unsigned long)sv[j].s, (unsigned long)sv[j].e, (unsigned long)sv[j].pa, sv[j].prot);
					i++;
					j++;
				}
				shown++;
			}
		}
	}
	free(lv);
	free(sv);
}

/* a natively executed instruction at va must be mapped executable in the shadow */
static void ck_exec(struct skas_as *as, uint64_t va, const char *why, pid_t tid)
{
	if (!CK.mode || va >= STUB_BASE)
		return;
	pthread_mutex_lock(&as->lock);
	uint32_t prot = 0;
	int ok = sh_lookup(as, va, &prot) && (prot & UM_PROT_EXEC);
	if (!ok) {
		atomic_fetch_add(&CK.exec_bad, 1);
		if (as->ck_reports++ < 20)
			fprintf(stderr, "skas check: %s at %#lx (pid %d tid %d) ran natively but the kernel has %s there\n", why,
				(unsigned long)va, as->pid, tid, prot ? "no exec permission" : "no mapping");
		ck_maps(as, why, tid, va);
	}
	pthread_mutex_unlock(&as->lock);
}

/* ------------------------------------------------------------------ DAX */
static struct {
	uint64_t pa, size;
	um_skas_dax_lookup_t lookup;
	_Atomic uint64_t maps, opens, evicts, errors;
	/* evictions moved off a slot the current batch still names (each one would map the wrong file), early
	   sends (the batch named every slot: its encoded ops went to the stub first), tasks whose table filled, the most
	   file opens in one task */
	_Atomic uint64_t dx1_skips, dx1_sends, full_stubs, max_opens;
	/* map ops that ran over an extent's end into the next extent (split into one mmap per extent), and the
	   batches whose encoded ops filled the op buffer because of it (sent early) */
	_Atomic uint64_t dx3_splits, dx3_sends, dx3_stale;
	um_skas_dax_range_t range;      /* the runtime's range lookup (optional) */
} DX;

/* as->lock held: a new batch for the guard (0 is never current: dx[] starts at gen 0) */
static inline void dx_gen_next(struct skas_as *as)
{
	if (!++as->dx_gen)
		as->dx_gen = 1;
}

void um_skas_set_dax(uint64_t win_pa, uint64_t win_size, um_skas_dax_lookup_t lookup)
{
	DX.pa = win_pa;
	DX.size = lookup ? win_size : 0;
	DX.lookup = lookup;
}

void um_skas_set_dax_range(um_skas_dax_range_t range)
{
	DX.range = range;
}

#include "sysrw_win.h"
static inline int dax_pa(uint64_t pa)
{
	return (DX.size && pa - DX.pa < DX.size) || rwl_pa(pa);
}

/* the file behind a window pa: mem/dax.c, or the patched library pages */
static int dx_lookup(uint64_t pa, uint64_t len, int *fd, uint64_t *foff, uint64_t *id, uint64_t *left)
{
	if (!rwl_pa(pa))
		return DX.lookup ? DX.lookup(pa, len, fd, foff, id, left) : -1;
	*fd = RL.mfd;
	*foff = pa - RWL_PA;
	*id = ~1ull;
	*left = RWL_WIN - *foff;
	return 0;
}

#ifdef UM_SKAS_TEST_HOOKS
static _Atomic uint32_t th_dax_fail;   /* TEST ONLY: DAX opens still to report a bad fd */
void um_skas_test_dax_fail(uint32_t n) { atomic_store(&th_dax_fail, n); }
#endif

/* stub fd for host fd hfd of extent id (as->lock held); -errno on failure. The fd is marked as named by the current
   batch (dx_gen). -EMFILE: the table is full and the current batch names every fd in it (the caller sends
   the ops it encoded so far, starts a new batch generation and asks again) */
static int dax_stub_fd_locked(struct skas_as *as, uint64_t id, int hfd, int *fresh)
{
	for (uint32_t i = 0; i < as->dx_n; i++)
		if (as->dx[i].id == id) {
			as->dx[i].gen = as->dx_gen;
			return as->dx[i].fd;
		}
	if (fresh)
		*fresh = 1;
	uint64_t ops[2][7];
	int64_t res[2] = { 0, 0 };
	uint32_t n = 0, slot = as->dx_n;
	if (as->dx_n == SKAS_DAX_FDS) {
		slot = as->dx_hand % SKAS_DAX_FDS;
		if (as->dx[slot].gen == as->dx_gen) {
			/* an op of this batch, not sent yet, names that fd: take the next slot it does not name */
			uint32_t k = 0;
			while (as->dx[slot].gen == as->dx_gen && ++k < SKAS_DAX_FDS)
				slot = (slot + 1) % SKAS_DAX_FDS;
			if (as->dx[slot].gen == as->dx_gen)
				return -EMFILE;
			if (!atomic_fetch_add(&DX.dx1_skips, 1))
				fprintf(stderr, "skas: dax: stub %d: a DAX fd eviction skipped an fd still named by an unsent op of the same "
					"batch (counted from now on; before this fix that op mapped the wrong file)\n", as->pid);
		}
		as->dx_hand = slot + 1;
		memset(ops[n], 0, sizeof(ops[n]));
		ops[n][0] = SYS_close;
		ops[n][1] = (uint64_t)as->dx[slot].fd;
		n++;
		atomic_fetch_add(&DX.evicts, 1);
	}
	char *path = (char *)as->mb + MB_PATH;
	int l = snprintf(path, 0x1000 - MB_PATH, "/proc/%d/fd/%d", (int)getpid(), hfd);
	if (l <= 0 || l >= 0x1000 - MB_PATH)
		return -ENAMETOOLONG;
	memset(ops[n], 0, sizeof(ops[n]));
	ops[n][0] = SYS_openat;
	ops[n][1] = (uint64_t)(int64_t)AT_FDCWD;
	ops[n][2] = STUB_BASE + STUB_REQ_OFF + MB_PATH;
	ops[n][3] = O_RDONLY | O_CLOEXEC;
	n++;
	int r = mm_call_locked(as, (const uint64_t (*)[7])ops, n, res);
	if (n == 2 && slot < as->dx_n)
		as->dx[slot].id = 0;     /* closed, whatever the open did */
	/* the fd number comes back through the task-writable result page: a forged one could name the stub's RAM
	   memfd (STUB_FD_PHYSMEM) and map guest-physical memory into the task. Accept it only if the stub's fd
	   table really has this file there (same device and inode; the table is stable: only the mm thread, on the
	   host's orders, opens or closes fds). Any failure here is the stub's, so not the kernel's: kill the task. */
	int sfd = (r || res[n - 1] < 0) ? -1 : (int)res[n - 1];
	if (sfd >= 0) {
		struct stat hs, ss;
		char pp[64];
		snprintf(pp, sizeof(pp), "/proc/%d/fd/%d", (int)as->pid, sfd);
		if (res[n - 1] > INT32_MAX || fstat(hfd, &hs) < 0 || stat(pp, &ss) < 0 ||
		    hs.st_dev != ss.st_dev || hs.st_ino != ss.st_ino)
			sfd = -1;
	}
#ifdef UM_SKAS_TEST_HOOKS
	if (sfd >= 0) {                    /* TEST ONLY: um_skas_test_dax_fail */
		uint32_t f = atomic_load(&th_dax_fail);
		while (f && !atomic_compare_exchange_weak(&th_dax_fail, &f, f - 1))
			;
		if (f)
			sfd = -1;
	}
#endif
	if (sfd < 0) {
		atomic_fetch_add(&DX.errors, 1);
		if (r != -ESRCH) {
			static _Atomic int logged;
			if (atomic_fetch_add(&logged, 1) < 20)
				fprintf(stderr, "skas: DAX open in stub %d failed or returned a bad fd (r %d, res %lld): task killed\n",
					as->pid, r, (long long)res[n - 1]);
			atomic_store(&as->dead, 1);
			as_kill(as);
		}
		return -ESRCH;
	}
	as->dx[slot].id = id;
	as->dx[slot].fd = sfd;
	as->dx[slot].gen = as->dx_gen;
	if (slot == as->dx_n && ++as->dx_n == SKAS_DAX_FDS)
		atomic_fetch_add(&DX.full_stubs, 1);
	atomic_fetch_add(&DX.opens, 1);
	const uint64_t no = ++as->dx_opens;
	for (uint64_t mx = atomic_load(&DX.max_opens); no > mx && !atomic_compare_exchange_weak(&DX.max_opens, &mx, no);)
		;
	return sfd;
}

/* ------------------------------------------------------------------ slide window */
static struct {
	uint64_t pa, size, off;
	_Atomic uint64_t maps;
} SW;

void um_skas_set_slide(uint64_t win_pa, uint64_t win_size, uint64_t memfd_off)
{
	SW.pa = win_pa;
	SW.size = win_size;
	SW.off = memfd_off;
}

static inline int slide_pa(uint64_t pa)
{
	return SW.size && pa - SW.pa < SW.size;
}

/* encode an op 1 on a slide-window pa: the RAM memfd at the window's offset; shared pages, never writable */
static int slide_encode(const struct um_as_op *op, uint64_t raw[7])
{
	if (op->prot & UM_PROT_WRITE)
		return -EACCES;
	if ((op->va | op->size | op->pa) & (G.page_size - 1) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_EXEC)) ||
	    op->size > SW.size - (op->pa - SW.pa))
		return -EINVAL;
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
	raw[4] = MAP_SHARED | MAP_FIXED; raw[5] = STUB_FD_PHYSMEM; raw[6] = SW.off + (op->pa - SW.pa);
	atomic_fetch_add(&SW.maps, 1);
	return 0;
}

void um_skas_set_gpu(uint64_t win_pa, uint64_t win_size, int memfd)
{
	if (G.inited) {
		fprintf(stderr, "skas: um_skas_set_gpu after um_skas_install: ignored (the zygote has no GPU fd)\n");
		return;
	}
	GW.pa = win_pa;
	GW.size = memfd >= 0 ? win_size : 0;
	GW.fd = memfd >= 0 && win_size ? memfd : -1;
}

static inline int gpu_pa(uint64_t pa)
{
	return GW.size && pa - GW.pa < GW.size;
}

/* encode an op 1 on a GPU-window pa: the GPU memfd (STUB_FD_GPU) at pa - GW.pa; read/write, never executable */
static int gpu_encode(const struct um_as_op *op, uint64_t raw[7])
{
	if ((op->va | op->size | op->pa) & (G.page_size - 1) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_WRITE)) ||
	    op->size > GW.size - (op->pa - GW.pa))
		return -EINVAL;
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
	raw[4] = MAP_SHARED | MAP_FIXED; raw[5] = STUB_FD_GPU; raw[6] = op->pa - GW.pa;
	atomic_fetch_add(&GW.maps, 1);
	return 0;
}

void um_skas_set_pcimem(uint64_t win_pa, uint64_t win_size, int memfd)
{
	if (G.inited) {
		fprintf(stderr, "skas: um_skas_set_pcimem after um_skas_install: ignored (the zygote has no PCI memory fd)\n");
		return;
	}
	PW.pa = win_pa;
	PW.size = memfd >= 0 ? win_size : 0;
	PW.fd = memfd >= 0 && win_size ? memfd : -1;
}

static inline int pci_pa(uint64_t pa)
{
	return PW.size && pa - PW.pa < PW.size;
}

/* encode an op 1 on a PCI-window pa: the slot device's memfd (STUB_FD_PCI) at pa - PW.pa; read/write, never
   executable. A later protect (op 3) names only the va, and fast mode keeps no list of runs: there only the kernel stops a
   protect to execute. */
static int pci_encode(const struct um_as_op *op, uint64_t raw[7])
{
	if ((op->va | op->size | op->pa) & (G.page_size - 1) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_WRITE)) ||
	    op->size > PW.size - (op->pa - PW.pa))
		return -EINVAL;
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
	raw[4] = MAP_SHARED | MAP_FIXED; raw[5] = STUB_FD_PCI; raw[6] = op->pa - PW.pa;
	atomic_fetch_add(&PW.maps, 1);
	return 0;
}

/* ------------------------------------------------------------------ page-table trim (state; code below) */
void um_skas_set_native(uint64_t win_pa, uint64_t win_size, int memfd)
{
	if (G.inited) {
		fprintf(stderr, "skas: um_skas_set_native after um_skas_install: ignored (the zygote has no native fd)\n");
		return;
	}
	NW.pa = win_pa;
	NW.size = memfd >= 0 ? win_size : 0;
	NW.fd = memfd >= 0 && win_size ? memfd : -1;
}

static inline int nat_pa(uint64_t pa)
{
	return NW.size && pa - NW.pa < NW.size;
}

/* encode an op 1 on a native-window pa: the native memfd (STUB_FD_NAT) at pa - NW.pa; any prot (anonymous memory
   the kernel handed to the task: text from a JIT, stacks, heap) */
static int nat_encode(const struct um_as_op *op, uint64_t raw[7])
{
	if ((op->va | op->size | op->pa) & (G.page_size - 1) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_WRITE | UM_PROT_EXEC)) ||
	    op->size > NW.size - (op->pa - NW.pa))
		return -EINVAL;
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
	raw[4] = MAP_SHARED | MAP_FIXED; raw[5] = STUB_FD_NAT; raw[6] = op->pa - NW.pa;
	atomic_fetch_add(&NW.maps, 1);
	return 0;
}

/* ------------------------------------------------------------------ host-owned private memory (prototype) */
static _Atomic uint64_t ho_maps, ho_map_pg, ho_takes, ho_take_pg, ho_take_empty, ho_take_far, ho_take_cy;
static inline int hosted_pa(uint64_t pa)
{
	return pa >= UM_HOSTED_PA && !(pa & UM_FS_PA);
}

/* ------------------------------------------------------------------ shared unsigned files (prototype) */
static inline int fs_pa(uint64_t pa)
{
	return (pa & UM_FS_PA) != 0;
}
static struct { int fd, known; char id[48]; } fs_slot[UM_FS_SLOTS];     /* fd 0: free (an fd here is >= 64); id: "dev ino" as in /proc/PID/maps */
static pthread_mutex_t fs_lk = PTHREAD_MUTEX_INITIALIZER;
static uint32_t fs_hint;
static _Atomic uint64_t fs_maps_n, fs_map_pg;
int64_t um_hostfs_fs_open(um_hfd_t f, uint32_t write, uint32_t *copied) __attribute__((weak));

/* encode an op 1 on a file slot: the file itself, shared or private; read/write, never executable. The caller keeps the slot open */
static int fs_encode(const struct skas_as *as, const struct um_as_op *op, uint64_t raw[7])
{
	const uint64_t c = op->pa & ~(UM_FS_PA | UM_FS_PRIV), off = c & ((1ull << UM_FS_SLOT_SHIFT) - 1), s = c >> UM_FS_SLOT_SHIFT;
	if (!as->ip || s >= UM_FS_SLOTS || ((op->va | op->size | off) & (G.page_size - 1)) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_WRITE)) || off + op->size > 1ull << UM_FS_SLOT_SHIFT)
		return -EINVAL;
	const int fd = __atomic_load_n(&fs_slot[s].fd, __ATOMIC_ACQUIRE);
	if (!fd)
		return -EBADF;
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
	raw[4] = ((op->pa & UM_FS_PRIV) ? MAP_PRIVATE | MAP_NORESERVE : MAP_SHARED) | MAP_FIXED; raw[5] = (uint64_t)fd | (1ull << 40) /* IP_HFD */; raw[6] = off;
	atomic_fetch_add_explicit(&fs_maps_n, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&fs_map_pg, op->size >> 12, memory_order_relaxed);
	return 0;
}

/* encode an op 1 on a cookie: private anonymous memory of the in-process task itself; read/write, never executable */
static int hosted_encode(const struct skas_as *as, const struct um_as_op *op, uint64_t raw[7])
{
	if (!as->ip || ((op->va | op->size | op->pa) & (G.page_size - 1)) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_WRITE)))
		return -EINVAL;
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
	raw[4] = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE; raw[5] = ~0ull;
	atomic_fetch_add_explicit(&ho_maps, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&ho_map_pg, op->size >> 12, memory_order_relaxed);
	return 0;
}

enum { PK_RAM, PK_DAX, PK_SLIDE, PK_GPU, PK_NAT, PK_PCI };
static int pt_kind(uint64_t pa)
{
	return pci_pa(pa) ? PK_PCI : nat_pa(pa) ? PK_NAT : gpu_pa(pa) ? PK_GPU : slide_pa(pa) ? PK_SLIDE :
	    dax_pa(pa) ? PK_DAX : PK_RAM;
}

static struct {
	int on;
	uint64_t period_ns;
	uint32_t idle_passes;           /* idle trim-thread passes before a task is trimmed */
	uint32_t ev_passes;             /* idle passes before a task is evicted (0: eviction off) */
	pthread_t thr;
	_Atomic uint64_t trims, busy, runs, skipped, bytes, ops, ns, errors, press_passes;
	_Atomic uint64_t evicts, ev_runs, restores, restore_ns, restore_max_ns, restore_errors, sh_only_ops;
	_Atomic int press_seen;
} PT;

static void pt_restore_locked(struct skas_as *as);   /* (below) */

/* as->lock held: record an op the stub is going to apply (trim mode; check mode has its own) */
static void pt_note(struct skas_as *as, const struct um_as_op *op)
{
	sh_apply(as, op);
	if (op->op == 1)
		atomic_fetch_add_explicit(&as->map_gen, 1, memory_order_relaxed);
}

#define IP_HFD (1ull << 40)      /* inproc: a host fd number, not a stub fd */
/* DAX map ops (op 1 on a window pa): one mmap of the host file in the stub per extent the range lies in. the
   kernel's pmap queue merges map ops whose va and pa are both contiguous (umq_push), and the host lays extents out
   first-fit at 2 MiB, so the last page of one file and the first pages of another mapped right after it in the task can
   come as one op (64 pages from the last page of a 2 MiB chunk, both extents live). Every page of it
   is a valid window page. The whole range is resolved first, under the same as->lock hold that encodes it: a pa in no
   extent anywhere in it is -EINVAL with nothing encoded. Every part keeps the op's protection. A part's mmap
   that fails in the stub kills the task like any stub op error (stub_op_error), so no part stays mapped in a task XNU
   still runs while it believes the range unmapped. */
#define DX3_MAXP 16     /* parts resolved in one go (a range over more extents is resolved again from where it got) */

/* the op itself: read-only, page-aligned, below the stub */
static int dax_check_op(const struct um_as_op *op)
{
	if (op->prot & UM_PROT_WRITE)
		return -EACCES;          /* window pages are read-only */
	if ((op->va | op->size | op->pa) & (G.page_size - 1) || !op->size || op->va >= STUB_BASE ||
	    op->size > STUB_BASE - op->va || (op->prot & ~(UM_PROT_READ | UM_PROT_EXEC)))
		return -EINVAL;
	return 0;
}

/* the extents [pa, pa+size) runs through, in order: parts 1..max, -1 if a page is in no extent, -2 if it needs
   more than max parts (p[] then holds the first max). With the runtime's range callback all parts come from one look
   at its extent table; the patched library window (one file) and a runtime without it take one lookup per part. */
static int dx_parts(uint64_t pa, uint64_t size, struct um_skas_dax_part *p, uint32_t max)
{
	int n;
	if (DX.range && !rwl_pa(pa)) {
		n = DX.range(pa, size, p, max);
	} else {
		n = 0;
		for (uint64_t at = 0; at < size;) {
			int fd;
			uint64_t foff, id, left;
			if (dx_lookup(pa + at, G.page_size, &fd, &foff, &id, &left) || !left)
				return -1;
			if ((uint32_t)n == max)
				return -2;
			const uint64_t k = left < size - at ? left : size - at;
			p[n++] = (struct um_skas_dax_part){ .id = id, .foff = foff, .len = k, .fd = fd };
			at += k;
		}
	}
	const int got = n == -2 ? (int)max : n;
	for (int i = 0; i < got; i++)
		if (!p[i].len || ((p[i].len | p[i].foff) & (G.page_size - 1)))
			return -1;
	return n;
}

/* the whole of [pa, pa+size) lies in extents (only asked for a range over more than DX3_MAXP of them) */
static int dx_covered(uint64_t pa, uint64_t size)
{
	struct um_skas_dax_part p[DX3_MAXP];
	while (size) {
		const int k = dx_parts(pa, size, p, DX3_MAXP);
		if (k == -1)
			return 0;
		for (uint32_t i = 0; i < (k == -2 ? DX3_MAXP : (uint32_t)k); i++) {
			pa += p[i].len;
			size -= p[i].len;
		}
	}
	return 1;
}

/* encode one part of a DAX map op 1 (as->lock held, the same hold that resolved the part): mmap of the part's host
   file in the stub at va, with the op's protection. A stub fd opened just now (not cached) is checked against the
   extent table again: the open went through the host fd number, and an extent that went back to the host in the
   meantime could have let that number name another file. Then nothing is mapped (-EINVAL) and the stub fd is not kept
   for the extent. A cached stub fd is the extent's own file (ids are never reused). */
static int dax_encode_part(struct skas_as *as, uint64_t va, uint64_t pa, int prot, const struct um_skas_dax_part *p,
			   uint64_t raw[7])
{
	int fresh = 0;
	const int sfd = as->ip ? p->fd : dax_stub_fd_locked(as, p->id, p->fd, &fresh);
	if (sfd < 0)
		return sfd;
	if (fresh) {
		int fd;
		uint64_t foff, id, left;
		if (dx_lookup(pa, p->len, &fd, &foff, &id, &left) || id != p->id || fd != p->fd || foff != p->foff) {
			for (uint32_t i = 0; i < as->dx_n; i++)
				if (as->dx[i].id == p->id)
					as->dx[i].id = 0;       /* the stub fd stays open until its slot is evicted */
			if (!atomic_fetch_add(&DX.dx3_stale, 1))
				fprintf(stderr, "skas: dax: stub %d: a DAX extent went away while its file was opened in the stub: "
					"not mapped (counted from now on)\n", as->pid);
			return -EINVAL;
		}
	}
	memset(raw, 0, 7 * sizeof(uint64_t));
	raw[0] = SYS_mmap; raw[1] = va; raw[2] = p->len; raw[3] = (uint64_t)prot;
	raw[4] = MAP_SHARED | MAP_FIXED; raw[5] = (uint64_t)sfd | (as->ip ? IP_HFD : 0); raw[6] = p->foff;
	atomic_fetch_add(&DX.maps, 1);
	return 0;
}

static void encode_op(const struct um_as_op *op, uint64_t raw[7])
{
	memset(raw, 0, 7 * sizeof(uint64_t));
	switch (op->op) {
	case 1:
		raw[0] = SYS_mmap; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
		raw[4] = MAP_SHARED | MAP_FIXED; raw[5] = STUB_FD_PHYSMEM; raw[6] = op->pa - G.phys_base;
		break;
	case 2:
		raw[0] = SYS_munmap; raw[1] = op->va; raw[2] = op->size;
		break;
	case 3:
		raw[0] = SYS_mprotect; raw[1] = op->va; raw[2] = op->size; raw[3] = op->prot;
		break;
	}
}

/* mmap ops merged into the previous one of the same batch (contiguous va and file offset, same fd/prot/flags) */
static _Atomic uint64_t g_coalesced;

/* raw[m] continues raw[m - 1] (both mmaps): extend raw[m - 1] instead. One mmap call, and one VMA even where Linux
   would not merge (an overlayfs file swaps vm_file to the real file, so later adjacent mmaps never merge) */
static int coalesce(uint64_t (*raw)[7], uint32_t m)
{
	uint64_t *a = raw[m - 1], *b = raw[m];
	if (a[0] != SYS_mmap || b[0] != SYS_mmap || a[3] != b[3] || a[4] != b[4] || a[5] != b[5] ||
	    a[1] + a[2] != b[1] || a[6] + a[2] != b[6])
		return 0;
	a[2] += b[2];
	atomic_fetch_add(&g_coalesced, 1);
	return 1;
}

/* ------------------------------------------------------------------ write tracking of a guest-RAM window
   The display registers its VRAM (um_phys_track) and asks each frame which of its pages were written since the last
   call (um_phys_dirty_pages): WindowServer draws into its own mapping of VRAM, so nothing in the kernel sees those
   writes. Per task, as_batch records here which VA runs map the window (tk_note_locked, as->lock held: the ops as
   the kernel asked for them, before the stub applies them). The tracker (the display's vsync thread) then
   - once per task: has the stub call userfaultfd(2) (one mailbox op; the only syscall this adds to the mm filter),
     takes the fd with pidfd_getfd and closes the stub's copy; every ioctl below runs in the host (a userfaultfd acts
     on the mm that created it)
   - arms each new run: UFFDIO_REGISTER(MODE_WP) + UFFDIO_WRITEPROTECT, in WP_ASYNC mode: a write to a protected page
     is resolved by the kernel itself (no message, no stop: a minor fault in the writer, once per page per frame)
     and the page is marked written; the whole run counts as written once (writes before the arm)
   - scans each armed run: PAGEMAP_SCAN on /proc/<stub>/pagemap with PM_SCAN_WP_MATCHING (returns the written pages
     and protects them again, atomically) and PM_SCAN_CHECK_WPASYNC: a VMA of the run that is not registered (the
     mapping was replaced, also by a page-table trim or an eviction restore, or a deferred op landed after the arm)
     fails the scan with EPERM, and the run is armed again and counts as written. So a write is never lost; at
     worst a run is reported whole once more.
   Writes by the host process itself (the kernel's video console) are not seen: the display keeps a slow hash pass
   for those. Cost (wptest, 6.12): scan of an idle 8 MiB window 7-25 us, arm 20 us. */
#define TK_RUNS 64
struct tk_run { uint64_t va, pa, len; uint32_t armed, pad; };

static struct {
	_Atomic uint64_t pa, size;               /* the window, page-aligned (size 0: off) */
	pthread_mutex_t lk;                      /* the tracker (um_phys_dirty_pages callers) */
	struct skas_as *_Atomic pending;         /* tasks with a first run, pushed by as_batch (with a reference) */
	struct skas_as **as;                     /* tracked tasks, a reference each (under lk) */
	uint32_t n, cap;
	int off;                                 /* userfaultfd unusable: tracking stays off */
	_Atomic uint64_t calls, scans, scan_ns, pages, arms, rearms, errors, overflows;
} TK = { .lk = PTHREAD_MUTEX_INITIALIZER };

int um_phys_track(uint64_t pa, uint64_t len)
{
	uint64_t pg = G.page_size ? G.page_size : 4096, a = pa & ~(pg - 1), e = (pa + len + pg - 1) & ~(pg - 1);
	if (!len || e <= a)
		return -EINVAL;
	if (atomic_load(&TK.size))
		return -EBUSY;                       /* one window, set once (before any task maps it) */
	atomic_store(&TK.pa, a);
	atomic_store(&TK.size, e - a);
	return 0;
}

/* as->lock held: forget [va, va + size) (MAP_FIXED or munmap replace whatever was mapped there) */
static void tk_cut_locked(struct skas_as *as, uint64_t va, uint64_t size)
{
	uint64_t e = va + size;
	for (uint32_t i = 0; i < as->tk_n; i++) {
		struct tk_run *r = &as->tk[i];
		uint64_t re = r->va + r->len;
		if (re <= va || r->va >= e)
			continue;
		if (r->va < va && re > e) {          /* hole in the middle: split (both halves keep their arm) */
			if (as->tk_n == TK_RUNS) {
				as->tk_over = 1;
				atomic_fetch_add(&TK.overflows, 1);
				r->len = va - r->va;
				continue;
			}
			struct tk_run *t = &as->tk[as->tk_n++];
			*t = *r;
			t->va = e;
			t->pa = r->pa + (e - r->va);
			t->len = re - e;
			r->len = va - r->va;
		} else if (r->va < va) {
			r->len = va - r->va;
		} else if (re > e) {
			r->pa += e - r->va;
			r->len = re - e;
			r->va = e;
		} else {
			as->tk[i--] = as->tk[--as->tk_n];
		}
	}
}

/* as->lock held: a valid op of as_batch, before it reaches the stub */
static void tk_note_locked(struct skas_as *as, const struct um_as_op *op)
{
	uint64_t wsz = atomic_load_explicit(&TK.size, memory_order_relaxed);
	if (!wsz || (op->op != 1 && op->op != 2))
		return;
	uint64_t wpa = atomic_load_explicit(&TK.pa, memory_order_relaxed);
	int in = op->op == 1 && op->pa < wpa + wsz && op->pa + op->size > wpa;
	if (!in && !as->tk_n)
		return;
	tk_cut_locked(as, op->va, op->size);
	if (!in)
		return;
	uint64_t a = op->pa > wpa ? op->pa : wpa, e = op->pa + op->size < wpa + wsz ? op->pa + op->size : wpa + wsz;
	uint64_t va = op->va + (a - op->pa);
	if (!as->tk && !(as->tk = calloc(TK_RUNS, sizeof(*as->tk)))) {
		as->tk_over = 1;
		return;
	}
	for (uint32_t i = 0; i < as->tk_n; i++) {
		struct tk_run *r = &as->tk[i];
		if (r->va + r->len == va && r->pa + r->len == a) {   /* page by page faults: one run */
			r->len += e - a;
			r->armed = 0;
			goto listed;
		}
		if (va + (e - a) == r->va && e == r->pa) {
			r->va = va;
			r->pa = a;
			r->len += e - a;
			r->armed = 0;
			goto listed;
		}
	}
	if (as->tk_n == TK_RUNS) {
		as->tk_over = 1;                    /* the tracker falls back to the display's hash scan */
		atomic_fetch_add(&TK.overflows, 1);
		return;
	}
	as->tk[as->tk_n++] = (struct tk_run){ va, a, e - a, 0, 0 };
listed:
	if (!as->tk_listed) {
		as->tk_listed = 1;
		atomic_fetch_add(&as->refs, 1);
		struct skas_as *h = atomic_load(&TK.pending);
		do
			as->tk_next = h;
		while (!atomic_compare_exchange_weak(&TK.pending, &h, as));
	}
}

/* userfaultfds in the stub's fd table (fd >= 0: is that one a userfaultfd, 1/0); -1: /proc does not tell */
static int stub_uffd_count(pid_t pid, int fd)
{
	char p[48], l[320], t[64];
	snprintf(p, sizeof p, "/proc/%d/fd", (int)pid);
	DIR *d = fd < 0 ? opendir(p) : NULL;
	if (fd < 0 && !d)
		return -1;
	int n = 0;
	for (struct dirent *de = d ? readdir(d) : NULL; fd >= 0 || de; de = d ? readdir(d) : NULL) {
		if (fd >= 0)
			snprintf(l, sizeof l, "%s/%d", p, fd);
		else if (de->d_name[0] == '.')
			continue;
		else
			snprintf(l, sizeof l, "%s/%s", p, de->d_name);
		ssize_t k = readlink(l, t, sizeof t - 1);
		if (k > 0) {
			t[k] = 0;
			n += !strcmp(t, "anon_inode:[userfaultfd]");
		} else if (fd >= 0 && errno != ENOENT) {
			n = -1;
		}
		if (fd >= 0)
			break;
	}
	if (d)
		closedir(d);
	return n;
}

/* as->lock held (tracker): the host's copy of a userfaultfd of the stub, and its pagemap. The fd number comes back
   through the task-writable result page, so it is checked like a DAX open result: it must be a userfaultfd of the
   stub before the host takes it, and afterwards the stub must hold none. Otherwise the result was forged: the task
   is killed (-ESRCH: the tracker drops it, tracking stays on for the others). */
static int tk_open_locked(struct skas_as *as)
{
	const uint64_t mk[1][7] = { { SYS_userfaultfd, UFFD_STUB_FLAGS } };   /* the only flags the mm filter allows */
	int64_t res[1] = { 0 };
	int r = mm_call_locked(as, mk, 1, res);
	if (r && r != -ESRCH && !atomic_load(&as->dead) && !as->ip && stub_uffd_count(as->pid, -1) > 0) {
		/* the stub has a userfaultfd but reported an error: forged, and the fd would stay behind */
		fprintf(stderr, "skas: write tracking: stub %d: userfaultfd reported %d but the stub holds one: task killed\n",
			(int)as->pid, r);
		atomic_fetch_add(&G_stub_op_kills, 1);
		atomic_store(&as->dead, 1);
		as_kill(as);
		return -ESRCH;
	}
	if (r)
		return r;
	int fd = res[0] >= 0 && res[0] < (1 << 20) ? (int)res[0] : -1;
	int u, e;
	if (as->ip) {   /* in-process: one descriptor table for this process and all guest processes, so it is ours already */
		if (fd < 0 || stub_uffd_count(getpid(), fd) != 1)
			return -EPROTO;
		u = fd;
		goto have;
	}
	int pfd = as->wpidfd >= 0 ? as->wpidfd : as->pidfd, own = -1;
	if (pfd < 0)
		pfd = own = (int)syscall(SYS_pidfd_open, as->pid, 0);
	int c1 = fd >= 0 ? stub_uffd_count(as->pid, fd) : 0, ok = c1 == 1;
	u = pfd < 0 || !ok ? -1 : (int)syscall(SYS_pidfd_getfd, pfd, fd, 0);
	e = u < 0 ? (ok ? errno : EPROTO) : 0;
	if (ok) {
		const uint64_t cl[1][7] = { { SYS_close, (uint64_t)fd } };
		int64_t cres[1];
		mm_call_locked(as, cl, 1, cres);
	}
	if (own >= 0)
		close(own);
	int c2 = c1 < 0 ? 0 : stub_uffd_count(as->pid, -1);
	if (atomic_load(&as->dead) || c1 < 0 || c2 < 0) {      /* gone, or /proc cannot tell: no tracking here */
		if (u >= 0)
			close(u);
		return atomic_load(&as->dead) ? -ESRCH : -EACCES;
	}
	if (!ok || c2 != 0) {
		fprintf(stderr, "skas: write tracking: stub %d: userfaultfd result %lld %s: task killed\n", (int)as->pid,
			(long long)res[0], ok ? "but the stub still holds a userfaultfd" : "is not a userfaultfd of the stub");
		if (u >= 0)
			close(u);
		atomic_fetch_add(&G_stub_op_kills, 1);
		atomic_store(&as->dead, 1);
		as_kill(as);
		return -ESRCH;
	}
	if (u < 0)
		return -e;
have:;
	struct uffdio_api api = { .api = UFFD_API,
	                          .features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_HUGETLBFS_SHMEM | UFFD_FEATURE_WP_UNPOPULATED };
	char path[48];
	snprintf(path, sizeof path, "/proc/%d/pagemap", (int)as->pid);
	int pm = -1;
	if (ioctl(u, UFFDIO_API, &api) || !(api.features & UFFD_FEATURE_WP_ASYNC) ||
	    (pm = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		e = errno ? errno : ENOTSUP;
		close(u);
		return -e;
	}
	as->tk_uffd = u;
	as->tk_pm = pm;
	return 0;
}

static int tk_arm(int u, const struct tk_run *r)
{
	struct uffdio_register reg = { .range = { r->va, r->len }, .mode = UFFDIO_REGISTER_MODE_WP };
	struct uffdio_writeprotect wp = { .range = { r->va, r->len }, .mode = UFFDIO_WRITEPROTECT_MODE_WP };
	if (UM_IP_LK(LK_UFFD, 0, ioctl(u, UFFDIO_REGISTER, &reg)) || UM_IP_LK(LK_UFFD, 0, ioctl(u, UFFDIO_WRITEPROTECT, &wp)))
		return -errno;
	return 0;
}

struct tk_out { uint64_t pa, len; void (*cb)(void *, uint64_t, uint64_t); void *arg; };

static void tk_report(const struct tk_out *o, uint64_t pa, uint64_t len)
{
	uint64_t a = pa > o->pa ? pa : o->pa, e = pa + len < o->pa + o->len ? pa + len : o->pa + o->len;
	if (a < e)
		o->cb(o->arg, a, e - a);
}

/* written pages of an armed run since its last scan (protected again); -EPERM: a VMA of it is not armed */
static int tk_scan(int pm, const struct tk_run *r, const struct tk_out *o)
{
	struct page_region v[32];
	uint64_t s = r->va, e = r->va + r->len;
	while (s < e) {
		struct pm_scan_arg a = { .size = sizeof(a), .flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC,
		                         .start = s, .end = e, .vec = (uintptr_t)v, .vec_len = 32,
		                         .category_mask = PAGE_IS_WRITTEN, .return_mask = PAGE_IS_WRITTEN };
		long n = UM_IP_LK(LK_SCAN, 0, ioctl(pm, PAGEMAP_SCAN, &a));
		if (n < 0)
			return -errno;
		for (long i = 0; i < n; i++) {
			atomic_fetch_add_explicit(&TK.pages, (v[i].end - v[i].start) / 4096, memory_order_relaxed);
			tk_report(o, r->pa + (v[i].start - r->va), v[i].end - v[i].start);
		}
		if (a.walk_end <= s || n < 32)
			break;
		s = a.walk_end;
	}
	return 0;
}

static void tk_mark_armed(struct skas_as *as, const struct tk_run *r)
{
	pthread_mutex_lock(&as->lock);
	for (uint32_t i = 0; i < as->tk_n; i++)
		if (as->tk[i].va == r->va && as->tk[i].pa == r->pa && as->tk[i].len == r->len)
			as->tk[i].armed = 1;
	pthread_mutex_unlock(&as->lock);
}

static void tk_drop(uint32_t i)
{
	struct skas_as *as = TK.as[i];
	if (as->tk_uffd >= 0)
		close(as->tk_uffd);
	if (as->tk_pm >= 0)
		close(as->tk_pm);
	as->tk_uffd = as->tk_pm = -1;
	TK.as[i] = TK.as[--TK.n];
	as_put_async(as);
}

/* written byte runs of [pa, pa + len) (guest physical, inside the window) since the last call, through cb.
   0: exact (every task mapping the window is tracked); < 0: not exact now, the caller scans itself
   (-ENOENT: no task maps the window; -E2BIG: a task has too many runs; -EOPNOTSUPP: a task has no userfaultfd; -ENODEV: off) */
int um_phys_dirty_pages(uint64_t pa, uint64_t len, void (*cb)(void *arg, uint64_t pa, uint64_t len), void *arg)
{
	if (!atomic_load(&TK.size) || TK.off || !cb)
		return -ENODEV;
	uint64_t t0 = mono_ns();
	struct tk_out o = { pa, len, cb, arg };
	int rc = 0;
	pthread_mutex_lock(&TK.lk);
	atomic_fetch_add_explicit(&TK.calls, 1, memory_order_relaxed);
	for (struct skas_as *p = atomic_exchange(&TK.pending, NULL), *nx; p; p = nx) {
		nx = p->tk_next;
		if (TK.n == TK.cap) {
			uint32_t c = TK.cap ? TK.cap * 2 : 16;
			struct skas_as **q = realloc(TK.as, c * sizeof(*q));
			if (!q) {
				as_put_async(p);            /* never tracked again: report not exact from now on */
				TK.off = 1;
				continue;
			}
			TK.as = q;
			TK.cap = c;
		}
		TK.as[TK.n++] = p;
	}
	struct tk_run runs[TK_RUNS];
	uint32_t live = 0;
	for (uint32_t i = 0; i < TK.n && !TK.off; i++) {
		struct skas_as *as = TK.as[i];
		pthread_mutex_lock(&as->lock);
		int dead = atomic_load(&as->dead), r = 0;
		if (!dead && as->tk_uffd < 0 && !as->tk_bad && (r = tk_open_locked(as)) < 0 && r != -ESRCH) {
			/* per task, never global: the result comes through the task-writable result page, so a task could forge
			   an error; all it gets is "not exact" (the display scans) while it maps the window, as with -E2BIG */
			static _Atomic int logged;
			if (atomic_fetch_add(&logged, 1) < 4)
				fprintf(stderr, "skas: write tracking: no write tracking for stub %d (userfaultfd: %s): the display scans while "
					"it maps the window\n", as->pid, strerror(-r));
			as->tk_bad = 1;
		}
		int bad = as->tk_bad;
		uint32_t n = as->tk_n;
		/* a run to arm: apply the task's queued ops first, or the arm lands on VMAs they then replace and
		   the next scan reports the whole run once more */
		if (!dead && as->tk_uffd >= 0 && G.mm_mode != UM_SKAS_MM_PTRACE && (as->chain || atomic_load(&as->dq_n)))
			for (uint32_t k = 0; k < n; k++)
				if (!as->tk[k].armed) {
					dq_flush_locked(as);
					break;
				}
		int over = as->tk_over, drop = dead || r == -ESRCH || (!n && !over);
		if (n)
			memcpy(runs, as->tk, n * sizeof(runs[0]));
		if (drop)
			as->tk_listed = 0;              /* a later map of the window lists it again (a new reference) */
		pthread_mutex_unlock(&as->lock);
		if (drop) {
			tk_drop(i--);                   /* gone, or maps no part of the window any more */
			continue;
		}
		if (TK.off)
			break;
		if (over)
			rc = -E2BIG;
		if (bad) {
			rc = -EOPNOTSUPP;
			live++;
			continue;
		}
		um_ip_lk_for = as->ip;
		for (uint32_t k = 0; k < n; k++) {
			int e = runs[k].armed ? tk_scan(as->tk_pm, &runs[k], &o) : -EPERM;
			atomic_fetch_add_explicit(&TK.scans, runs[k].armed, memory_order_relaxed);
			if (!e)
				continue;
			if (e == -EPERM) {               /* new, or a VMA of it was replaced: arm, all of it counts as written */
				atomic_fetch_add_explicit(runs[k].armed ? &TK.rearms : &TK.arms, 1, memory_order_relaxed);
				if (!tk_arm(as->tk_uffd, &runs[k]))
					tk_mark_armed(as, &runs[k]);
			} else {
				atomic_fetch_add_explicit(&TK.errors, 1, memory_order_relaxed);
			}
			tk_report(&o, runs[k].pa, runs[k].len);
		}
		um_ip_lk_for = NULL;
		live++;
	}
	if (TK.off) {                            /* for good: no more runs, no references held */
		atomic_store(&TK.size, 0);
		for (struct skas_as *p = atomic_exchange(&TK.pending, NULL), *nx; p; p = nx) {
			nx = p->tk_next;
			as_put_async(p);
		}
		while (TK.n)
			tk_drop(0);
		rc = -ENODEV;
	}
	pthread_mutex_unlock(&TK.lk);
	atomic_fetch_add_explicit(&TK.scan_ns, mono_ns() - t0, memory_order_relaxed);
	return rc < 0 ? rc : live ? 0 : -ENOENT;
}

/* counters for the display's perf line */
void um_phys_track_stats(uint64_t out[8])
{
	out[0] = atomic_load(&TK.calls); out[1] = atomic_load(&TK.scans); out[2] = atomic_load(&TK.scan_ns);
	out[3] = atomic_load(&TK.pages); out[4] = atomic_load(&TK.arms); out[5] = atomic_load(&TK.rearms);
	out[6] = atomic_load(&TK.errors); out[7] = atomic_load(&TK.overflows);
}

static int64_t skas_as_batch(um_as_t h, const struct um_as_op *ops, uint32_t n);   /* sysrw_liblink.h */
static int64_t as_batch_host(um_as_t h, const struct um_as_op *ops, uint32_t n)
{
	struct skas_as *as = as_get(h);
	if (!as)
		stale_log("as_batch", h);
	if (!as || (n && !ops))
		return -22;
	/* flag bits above UM_AS_OP_MASK; additive = every op is a map or protect marked UM_AS_OP_ADDITIVE */
	int flagged = 0, additive = n > 0;
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t o = ops[i].op & UM_AS_OP_MASK;
		flagged |= (ops[i].op & ~UM_AS_OP_MASK) != 0;
		if (!(ops[i].op & UM_AS_OP_ADDITIVE) || (o != 1 && o != 3))
			additive = 0;
	}
	uint64_t (*raw)[7] = NULL, (*buf)[7] = NULL;
	int64_t resbuf[16], *res = resbuf;
	uint64_t small[16][7];
	struct um_as_op mbuf[16], *mops = mbuf;
	if (n <= 16) {
		raw = small;
	} else {
		buf = malloc((size_t)n * sizeof(*buf) + (size_t)n * sizeof(int64_t) +
			     (flagged ? (size_t)n * sizeof(struct um_as_op) : 0));
		if (!buf)
			return -12;
		raw = buf;
		res = (int64_t *)(buf + n);
		mops = (struct um_as_op *)(res + n);
	}
	const uint32_t cap = n <= 16 ? 16 : n;   /* raw[] and res[] entries (a split may need more: sent early) */
	const struct um_as_op *const ops0 = ops;
	if (flagged) {                      /* the rest of the host sees plain op numbers */
		for (uint32_t i = 0; i < n; i++) {
			mops[i] = ops[i];
			mops[i].op &= UM_AS_OP_MASK;
		}
		ops = mops;
	}
	if (!G.defer_mt)
		additive = 0;
	/* invalid ops are skipped, the valid ones still run in order (an unmap is never dropped because an
	   unrelated op of the same batch was bad); the first error is returned */
	int rc = 0;
	uint32_t m = 0;
	int split = 0;                      /* a DAX map of this batch became two or more mmaps */
	const int pt = PT.on && !CK.mode && !as->ip;   /* keep the shadow; pt_try never works on an in-process task */
	uint64_t ab_t0 = 0, ab_t1 = 0;
	if (prof_on)
		ab_t0 = mono_ns();
	if (pthread_mutex_trylock(&as->lock)) {
		if (prof_on)
			atomic_fetch_add_explicit(&ab_contended, 1, memory_order_relaxed);
		atomic_fetch_add(&as->lkw, 1);
		pthread_mutex_lock(&as->lock);
		atomic_fetch_sub(&as->lkw, 1);
		as->hot = CSPIN_HOT;     /* vCPUs fault this task at once: keep spinning for a while */
	}
	ip_lk = as;
	if (prof_on) {
		ab_t1 = mono_ns();
		ab_add(AB_LOCKW, ab_t1 - ab_t0);
		amax(&ab_lockw_max, ab_t1 - ab_t0);
	}
	/* an evicted stub gets its runs back before any op reaches it. Unmaps, protects and RAM/slide maps on a
	   task whose eviction kept nothing only change the shadow (the restore maps the shadow as it is then): the
	   kernel's pageout and compressor keep unmapping pages of idle tasks, and a restore for each would undo the
	   eviction. DAX and GPU maps and protects that add write restore first (a DAX run needs its stub fd at restore
	   time). */
	int sh_only = 0;
	if (pt && atomic_load(&as->evicted)) {
		sh_only = !as->ev_kept;
		for (uint32_t i = 0; i < n && sh_only; i++)
			if ((ops[i].op == 1 && (gpu_pa(ops[i].pa) || pci_pa(ops[i].pa) || dax_pa(ops[i].pa))) ||
			    (ops[i].op == 3 && (ops[i].prot & UM_PROT_WRITE)))
				sh_only = 0;            /* a write protect on a DAX/slide run must fail in the stub */
		if (!sh_only)
			pt_restore_locked(as);
	}
	dx_gen_next(as);                 /* the ops below are this batch (the restore above sent its own) */
	for (uint32_t i = 0; i < n; i++) {
		if (m == cap) {
			/* only after a DAX split (every other op encodes at most one raw op): send what is encoded,
			   in order, before this op. sh_only is 0 here: a batch with a DAX map restores first. */
			atomic_fetch_add(&DX.dx3_sends, 1);
			const int er = mm_call_locked(as, (const uint64_t (*)[7])raw, m, res);
			stub_op_error(as, m, er, " (split DAX map, early send)");
			m = 0;
			dx_gen_next(as);
		}
		if (ops[i].op == 1 && (fs_pa(ops[i].pa) || hosted_pa(ops[i].pa) || gpu_pa(ops[i].pa) || nat_pa(ops[i].pa) || pci_pa(ops[i].pa))) {
			int r = fs_pa(ops[i].pa) ? fs_encode(as, &ops[i], raw[m]) :
				hosted_pa(ops[i].pa) ? hosted_encode(as, &ops[i], raw[m]) :
				pci_pa(ops[i].pa) ? pci_encode(&ops[i], raw[m]) :
				nat_pa(ops[i].pa) ? nat_encode(&ops[i], raw[m]) : gpu_encode(&ops[i], raw[m]);
			if (r) {
				if (!rc)
					rc = r;
				continue;
			}
			if (pt)
				pt_note(as, &ops[i]);
			tk_note_locked(as, &ops[i]);
			if (!m || CK.mode || !coalesce(raw, m))
				m++;
			continue;
		}
		if (ops[i].op == 1 && slide_pa(ops[i].pa)) {
			int r = slide_encode(&ops[i], raw[m]);
			if (r) {
				if (!rc)
					rc = r;
				continue;
			}
			if (pt)
				pt_note(as, &ops[i]);
			tk_note_locked(as, &ops[i]);
			if (!m || CK.mode || !coalesce(raw, m))
				m++;
			continue;
		}
		if (ops[i].op == 1 && dax_pa(ops[i].pa)) {
			/* one mmap per extent the range lies in (nearly always one), resolved before anything is encoded */
			struct um_skas_dax_part pp[DX3_MAXP];
			int r = dax_check_op(&ops[i]), np = 0;
			if (!r) {
				np = dx_parts(ops[i].pa, ops[i].size, pp, DX3_MAXP);
				if (np == -1 || (np == -2 && !dx_covered(ops[i].pa, ops[i].size)))
					r = -EINVAL;
				else if (np != 1) {
					split = 1;
					if (!atomic_fetch_add(&DX.dx3_splits, 1))
						fprintf(stderr, "skas: dax: stub %d: a DAX map ran over an extent's end into the next "
							"extent (pmap-merged pages of two files): mapped per extent (counted from now on; "
							"before this fix it was EINVAL and a kernel panic)\n", as->pid);
				}
			}
			struct um_as_op pc = ops[i];
			uint32_t pi = 0, pn = np == -2 ? DX3_MAXP : (uint32_t)(np > 0 ? np : 0);
			while (!r && pc.size) {
				if (pi == pn) {
					/* more than DX3_MAXP extents: the next ones, from where the last part ended */
					np = dx_parts(pc.pa, pc.size, pp, DX3_MAXP);
					if (np == -1) {
						r = -EINVAL;
						break;
					}
					pn = np == -2 ? DX3_MAXP : (uint32_t)np;
					pi = 0;
				}
				if (m == cap) {
					/* the extra mmaps of a split filled raw[]: send what is encoded, in order */
					atomic_fetch_add(&DX.dx3_sends, 1);
					const int er = mm_call_locked(as, (const uint64_t (*)[7])raw, m, res);
					stub_op_error(as, m, er, " (split DAX map, early send)");
					m = 0;
					dx_gen_next(as);
					if (atomic_load(&as->dead)) {
						r = -ESRCH;
						break;
					}
				}
				const uint64_t len = pp[pi].len;
				r = dax_encode_part(as, pc.va, pc.pa, pc.prot, &pp[pi], raw[m]);
				if (r == -EMFILE) {
					/* the stub's fd table is full and the ops encoded so far name every fd in it (only a
					   batch of more than 256 DAX files; XNU sends at most 64 ops). Send them first, in order
					   (mm_call_locked applies the queue before them), then the fds are free to evict. Nothing is
					   refused: XNU panics on any as_batch error. */
					atomic_fetch_add(&DX.dx1_sends, 1);
					if (m) {
						const int er = mm_call_locked(as, (const uint64_t (*)[7])raw, m, res);
						stub_op_error(as, m, er, " (full fd table, early send)");
						m = 0;
					}
					dx_gen_next(as);
					r = atomic_load(&as->dead) ? -ESRCH : dax_encode_part(as, pc.va, pc.pa, pc.prot, &pp[pi], raw[m]);
				}
				if (r)
					break;
				pi++;
				struct um_as_op part = pc;
				part.size = len;
				if (pt)
					pt_note(as, &part);
				tk_note_locked(as, &part);
				if (!m || CK.mode || !coalesce(raw, m))
					m++;
				pc.va += len;
				pc.pa += len;
				pc.size -= len;
			}
			if (r == -ESRCH)
				continue;        /* the stub is gone (or was killed for a bad DAX open): nothing to map */
			if (r && !rc)
				rc = r;
			continue;
		}
		int r = um_skas_check_op(&ops[i], G.phys_base, G.phys_size, G.page_size);
		if (r) {
			if (!rc)
				rc = r;
			continue;
		}
		if (CK.inject && ops[i].op == 2 && atomic_fetch_add(&CK.inj_count, 1) % CK.inject == CK.inject - 1) {
			atomic_fetch_add(&CK.injected, 1);  /* fault injection (test of the tests): drop this unmap */
			continue;
		}
		encode_op(&ops[i], raw[m]);
		if (as->ip && ops[i].op == 3 && (ops0[i].op & UM_AS_OP_COPY))
			raw[m][5] = IP_PROT_COPY;
		if (pt)
			pt_note(as, &ops[i]);
		tk_note_locked(as, &ops[i]);
		if (!m || CK.mode || !coalesce(raw, m))
			m++;
	}
	if (sh_only) {
		atomic_fetch_add(&PT.sh_only_ops, m);
		m = 0;                          /* applied to the shadow only (see above) */
		if (as->sh_bad && !atomic_load(&as->dead)) {
			fprintf(stderr, "skas: evicted stub %d: its shadow lost an op (out of memory): task killed\n", as->pid);
			atomic_fetch_add(&PT.restore_errors, 1);
			atomic_store(&as->dead, 1);
			as_kill(as);
		}
	}
	/* the task's only uthread is stopped (in the kernel): queue the ops for its resume.
	   (G.defer_mt): also when no uthread of the task is in user mode (run_n == 0, see run_enter). */
	const int sole_stopped = as->sole && !atomic_load(as->sole_running);
	/* only for tasks with two or more uthreads: one is the sole path above, and with none nobody would drain the queue
	   (an AS being built, or one the host inspects directly, must see its ops at once) */
	const int mt = G.defer_mt && atomic_load(&as->nut) >= 2;
	const int mt_stopped = mt && !atomic_load(&as->run_n);
	additive = additive && mt;
	/* an additive batch tears nothing down, so it may wait for the next resume even while siblings run.
	   a batch with a split DAX map is applied here and now: the stub resumes user code after a queued batch
	   even if one of its ops failed (the host kills the task only at its next event), and a failed second mmap of
	   a split must kill the task before any of its threads runs user code again. Splits are rare. */
	if (m && m <= MB_MAXOPS && G.defer && !as->ip && !CK.mode && (sole_stopped || mt_stopped || additive) && !split &&
	    !atomic_load(&as->dead)) {
		uint32_t q = atomic_load(&as->dq_n);
		if (q + m > MB_MAXOPS) {
			dq_flush_locked(as);
			q = 0;
		}
#ifdef UM_SKAS_TEST_HOOKS
		if (!q)
			as->th_seq = atomic_fetch_add(&tq_gseq, 1) + 1;
#endif
		for (uint32_t i = 0; i < m; i++) {
			memcpy(as->dq[q], raw[i], sizeof(raw[i]));
			if (!q || !coalesce(as->dq, q))
				q++;
		}
		atomic_store(&as->dq_n, q);          /* seq_cst; ring_run: running = 1, then it reads dq_n */
#ifdef UM_SKAS_TEST_HOOKS
		tq_add(TQ_QUEUE, as, q, __LINE__, __func__);
#endif
		atomic_fetch_add(&dq_ops, m);
		if (prof_on)
			atomic_fetch_add_explicit(&ab_deferred, 1, memory_order_relaxed);
		if (!sole_stopped)
			atomic_fetch_add(&dq_mt_ops, m);
		if (!additive)
			atomic_fetch_add(&as->dq_hard, m);
		if (additive) {                      /* refault accounting: the VA span of additive ops not yet applied */
			if (!atomic_load(&as->add_hi))
				atomic_store(&as->add_lo, UINT64_MAX);
			for (uint32_t i = 0; i < n; i++) {
				if (ops[i].va < atomic_load(&as->add_lo))
					atomic_store(&as->add_lo, ops[i].va);
				if (ops[i].va + ops[i].size > atomic_load(&as->add_hi))
					atomic_store(&as->add_hi, ops[i].va + ops[i].size);
			}
			if (!sole_stopped && !mt_stopped)
				atomic_fetch_add(&dq_add_busy, 1);
		}
		/* a uthread is being resumed right now: apply them here (the other side of run_enter's Dekker); not needed
		   for an additive batch, which only has to be applied before the resumed thread's own user code runs */
		if (!additive && ((as->sole && atomic_load(as->sole_running)) || (G.defer_mt && atomic_load(&as->run_n))))
			dq_flush_locked(as);
		m = 0;
	}
	int r = m ? mm_call_locked(as, (const uint64_t (*)[7])raw, m, res) : 0;
	/* rc so far is the host's own validation; r comes from the stub (see stub_op_error) */
	stub_op_error(as, n, r, "");
	/* UM_BOOTEXT_STUB_GONE: an op of this batch may have killed the task without telling XNU (a bad DAX open, an
	   evicted shadow that lost an op), or another path killed it: no batch returns while its stub can run */
	if (atomic_load(&as->dead))
		as_wait_gone(as, 1);
	if (CK.mode) {
		for (uint32_t i = 0; i < n; i++)
			if (!um_skas_check_op(&ops[i], G.phys_base, G.phys_size, G.page_size))
				sh_apply(as, &ops[i]);
		if (CK.mode & 4)
			ck_maps(as, "as_batch", 0, ops[0].va);
	}
	if (prof_on) {
		const uint64_t t2 = mono_ns();
		ab_add(AB_HELD, t2 - ab_t1);
		ab_add(AB_BATCH, t2 - ab_t0);
	}
	ip_lk = NULL;
	pthread_mutex_unlock(&as->lock);
	free(buf);
	if (rc) {
		static _Atomic int logged;
		if (atomic_fetch_add(&logged, 1) < 20)
			fprintf(stderr, "skas: as_batch on pid %d: %u ops, first invalid op error %d (Linux errno); the other ops "
				"were applied\n", as->pid, n, -rc);
	}
	return rc ? -skas_e2d(-rc) : 0;
}

static int64_t skas_as_map(um_as_t as, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	struct um_as_op op = { 1, prot, va, pa, size };
	return skas_as_batch(as, &op, 1);
}

static int64_t skas_as_unmap(um_as_t as, uint64_t va, uint64_t size)
{
	struct um_as_op op = { 2, 0, va, 0, size };
	return skas_as_batch(as, &op, 1);
}

static int64_t skas_as_protect(um_as_t as, uint64_t va, uint64_t size, uint32_t prot)
{
	struct um_as_op op = { 3, prot, va, 0, size };
	return skas_as_batch(as, &op, 1);
}

/* ------------------------------------------------------------------ page-table trim
   XNU_UM_SKAS_PTTRIM=<seconds>: the host page tables of a stub are mostly for the shared region's file mappings, the
   same in every task, and Linux 6.12 frees a page-table page only when no VMA is left in its 2 MiB (MADV_DONTNEED
   keeps it). So once a task has been idle that long (no uthread ran, nothing new mapped since its last trim), the
   trim thread unmaps every run of the task's shadow it can map again and maps them all again, in one mailbox
   batch, while no uthread of the task is in user mode (run_enter waits). The VMAs are the same, the page tables
   are gone, and the task's next touches refill them by ordinary host minor faults: no event reaches the kernel,
   whose view of the task does not change. GPU-window runs stay (their mappings are not refilled the same way),
   and so do DAX runs whose file has no stub fd while the fd table is full (an open would evict an fd that the
   batch may still name). */

/* (XNU_UM_SKAS_PTEVICT=<seconds>): a task idle that long loses the VMAs too. The same pass as a trim, but
   only the munmaps run (PTM_EVICT); the task is then "evicted" and the shadow is the only record of its runs. Before
   anything else touches the stub's mappings, the mmaps run (PTM_RESTORE): run_enter does that before a uthread
   resumes, skas_as_batch before a kernel op. So while a task is evicted no op reaches its stub, the shadow and the
   stub's DAX fd table do not change, and the restore maps exactly the runs the eviction unmapped (the eviction
   opened every DAX fd they need, or kept the run). The host kernel slab per VMA is about 230 bytes (6.12: VMA, maple
   tree, VMA lock), and the idle tasks of a GUI session hold most of the VMAs. */
enum { PTM_TRIM, PTM_EVICT, PTM_RESTORE };

/* as->lock held, no uthread of the task in user mode (trimming set, or restore from run_enter / skas_as_batch).
   Returns runs remapped (unmapped for PTM_EVICT) or -errno. */
static int pt_trim_locked(struct skas_as *as, int mode)
{
	uint32_t n = as->sh_n;
	if (!n || as->sh_bad || atomic_load(&as->dead))
		return 0;
	uint32_t cap = n + 16, nu = 0, nm = 0, runs = 0, skipped = 0;
	uint64_t (*mu)[7] = malloc((size_t)n * sizeof(*mu));
	uint64_t (*mm)[7] = malloc((size_t)cap * sizeof(*mm));
	int rc = 0;
	uint64_t bytes = 0;
	if (!mu || !mm)
		rc = -ENOMEM;
	for (uint32_t i = 0; i < as->sh_n && !rc; i++) {
		const struct sh_run r = as->sh[i];
		const int k = pt_kind(r.pa);
		const uint32_t m0 = nm;
		int ok = k != PK_GPU && k != PK_PCI && !((k == PK_DAX || k == PK_SLIDE) && (r.prot & UM_PROT_WRITE));
		for (uint64_t va = r.s, pa = r.pa; ok && va < r.e;) {
			uint64_t len = r.e - va;
			if (nm == cap) {
				uint64_t (*p)[7] = realloc(mm, (size_t)cap * 2 * sizeof(*mm));
				if (!p) {
					rc = -ENOMEM;
					break;
				}
				mm = p;
				cap *= 2;
			}
			uint64_t *o = mm[nm];
			memset(o, 0, 7 * sizeof(uint64_t));
			o[0] = SYS_mmap; o[1] = va; o[3] = r.prot; o[4] = MAP_SHARED | MAP_FIXED;
			if (k == PK_DAX) {
				int hfd, sfd = -1;
				uint64_t foff, id, left;
				/* a run may go on into the next extent (the shadow merges the parts of a split map, va and
				   pa contiguous): look up its first page and map one extent's part at a time */
				if (dx_lookup(pa, G.page_size, &hfd, &foff, &id, &left) || !left || (left & (G.page_size - 1))) {
					ok = 0;
					break;
				}
				if (left < len)
					len = left;
				for (uint32_t j = 0; j < as->dx_n; j++)
					if (as->dx[j].id == id)
						sfd = as->dx[j].fd;
				if (sfd < 0) {
					if (as->dx_n == SKAS_DAX_FDS) {
						ok = 0;     /* PTM_RESTORE: the eviction kept this run (same table) */
						break;
					}
					sfd = dax_stub_fd_locked(as, id, hfd, NULL);  /* appends: no eviction below SKAS_DAX_FDS */
					if (sfd < 0) {
						rc = sfd;
						break;
					}
				}
				o[5] = (uint64_t)sfd;
				o[6] = foff;
			} else if (k == PK_SLIDE) {
				o[5] = STUB_FD_PHYSMEM;
				o[6] = SW.off + (pa - SW.pa);
			} else if (k == PK_NAT) {
				o[5] = STUB_FD_NAT;
				o[6] = pa - NW.pa;
			} else {
				o[5] = STUB_FD_PHYSMEM;
				o[6] = pa - G.phys_base;
			}
			o[2] = len;
			nm++;
			va += len;
			pa += len;
		}
		if (rc)
			break;
		if (!ok) {
			nm = m0;
			skipped++;
			continue;
		}
		if (nu && mu[nu - 1][1] + mu[nu - 1][2] == r.s) {
			mu[nu - 1][2] += r.e - r.s;
		} else {
			memset(mu[nu], 0, sizeof(mu[nu]));
			mu[nu][0] = SYS_munmap; mu[nu][1] = r.s; mu[nu][2] = r.e - r.s;
			nu++;
		}
		runs++;
		bytes += r.e - r.s;
	}
	if (mode == PTM_EVICT)
		nm = 0;
	if (mode == PTM_RESTORE)
		nu = 0;
	if (!rc && runs) {
		/* every munmap before any mmap: a page-table page goes only when its whole 2 MiB is empty at once */
		uint32_t tot = nu + nm;
		uint64_t (*all)[7] = malloc((size_t)tot * (sizeof(*all) + sizeof(int64_t)));
		if (!all) {
			rc = -ENOMEM;
		} else {
			memcpy(all, mu, (size_t)nu * sizeof(*all));
			memcpy(all + nu, mm, (size_t)nm * sizeof(*all));
			int r = mm_call_locked(as, (const uint64_t (*)[7])all, tot, (int64_t *)(all + tot));
			stub_op_error(as, tot, r, mode == PTM_TRIM ? " (page-table trim)" : mode == PTM_EVICT ? " (VMA eviction)" :
				      " (VMA restore)");
			free(all);
			rc = r;
			atomic_fetch_add(&PT.ops, tot);
		}
	}
	free(mu);
	free(mm);
	if (rc) {
		if (rc != -ESRCH)
			atomic_fetch_add(&PT.errors, 1);
		return rc;
	}
	if (mode == PTM_TRIM) {
		atomic_fetch_add(&PT.runs, runs);
		atomic_fetch_add(&PT.skipped, skipped);
		atomic_fetch_add(&PT.bytes, bytes);
	} else if (mode == PTM_EVICT) {
		atomic_fetch_add(&PT.ev_runs, runs);
		as->ev_kept = skipped;
	}
	return (int)runs;
}

/* as->lock held: map an evicted task's runs again (no-op if not evicted). A failure kills the task: its kernel view
   says those pages are mapped. */
static void pt_restore_locked(struct skas_as *as)
{
	if (!atomic_load(&as->evicted))
		return;
	uint64_t t0 = mono_ns();
	int r = as->sh_bad ? -ENOMEM : pt_trim_locked(as, PTM_RESTORE);
	atomic_store(&as->evicted, 0);
	atomic_store_explicit(&as->ran, 1, memory_order_relaxed);   /* activity: the idle count starts again */
	uint64_t dt = mono_ns() - t0, mx = atomic_load(&PT.restore_max_ns);
	while (dt > mx && !atomic_compare_exchange_weak(&PT.restore_max_ns, &mx, dt))
		;
	atomic_fetch_add(&PT.restores, 1);
	atomic_fetch_add(&PT.restore_ns, dt);
	if (r < 0 && r != -ESRCH && !atomic_load(&as->dead)) {
		atomic_fetch_add(&PT.restore_errors, 1);
		static _Atomic int logged;
		if (atomic_fetch_add(&logged, 1) < 20)
			fprintf(stderr, "skas: VMA restore of stub %d failed (%d): task killed\n", as->pid, r);
		atomic_store(&as->dead, 1);
		as_kill(as);
	}
}

#ifdef UM_SKAS_TEST_HOOKS
static _Atomic uint32_t th_trim_us;
#endif

/* trim (or evict) one task now unless a uthread of it is in user mode (-EBUSY) */
static int pt_try(struct skas_as *as, int mode)
{
	uint64_t t0 = mono_ns();
	if (as->ip)
		return -ENOTSUP;        /* inproc: no stub fds, and its resumes do not go through run_enter */
	pthread_mutex_lock(&as->lock);
	atomic_store(&as->trimming, 1);
	int r;
	if (atomic_load(&as->run_n)) {
		r = -EBUSY;
		atomic_fetch_add(&PT.busy, 1);
	} else if (atomic_load(&as->evicted)) {
		r = 0;                  /* nothing mapped to trim or evict */
	} else {
		uint32_t g = atomic_load(&as->map_gen);
		r = pt_trim_locked(as, mode);
#ifdef UM_SKAS_TEST_HOOKS
		if (r > 0 && atomic_load(&th_trim_us))
			usleep(atomic_load(&th_trim_us));
#endif
		if (r >= 0)
			as->trim_gen = g;
		if (r > 0 && mode == PTM_TRIM)
			atomic_fetch_add(&PT.trims, 1);
		if (r > 0 && mode == PTM_EVICT) {
			atomic_store(&as->evicted, 1);
			atomic_fetch_add(&PT.evicts, 1);
		}
	}
	atomic_store(&as->trimming, 0);
	pthread_mutex_unlock(&as->lock);
	atomic_fetch_add(&PT.ns, mono_ns() - t0);
	return r;
}

int um_skas_pt_trim(um_as_t h)
{
	if (!PT.on)
		return -ENOSYS;
	struct skas_as *as = as_get(h);
	if (!as)
		return -EINVAL;
	return pt_try(as, PTM_TRIM);
}

int um_skas_pt_evict(um_as_t h)
{
	if (!PT.on)
		return -ENOSYS;
	struct skas_as *as = as_get(h);
	if (!as)
		return -EINVAL;
	return pt_try(as, PTM_EVICT);
}

int um_skas_pt_evicted(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return as ? atomic_load(&as->evicted) : -EINVAL;
}

#ifdef UM_SKAS_TEST_HOOKS
int um_skas_test_as_lock(um_as_t h, int lock)
{
	struct skas_as *as = as_get(h);
	if (!as)
		return -EINVAL;
	if (lock)
		pthread_mutex_lock(&as->lock);
	else
		pthread_mutex_unlock(&as->lock);
	return 0;
}

void um_skas_test_trim_hold(uint32_t us)
{
	atomic_store(&th_trim_us, us);
}
#endif

/* the cgroup this process is in (cgroup v2, namespaced: our own /sys/fs/cgroup) above 90% of its memory limit? Page
   tables are not reclaimable, so then a task idle for one pass is trimmed already */
static uint64_t pt_read_u64(const char *path)
{
	char b[32];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0 || b[0] < '0' || b[0] > '9')
		return 0;               /* "max" or unreadable: no limit */
	b[n] = 0;
	return strtoull(b, NULL, 10);
}

static int pt_pressure(void)
{
	uint64_t max = pt_read_u64("/sys/fs/cgroup/memory.max");
	if (!max)
		return 0;
	return pt_read_u64("/sys/fs/cgroup/memory.current") > max / 10 * 9;
}

static void *pt_main(void *arg)
{
	(void)arg;
	pthread_setname_np(pthread_self(), "skas-ptevict");
	struct skas_as **v = NULL;
	uint32_t vcap = 0;
	for (;;) {
		struct timespec ts = { (time_t)(PT.period_ns / 1000000000ull), (long)(PT.period_ns % 1000000000ull) };
		while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
			;
		pthread_mutex_lock(&HA.lk);
		uint32_t hi = HA.fresh;
		pthread_mutex_unlock(&HA.lk);
		if (hi > vcap) {
			struct skas_as **p = realloc(v, (size_t)hi * sizeof(*v));
			if (!p)
				continue;
			v = p;
			vcap = hi;
			atomic_store_explicit(&al_pt_vcap, vcap, memory_order_relaxed);
		}
		uint32_t nv = 0;
		const int press = pt_pressure();
		if (press && !atomic_exchange(&PT.press_seen, 1))
			fprintf(stderr, "skas: page-table trim: memory cgroup above 90%% of its limit: trimming tasks idle %.3g s\n",
				PT.period_ns / 1e9);
		if (press)
			atomic_fetch_add(&PT.press_passes, 1);
		const uint32_t need = press ? 1 : PT.idle_passes;
		/* under pressure a task idle as long as a trim needs is evicted at once */
		const uint32_t ev_need = !PT.ev_passes ? 0 : press ? PT.idle_passes : PT.ev_passes;
		uint32_t nev = 0;
		/* under HA.lk a listed task is not destroyed yet (as_destroy removes it here first), so it holds the
		   owner's reference and taking one more is safe. Tasks to evict go to the end of v[], trims to the front. */
		pthread_mutex_lock(&HA.lk);
		for (uint32_t i = 0; i < hi && i < HA.fresh; i++) {
			struct skas_as *as = atomic_load(&HA.slot[i]);
			if (!as || as->magic != AS_MAGIC || atomic_load(&as->dead) || as->ip)
				continue;
			if (atomic_exchange_explicit(&as->ran, 0, memory_order_relaxed) || atomic_load(&as->run_n)) {
				as->idle_passes = 0;
				as->dirty = 1;
				continue;
			}
			if (atomic_load_explicit(&as->map_gen, memory_order_relaxed) != as->trim_gen)
				as->dirty = 1;
			if (as->idle_passes < UINT32_MAX)
				as->idle_passes++;
			if (atomic_load_explicit(&as->evicted, memory_order_relaxed))
				continue;
			const int ev = ev_need && as->idle_passes >= ev_need;
			if (!ev && (!as->dirty || as->idle_passes < need))
				continue;
			int c = atomic_load(&as->refs);
			while (c > 0 && !atomic_compare_exchange_weak(&as->refs, &c, c + 1))
				;
			if (c <= 0)
				continue;
			if (ev) {
				v[vcap - 1 - nev++] = as;
			} else {
				v[nv++] = as;
			}
		}
		pthread_mutex_unlock(&HA.lk);
		for (uint32_t i = 0; i < nv; i++) {
			if (pt_try(v[i], PTM_TRIM) >= 0)
				v[i]->dirty = 0;
			as_put_async(v[i]);
		}
		for (uint32_t i = 0; i < nev; i++) {
			struct skas_as *as = v[vcap - 1 - i];
			if (pt_try(as, PTM_EVICT) >= 0)
				as->dirty = 0;
			as_put_async(as);
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ user threads */
enum { CMD_RUN = 1, CMD_QUIT = 2 };

struct skas_ut {
	uint64_t magic;
	uint64_t h;                      /* our handle (see ht_add) */
	_Atomic uint32_t inrun;          /* a uthread_run is in progress (two at once would mix regs/events) */
	uint32_t ur_ewma;                /* ring mode: ns from resume to its event (user run + handoff), moving average */
	uint16_t ts_tag[8];              /* event class + 1 of each entry (direct-mapped on class & 7) */
	uint32_t ts_ew[8];               /* ns XNU takes to answer that class for this thread, moving
	                                    average (UINT32_MAX = no sample yet) */
	uint64_t p_call, p_wake, p_resume, p_stop, p_done;  /* fine profile (XNU_UM_SKAS_STATS) */
	struct skas_as *as;
	pid_t tid;
	_Atomic int cpu_fd1;             /* /proc/PID/task/TID/schedstat fd + 1 (0 = not opened, -1 = open failed) */
	pthread_t thr;
	_Atomic uint32_t req, done;      /* futex counters vCPU -> tracer, tracer -> vCPU */
	int cmd;
	struct um_uregs *regs;
	struct um_uevent *ev;
	int64_t rc;
	uint32_t run_cpu;
	uint32_t fs_miss;               /* fault spin: share (0-256) of this thread's recent fault resumes too long to spin for */
	int fs_fault;                   /* fault spin: the event being answered is a page fault */
	_Atomic int running;
	_Atomic uint32_t kick;
	uint64_t add_last_pg;            /* page of this thread's last fault in a pending additive span (0 = none) */
	int dead;                        /* tracee exited / was killed (and reaped) */
	int create_rc;
	struct user_regs_struct gp;      /* last regs read (keeps Linux selectors) */
	int xs_valid;                    /* xs[] == tracee's current XSAVE state */
	/* ring mode (rs != NULL): host view of the slot, and the frame of the last event (offsets in the
	   slot, checked when the event was read) */
	uint8_t *rs;
	uint32_t slot, uc_off, fp_off;
	uint32_t rw_kind;                /* RS_KIND of the last event (sysrw.h) */
	uint64_t rw_ret, rw_r11, rw_gs;
	uint32_t rw_full;                /* RS_FULL of a state the parked thread has not taken yet, else 0 */
	uint8_t ring_nm;                 /* N:M ring uthread: rs/slot/tid/uc_off/fp_off are those of the leased slot */
	uint8_t fp_state;                /* N:M: 0 = in the frame of the slot it owns, 1 = in fpsave, 2 = fresh */
	uint8_t ip;                      /* inproc uthread: runs on its caller, a thread of the guest process */
	uint8_t *fpsave;                 /* N:M and inproc: its XSAVE image while another uthread uses its slot (64-aligned) */
	/* ptrace mode only (ring-mode uthreads are allocated without them) */
	uint8_t xs[UM_XSAVE_MAX] __attribute__((aligned(64)));
	uint8_t xbuf[UM_XSAVE_MAX] __attribute__((aligned(64)));
};

/* a uthread enters / leaves user mode. Dekker with pt_try (all seq_cst): either the trim sees run_n > 0 and
   backs off, or this sees trimming and waits for the trim (as->lock) before the thread can touch its mappings. */
/* the same Dekker with skas_as_batch (seq_cst): as_batch stores dq_n and then reads run_n, a resume adds to
   run_n and then reads dq_n / chain, so either as_batch applies the ops itself or the resume drains them first.
   drain = 1: apply them here (a traced resume; the ring path sends them with its own resume instead). */
static int as2_nobarrier;  /* XNU_UM_AS2_TEST_NOBARRIER=1: tests only, the control run without the barrier */
static inline void run_enter(struct skas_ut *t, int drain)
{
	atomic_store(&t->running, 1);
	struct skas_as *as = t->as;
	/* run_n is counted in every mode: as_destroy reads it to see a uthread in user mode (UM_BOOTEXT_STUB_GONE), and the
	   resume paths re-read as->dead after this increment (Dekker with as_destroy's dead store, all seq_cst) */
	if (!PT.on && !G.defer_mt) {
		atomic_fetch_add(&as->run_n, 1);
		return;
	}
	/* batches already inside as_batch2 finish (queue, chain or apply) first; they then see run_n without this
	   thread and queue rather than apply, and the dq_n read below picks their ops up */
	if (G.defer_mt && atomic_load(&as->batch_in) && !as2_nobarrier)
		batch_barrier_wait(as);
	atomic_fetch_add(&as->run_n, 1);
	if (atomic_load(&as->trimming) || atomic_load(&as->evicted)) {
		pthread_mutex_lock(&as->lock);
		pt_restore_locked(as);  /* before the thread can touch its mappings */
		pthread_mutex_unlock(&as->lock);
	}
	if (drain && G.defer_mt && (atomic_load(&as->dq_n) || atomic_load(&as->chain))) {
		pthread_mutex_lock(&as->lock);
		dq_flush_locked(as);
		pthread_mutex_unlock(&as->lock);
	}
}

/* wait until no as_batch2 of this AS is inside the host. Short spin (the call normally only copies its ops
   into dq), then the futex. */
static _Atomic uint64_t as2_waits, as2_sleeps, as2_calls;
static void batch_barrier_wait(struct skas_as *as)
{
	atomic_fetch_add_explicit(&as2_waits, 1, memory_order_relaxed);
	for (int i = 0; i < 2000; i++) {
		if (!atomic_load(&as->batch_in))
			return;
		__builtin_ia32_pause();
	}
	atomic_fetch_add_explicit(&as2_sleeps, 1, memory_order_relaxed);
	for (;;) {
		const uint32_t w = atomic_load(&as->batch_wq);
		atomic_fetch_add(&as->batch_waiters, 1);
		if (atomic_load(&as->batch_in))
			sys_futex((void *)&as->batch_wq, FUTEX_WAIT | SK_FXP, w, NULL);
		atomic_fetch_sub(&as->batch_waiters, 1);
		if (!atomic_load(&as->batch_in))
			return;
	}
}

/* XNU_UM_AS_DEFER=check: right before user code runs, nothing may be queued for the task and no batch may be in
   flight, except the one this resume sends itself (own = its op count, 0 for none). A sole uthread (nut < 2) may
   find its own earlier batch still uncollected: its stub handler waited for that batch (RS_MMD) before its user code
   ran, and the completion byte is only read lazily, so that is not a violation. */
static void defer_check_entry(struct skas_as *as, uint32_t own)
{
	pthread_mutex_lock(&as->lock);
	const uint32_t q = atomic_load(&as->dq_hard), c = atomic_load(&as->chain), ch = atomic_load(&as->chain_hard);
	const uint32_t nut = atomic_load(&as->nut);
	pthread_mutex_unlock(&as->lock);
	atomic_fetch_add(&dq_ck_entries, 1);
	if (q || (c && ch && c != own && nut >= 2)) {   /* additive ops may legitimately wait while siblings run */
		if (atomic_fetch_add(&dq_ck_bad, 1) < 20)
			fprintf(stderr, "skas: AS_DEFER check: pid %d resumes with %u queued ops, %u in flight (own %u, %u uthreads)\n",
				as->pid, q, c, own, nut);
	}
}

static inline void run_leave(struct skas_ut *t)
{
	if (PT.on || G.defer_mt)
		atomic_store_explicit(&t->as->ran, 1, memory_order_relaxed);
	atomic_fetch_sub(&t->as->run_n, 1);
	atomic_store(&t->running, 0);
}

static struct skas_ut *ut_get(um_uthread_t h)
{
	struct skas_ut *t = ht_get(&HU, h);
	if (!t || t->magic != UT_MAGIC)
		return NULL;
	return t;
}

static void g2u(const struct user_regs_struct *g, struct um_uregs *u)
{
	u->rax = g->rax; u->rbx = g->rbx; u->rcx = g->rcx; u->rdx = g->rdx;
	u->rdi = g->rdi; u->rsi = g->rsi; u->rbp = g->rbp; u->rsp = g->rsp;
	u->r8 = g->r8; u->r9 = g->r9; u->r10 = g->r10; u->r11 = g->r11;
	u->r12 = g->r12; u->r13 = g->r13; u->r14 = g->r14; u->r15 = g->r15;
	u->rip = g->rip; u->rflags = g->eflags;
	u->cs = g->cs == 0x33 ? 0x2b : g->cs;  /* Linux __USER_CS -> Darwin USER64_CS (osfmk/i386/seg.h) */
	u->fs = 0; u->gs = 0;                  /* Darwin user selectors are 0; bases are fs_base/gs_base */
	u->fs_base = g->fs_base; u->gs_base = g->gs_base;
}

static void u2g(const struct um_uregs *u, struct user_regs_struct *g)
{
	g->rax = u->rax; g->rbx = u->rbx; g->rcx = u->rcx; g->rdx = u->rdx;
	g->rdi = u->rdi; g->rsi = u->rsi; g->rbp = u->rbp; g->rsp = u->rsp;
	g->r8 = u->r8; g->r9 = u->r9; g->r10 = u->r10; g->r11 = u->r11;
	g->r12 = u->r12; g->r13 = u->r13; g->r14 = u->r14; g->r15 = u->r15;
	g->rip = u->rip; g->eflags = u->rflags;
	g->fs_base = u->fs_base; g->gs_base = u->gs_base;
	/* cs/ss/ds/es/fs/gs selectors on input are ignored: they stay the Linux user ones */
}

static int get_xstate(struct skas_ut *t)
{
	struct iovec iov = { t->xs, UM_XSAVE_MAX };
	uint64_t t0 = PF_T();
	if (ptrace(PTRACE_GETREGSET, t->tid, NT_X86_XSTATE, &iov) < 0)
		return -errno;
	if (t0)
		pf_add(PF_XGET, mono_ns() - t0);
	atomic_store(&G.xsave_size, (uint32_t)iov.iov_len);
	t->xs_valid = 1;
	return 0;
}

static int set_xstate(struct skas_ut *t, const struct um_uregs *u)
{
	uint32_t hs = atomic_load(&G.xsave_size);
	if (!hs)
		return 0;
	const uint8_t *src = u->xsave;
	if (!u->xsave_size) {
		/* "keep": the image we last returned (t->xs) must be what is live. After the precise-fault
		   handler ran, the live FPU is the handler's reset state, so push t->xs back. */
		if (t->xs_valid)
			return 0;
		src = t->xs;
		goto push;
	}
	if (u->xsave_size != hs) {
		memset(t->xbuf, 0, hs);
		memcpy(t->xbuf, u->xsave, u->xsave_size < hs ? u->xsave_size : hs);
		if (u->xsave_size < 576)
			*(uint64_t *)(t->xbuf + 512) |= 3;  /* legacy x87+SSE state present */
		src = t->xbuf;
	}
	if (t->xs_valid && memcmp(src, t->xs, hs) == 0)
		return 0;
push:;
	struct iovec iov = { (void *)src, hs };
	uint64_t t0 = PF_T();
	if (ptrace(PTRACE_SETREGSET, t->tid, NT_X86_XSTATE, &iov) < 0)
		return -errno;
	if (t0)
		pf_add(PF_XSET, mono_ns() - t0);
	if (src != t->xs)
		memcpy(t->xs, src, hs);
	t->xs_valid = 1;
	return 0;
}

/* block until a (SIGKILLed) tracee is gone */
static void reap_dead(pid_t tid)
{
	int st;
	for (;;) {
		pid_t r = waitpid(tid, &st, __WALL);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 || !WIFSTOPPED(st))
			return;
	}
}

static int slot_get(struct skas_as *as)
{
	uint64_t v = atomic_load(&as->slots);
	for (;;) {
		if (v == ~0ull)
			return -1;
		int s = __builtin_ctzll(~v);
		if (atomic_compare_exchange_weak(&as->slots, &v, v | (1ull << s)))
			return s;
	}
}

static void slot_put(struct skas_as *as, int s)
{
	atomic_fetch_and(&as->slots, ~(1ull << s));
}

static int probe_readable(pid_t tid, uint64_t addr)
{
	char b;
	struct iovec l = { &b, 1 }, r = { (void *)(uintptr_t)addr, 1 };
	return process_vm_readv(tid, &l, 1, &r, 1, 0) == 1;
}

/* Precise mode: deliver the SIGSEGV to the stub handler on a scratch stack and read the hardware page
   fault error code from the sigframe. Returns 0 and *err, or -1 (use heuristic). */
static int fault_error_code(struct skas_ut *t, const struct user_regs_struct *g, uint64_t *err, uint64_t *cr2)
{
	int slot = slot_get(t->as);
	if (slot < 0)
		return -1;
	int rc = -1, st;
	struct user_regs_struct g2 = *g;
	g2.rsp = STUB_BASE + STUB_SCRATCH_OFF + (uint64_t)(slot + 1) * STUB_SLOT_SIZE - 64;
	if (ptrace(PTRACE_SETREGS, t->tid, 0, &g2) < 0)
		goto out;
	t->xs_valid = 0;  /* signal delivery resets the FPU state for the handler */
	if (ptrace(PTRACE_SYSEMU, t->tid, 0, SIGSEGV) < 0)
		goto out;
	for (;;) {
		if (wait_stopped(t->tid, &st) < 0 || !WIFSTOPPED(st)) {
			t->dead = 1;
			goto out;
		}
		if (WSTOPSIG(st) == (SIGTRAP | 0x80)) {
			if (ptrace(PTRACE_GETREGS, t->tid, 0, &g2) < 0)
				goto out;
			if (g2.rip != STUB_VA(um_skas_stub_segv_syscall) + 2)
				goto out;
			uint64_t v[4];  /* REG_ERR, REG_TRAPNO, REG_OLDMASK, REG_CR2 */
			struct iovec l = { v, sizeof(v) };
			struct iovec r = { (void *)(uintptr_t)(g2.rdx + offsetof(ucontext_t, uc_mcontext.gregs[REG_ERR])), sizeof(v) };
			if (process_vm_readv(t->tid, &l, 1, &r, 1, 0) != (ssize_t)sizeof(v) || v[1] != 14 /* #PF */)
				goto out;
			*err = v[0];
			*cr2 = v[3];
			rc = 0;
			goto out;
		}
		if ((st >> 16) == 0 && WSTOPSIG(st) == KICK_SIG) {
			atomic_store(&t->kick, 1);  /* consumed here; make the next run return INTERRUPT */
			ptrace(PTRACE_SYSEMU, t->tid, 0, 0);
			continue;
		}
		goto out;  /* unexpected; registers are restored by the next run anyway */
	}
out:
	if (G.run_mode == UM_SKAS_RUN_RING && !t->dead) {
		/* the ring-mode sigaction blocks the other event signals while its handler runs; this handler run
		   never returns, so clear the mask again (else the kick could never be delivered) */
		uint64_t m0 = 0;
		ptrace(PTRACE_SETSIGMASK, t->tid, sizeof(m0), &m0);
	}
	slot_put(t->as, slot);
	return rc;
}

static void classify_fault(struct skas_ut *t, const struct user_regs_struct *g, const siginfo_t *si, struct um_uevent *ev)
{
	uint64_t addr = (uint64_t)(uintptr_t)si->si_addr, err = 0, cr2 = 0;
	ev->kind = UM_UEV_FAULT;
	ev->addr = addr;
	uint64_t t0 = PF_T();
	int pr = G.fault_mode == UM_SKAS_FAULT_PRECISE ? fault_error_code(t, g, &err, &cr2) : -1;
	if (t0)
		pf_add(PF_PRECISE, mono_ns() - t0);
	if (pr == 0) {
		ev->esr = (14ull << 32) | (err & 0xffffffffu);  /* trapno 14 (#PF) | error code P=1 W=2 U=4 RSVD=8 I=16 PK=32 */
		ev->addr = cr2;
		ev->not_present = !(err & 1);
		ev->access = (err & 16) ? UM_PROT_EXEC : (err & 2) ? UM_PROT_WRITE : UM_PROT_READ;
		return;
	}
	ev->esr = 0;
	ev->not_present = si->si_code == SEGV_MAPERR;
	if (addr - g->rip < 16)
		ev->access = UM_PROT_EXEC;      /* instruction fetch (may straddle a page) */
	else if (si->si_code != SEGV_MAPERR && probe_readable(t->tid, addr))
		ev->access = UM_PROT_WRITE;     /* present + readable but faulted: must be a write */
	else
		ev->access = UM_PROT_READ;      /* unknown for not-present: a write will fault again as ACCERR */
}

/* Resume the tracee and turn the next stop into an event. */
static void ck_event(struct skas_ut *t, const struct um_uregs *u, const struct um_uevent *ev)
{
	/* a fault inside the span of additive ops not yet known applied is (an upper bound on) a redundant
	   fault: a sibling touched a page whose map was still queued or in flight */
	if (G.defer_mt && ev->kind == UM_UEV_FAULT) {
		const uint64_t hi = atomic_load_explicit(&t->as->add_hi, memory_order_relaxed);
		if (hi && ev->addr < hi && ev->addr >= atomic_load_explicit(&t->as->add_lo, memory_order_relaxed)) {
			atomic_fetch_add_explicit(&dq_refaults, 1, memory_order_relaxed);
			/* the same thread back on the same page right away (the kernel counts it as add_resent) */
			const uint64_t pg = ev->addr & ~0xfffull;
			if (t->add_last_pg == pg)
				atomic_fetch_add_explicit(&dq_rerefaults, 1, memory_order_relaxed);
			t->add_last_pg = pg;
		} else {
			t->add_last_pg = 0;
		}
	}
	if (!CK.mode)
		return;
	if (ev->kind == UM_UEV_SYSCALL)
		ck_exec(t->as, ev->addr, "syscall instruction", t->tid);
	else if (ev->kind == UM_UEV_FAULT && ev->access != UM_PROT_EXEC)
		ck_exec(t->as, u->rip, "faulting instruction", t->tid);
	else if (ev->kind == UM_UEV_EXCEPTION)
		ck_exec(t->as, u->rip, "excepting instruction", t->tid);
	if (ev->kind == UM_UEV_SYSCALL || ev->kind == UM_UEV_EXCEPTION) {
		/* the thread ran natively up to here: a stack the kernel never mapped is suspicious (the
		   symptom of a stale host mapping, or of registers of another thread). Compare the whole map. */
		uint32_t prot = 0;
		pthread_mutex_lock(&t->as->lock);
		if (u->rsp - 8 < STUB_BASE && !sh_lookup(t->as, u->rsp - 8, &prot)) {
			atomic_fetch_add(&CK.rsp_unmapped, 1);
			if (t->as->ck_reports++ < 20)
				fprintf(stderr, "skas check: %s event (pid %d tid %d rip %#lx) with rsp %#lx on a page the kernel has "
					"not mapped\n", ev->kind == UM_UEV_SYSCALL ? "syscall" : "exception", t->as->pid, t->tid,
					(unsigned long)u->rip, (unsigned long)u->rsp);
			ck_maps(t->as, "rsp check", t->tid, u->rsp);
		}
		pthread_mutex_unlock(&t->as->lock);
	}
	if ((CK.mode & 2) || ((CK.mode & 1) && ev->kind == UM_UEV_FAULT)) {
		pthread_mutex_lock(&t->as->lock);
		ck_maps(t->as, ev->kind == UM_UEV_FAULT ? "fault" : "event", t->tid, ev->addr);
		pthread_mutex_unlock(&t->as->lock);
	}
}

static int64_t tracer_run(struct skas_ut *t)
{
	struct um_uregs *u = t->regs;
	struct um_uevent *ev = t->ev;
	memset(ev, 0, sizeof(*ev));
	if (t->dead)
		goto dead_reaped;   /* UM_BOOTEXT_STUB_GONE: the death was seen without a wait (e.g. fault_error_code) */
	struct user_regs_struct g = t->gp;
	u2g(u, &g);
	g.orig_rax = (uint64_t)-1;  /* no syscall restart on the way out */
	if (ptrace(PTRACE_SETREGS, t->tid, 0, &g) < 0) {
		if (errno == ESRCH)
			goto dead;
		return -22;  /* e.g. non-canonical gs_base / rip */
	}
	t->gp = g;
	int rc = set_xstate(t, u);
	if (rc == -ESRCH)
		goto dead;
	if (rc)
		return -22;

resume:
	run_enter(t, 1);
	if (atomic_load(&t->as->dead)) {   /* as_destroy came first: it saw run_n 0, so it did not wait; do not resume */
		run_leave(t);
		goto dead;
	}
	/* pending kick (per thread or per vCPU): return INTERRUPT without resuming. Registers and FP
	   state were applied above, so the returned image == live state even if the caller sends
	   xsave_size = 0 ("keep") next time. */
	if (atomic_exchange(&t->kick, 0) | (t->run_cpu < UM_MAX_CPUS && atomic_exchange(&PC[t->run_cpu].kick, 0))) {
		run_leave(t);
		ev->kind = UM_UEV_INTERRUPT;
		if (!t->xs_valid && get_xstate(t) < 0)  /* after a dropped stale kick the thread has run */
			goto dead;
		u->xsave_size = atomic_load(&G.xsave_size);
		memcpy(u->xsave, t->xs, u->xsave_size);
		return 0;
	}
	int st;
	if (G.defer_check)
		defer_check_entry(t->as, 0);
	if (prof_on)
		t->p_resume = mono_ns();
	if (ptrace(PTRACE_SYSEMU, t->tid, 0, 0) < 0 || wait_stopped(t->tid, &st) < 0) {
		run_leave(t);
		goto dead;
	}
	run_leave(t);
	if (prof_on)
		t->p_stop = mono_ns();
	if (!WIFSTOPPED(st)) {
		t->dead = 1;
		goto dead_reaped;
	}
	if (ptrace(PTRACE_GETREGS, t->tid, 0, &g) < 0)
		goto dead;
	t->gp = g;
	int sig = WSTOPSIG(st), event = st >> 16;
	siginfo_t si;

	if (sig == (SIGTRAP | 0x80)) {
		/* SYSEMU syscall-entry stop: nothing reached Linux. rax reads -ENOSYS; the number is orig_rax */
		g2u(&g, u);
		u->rax = g.orig_rax;
		if (g.rcx == g.rip) {          /* `syscall` sets rcx = return rip */
			ev->kind = UM_UEV_SYSCALL;
			ev->addr = g.rip - 2;
		} else {
			errno = 0;
			long w = ptrace(PTRACE_PEEKTEXT, t->tid, (void *)(uintptr_t)(g.rip - 2), 0);
			uint8_t b0 = (uint8_t)w, b1 = (uint8_t)(w >> 8);
			if (!errno && b0 == 0xcd && b1 == 0x80) {
				/* int $0x80 = Linux ia32 gate (int 0x81/0x82 are #GP and come as SIGSEGV instead).
				   Linux truncates orig_rax to the low 32 bits of rax on this path. */
				ev->kind = UM_UEV_SYSCALL;
				ev->imm16 = 0x80;
				ev->addr = g.rip - 2;
			} else if (!errno && b0 == 0x0f && b1 == 0x05) {
				ev->kind = UM_UEV_SYSCALL;
				ev->addr = g.rip - 2;
			} else {                      /* sysenter (Intel, compat entry) or unknown */
				ev->kind = UM_UEV_EXCEPTION;
				ev->host_signo = SIGILL;
				ev->host_code = 0;
				ev->addr = g.rip;
			}
		}
	} else if (event != 0) {
		g2u(&g, u);                        /* PTRACE_EVENT_STOP (interrupt / group stop) */
		ev->kind = UM_UEV_INTERRUPT;
	} else {
		if (ptrace(PTRACE_GETSIGINFO, t->tid, 0, &si) < 0)
			goto dead;
		g2u(&g, u);
		if (sig == KICK_SIG && si.si_code == SI_TKILL && si.si_pid == G.host_pid) {
			/* kickers set the flag before tgkill; a SIGURG whose flag was already consumed (by the
			   entry check above or an earlier stop) is stale: drop it and keep running */
			if (!(atomic_exchange(&t->kick, 0) |
			      (t->run_cpu < UM_MAX_CPUS && atomic_exchange(&PC[t->run_cpu].kick, 0)))) {
				t->xs_valid = 0;
				goto resume;
			}
			ev->kind = UM_UEV_INTERRUPT;
		} else if (sig == SIGSEGV && (si.si_code == SEGV_MAPERR || si.si_code == SEGV_ACCERR || si.si_code == SEGV_PKUERR)) {
			if (get_xstate(t) < 0)  /* before the precise path disturbs the FPU state */
				goto dead;
			classify_fault(t, &g, &si, ev);
			if (t->dead)
				goto dead_reaped;
			memcpy(u->xsave, t->xs, atomic_load(&G.xsave_size));
			u->xsave_size = atomic_load(&G.xsave_size);
			ck_event(t, u, ev);
			return 0;
		} else if (sig == SIGSEGV || sig == SIGILL || sig == SIGFPE || sig == SIGBUS || sig == SIGTRAP || sig == SIGSYS) {
			ev->kind = UM_UEV_EXCEPTION;
			ev->host_signo = sig;
			ev->host_code = si.si_code;
			ev->addr = g.rip;
			ev->esr = (uint64_t)(uintptr_t)si.si_addr;  /* x86: si_addr (SIGBUS data addr, SIGSYS call addr) */
			if (prof_on)
				prof_exc(sig, si.si_code, g.rip);
		} else {
			ev->kind = UM_UEV_INTERRUPT;   /* stray signal: suppressed */
		}
	}
	if (get_xstate(t) < 0)
		goto dead;
	u->xsave_size = atomic_load(&G.xsave_size);
	memcpy(u->xsave, t->xs, u->xsave_size);
	ck_event(t, u, ev);
	return 0;
dead:
	/* the tracee left its ptrace stop without us: the task was killed (as_destroy) or is broken */
	if (!t->dead) {
		atomic_store(&t->as->dead, 1);
		as_kill(t->as);
		reap_dead(t->tid);
		t->dead = 1;
	}
dead_reaped:
	atomic_store(&t->as->dead, 1);     /* as in ring_run1: XNU kills the whole task for this event */
	as_wait_gone(t->as, 0);
	ev->kind = UM_UEV_DEAD;
	return 0;
}

static void tracer_quit(struct skas_ut *t)
{
	if (t->dead || t->tid <= 0)
		return;
	int st;
	if (!atomic_load(&t->as->dead)) {
		struct user_regs_struct g = t->gp;
		g.rip = STUB_VA(um_skas_stub_exit);
		g.orig_rax = (uint64_t)-1;
		if (ptrace(PTRACE_SETREGS, t->tid, 0, &g) == 0 && ptrace(PTRACE_CONT, t->tid, 0, 0) == 0) {
			for (;;) {
				if (wait_stopped(t->tid, &st) < 0)
					break;
				if (!WIFSTOPPED(st)) {
					t->dead = 1;
					return;
				}
				ptrace(PTRACE_CONT, t->tid, 0, 0);  /* e.g. a queued kick */
			}
		}
		as_kill(t->as);  /* could not end just this thread: the task is broken */
		atomic_store(&t->as->dead, 1);
	}
	reap_dead(t->tid);  /* the whole stub was SIGKILLed */
	t->dead = 1;
}

/* tid is a thread of this AS's stub (tgkill checks the thread group; signal 0 sends nothing) */
static int tid_in_stub(const struct skas_as *as, pid_t tid)
{
	return tid > 0 && syscall(SYS_tgkill, as->pid, tid, 0) == 0;
}

static int tracer_boot(struct skas_ut *t)
{
	uint64_t op[1][7] = { { SYS_clone,
		CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM, 0, 0, 0, 0, 0 } };
	int64_t res = 0;
	_Atomic uint32_t *parked = (_Atomic uint32_t *)(t->as->mb + 0x1000 + MR_PARKED);
	uint32_t seen = atomic_load(parked);
	int rc = mm_call(t->as, (const uint64_t (*)[7])op, 1, &res);
	if (rc)
		return rc;
	t->tid = (pid_t)res;
	/* the clone result comes back through the result page, which Darwin threads of this task can write: the tid
	   must be a thread of this stub, or the tracer could seize another task's thread (checked before the seize, and
	   again once seized, when the tid can no longer be reused) */
	if (!tid_in_stub(t->as, t->tid))
		return -EPROTO;
	if (ptrace(PTRACE_SEIZE, t->tid, 0, PTRACE_O_EXITKILL | PTRACE_O_TRACESYSGOOD) < 0)
		return -errno;
	if (!tid_in_stub(t->as, t->tid)) {
		int st;
		if (ptrace(PTRACE_INTERRUPT, t->tid, 0, 0) == 0 && waitpid(t->tid, &st, __WALL) == t->tid)
			ptrace(PTRACE_DETACH, t->tid, 0, 0);
		return -EPROTO;
	}
	/* wait until the new thread sits in the park loop (its seccomp filter is installed by then). It bumps
	   MR_PARKED and FUTEX_WAKEs right before parking; the counter is only a hint (other threads of this AS,
	   or Darwin code, can bump it too), the rip check below is what counts. */
	for (int tries = 0; tries < 2000; tries++) {
		const struct timespec ms = { 0, 1000000 };
		if (atomic_load(parked) == seen)
			sys_futex((void *)parked, FUTEX_WAIT, seen, &ms);
		seen = atomic_load(parked);
		int st;
		if (ptrace(PTRACE_INTERRUPT, t->tid, 0, 0) < 0)
			return -errno;
		if (wait_stopped(t->tid, &st) < 0 || !WIFSTOPPED(st)) {
			t->dead = 1;
			return -ESRCH;
		}
		if (ptrace(PTRACE_GETREGS, t->tid, 0, &t->gp) < 0)
			return -errno;
		if ((st >> 16) == PTRACE_EVENT_STOP && t->gp.rip >= STUB_VA(um_skas_stub_ready) &&
		    t->gp.rip <= STUB_VA(um_skas_stub_park_end)) {
			if (G.run_mode == UM_SKAS_RUN_RING) {
				uint64_t m0 = 0;  /* ring mode stubs start with the kick signal blocked */
				if (ptrace(PTRACE_SETSIGMASK, t->tid, sizeof(m0), &m0) < 0)
					return -errno;
			}
			return get_xstate(t);
		}
		ptrace(PTRACE_CONT, t->tid, 0, 0);
	}
	return -ETIMEDOUT;
}

static void *tracer_main(void *arg)
{
	struct skas_ut *t = arg;
	pthread_setname_np(pthread_self(), "skas-tracer");
	t->create_rc = tracer_boot(t);
	uint32_t seen = atomic_load(&t->req);
	atomic_fetch_add(&t->done, 1);
	futex_wake_all(&t->done);
	if (t->create_rc) {
		/* creator will see the error and call us no more; leave the thread for as_destroy */
		return NULL;
	}
	for (;;) {
		futex_wait_change(&t->req, seen, 0);
		seen = atomic_load(&t->req);
		if (t->cmd == CMD_QUIT) {
			/* uthread_destroy has already returned (we are detached): finish and free ourselves */
			tracer_quit(t);
			struct skas_as *as = t->as;
			ht_del(&HU, t->h, t);
			t->magic = 0;
			free(t);
			as_put(as);
			atomic_fetch_sub(&RP.pending, 1);
			return NULL;
		}
		if (prof_on)
			t->p_wake = mono_ns();
		t->rc = tracer_run(t);
		if (prof_on) {
			t->p_done = mono_ns();
			if (t->p_resume && t->p_stop >= t->p_resume) {
				pf_add(PF_HIN, t->p_wake - t->p_call);
				pf_add(PF_APPLY, t->p_resume - t->p_wake);
				pf_add(PF_GUEST, t->p_stop - t->p_resume);
				pf_add(PF_DECODE, t->p_done - t->p_stop);
			}
			t->p_resume = t->p_stop = 0;
		}
		atomic_fetch_add(&t->done, 1);
		futex_wake_all(&t->done);
	}
	return NULL;
}

/* ------------------------------------------------------------------ ring mode
   uthread_run without ptrace. The Darwin thread is not traced: its seccomp filter traps every syscall that
   is not one of the stub's own (SIGSYS), and faults, exceptions and the kick arrive as signals too. They all
   run um_skas_stub_sig on the thread's sigaltstack, which lives in the thread's ring slot: a part of the
   AS mailbox memfd that the host maps as well. So the sigframe the kernel builds (all registers, the XSAVE
   image, siginfo, the page-fault error code and cr2) is readable and writable by the host in place. The
   handler stores fs/gs base, bumps RS_EV and waits (spin, then futex) for RS_RUN; the vCPU thread itself
   (no tracer thread, no handoff) reads the frame into um_uregs, and at the next uthread_run writes the new
   registers into the frame and bumps RS_RUN; the handler returns and rt_sigreturn loads them.
   The slot is writable by every thread of the Darwin task: the host reads each field once, checks it, and
   only uses offsets inside the slot. What a task can do to its own slot it could do to its own registers;
   a frame that fails the checks kills the task (ring_broken). */
struct k_ucontext {                     /* the kernel's struct ucontext (x86_64) in the sigframe */
	uint64_t uc_flags, uc_link;
	uint64_t ss_sp;
	int32_t ss_flags, ss_pad;
	uint64_t ss_size;
	uint64_t gregs[23];                 /* struct sigcontext: REG_R8 .. REG_CR2 in glibc's order */
	uint64_t fpstate;
	uint64_t reserved1[8];
	uint64_t uc_sigmask;
};
_Static_assert(sizeof(struct k_ucontext) == 304, "kernel ucontext layout");
_Static_assert(REG_R8 == 0 && REG_RIP == 16 && REG_EFL == 17 && REG_CSGSFS == 18 && REG_CR2 == 22, "gregs order");
#ifndef FP_XSTATE_MAGIC1
#define FP_XSTATE_MAGIC1 0x46505853u
#endif
#define UC_FLAGS_RING 0x7ull            /* UC_FP_XSTATE | UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS */
#define RING_CSGSFS (0x33ull | (0x2bull << 48))  /* cs = __USER_CS, gs = fs = 0, ss = __USER_DS */
#define RS32(rs, off) ((_Atomic uint32_t *)((rs) + (off)))
#define RS64(rs, off) ((volatile uint64_t *)((rs) + (off)))

static _Atomic uint64_t ring_nthreads, ring_nfallback, ring_nbroken, ring_nreused, ring_nstolen;
static uint8_t ring_fp_init[UM_XSAVE_MAX] __attribute__((aligned(64)));
static uint32_t ring_mxcsr_mask = 0xffbf;

/* The sigframe XSAVE layout (size, features, MXCSR mask) and a fresh thread's FP image, from a signal the host
   process takes itself: nothing a task can write feeds them (they are shared by every task). The stubs are
   children of this process on the same kernel, so their frames have this layout; ring_frame checks each one. */
static volatile uint32_t rp_magic, rp_xs, rp_mm;
static volatile uint64_t rp_xf;

static void ring_probe_handler(int sig, siginfo_t *si, void *ucv)
{
	(void)sig;
	(void)si;
	const ucontext_t *uc = ucv;
	const uint8_t *fp = (const uint8_t *)uc->uc_mcontext.fpregs;
	uint32_t m1, xs, mm;
	uint64_t xf;
	if (!fp)
		return;
	memcpy(&mm, fp + 28, 4);
	memcpy(&m1, fp + 464, 4);
	memcpy(&xf, fp + 464 + 8, 8);
	memcpy(&xs, fp + 464 + 16, 4);
	rp_mm = mm;
	rp_xf = xf;
	rp_xs = xs;
	rp_magic = m1;
}

static int ring_layout_init(void)
{
	struct sigaction sa, old;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = ring_probe_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	const int sig = SIGRTMAX;
	if (sigaction(sig, &sa, &old) < 0)
		return -errno;
	sigset_t m, om;
	sigemptyset(&m);
	sigaddset(&m, sig);
	pthread_sigmask(SIG_UNBLOCK, &m, &om);
	syscall(SYS_tgkill, getpid(), (pid_t)syscall(SYS_gettid), sig);  /* delivered before tgkill returns */
	pthread_sigmask(SIG_SETMASK, &om, NULL);
	sigaction(sig, &old, NULL);
	if (rp_magic != FP_XSTATE_MAGIC1 || rp_xs < 576 || rp_xs > UM_XSAVE_MAX)
		return -ENOTSUP;
	atomic_store(&G.xsave_size, rp_xs);
	G.xfeatures = rp_xf;
	if (rp_mm)
		ring_mxcsr_mask = rp_mm;
	memset(ring_fp_init, 0, sizeof(ring_fp_init));     /* XSTATE_BV 0: every component in its init state */
	const uint16_t fcw = 0x37f;
	const uint32_t mxcsr = 0x1f80;
	memcpy(ring_fp_init, &fcw, 2);
	memcpy(ring_fp_init + 24, &mxcsr, 4);
	memcpy(ring_fp_init + 28, &ring_mxcsr_mask, 4);
	return 0;
}

static inline uint64_t ring_sva(uint32_t slot)
{
	return STUB_BASE + STUB_RING_OFF + (uint64_t)slot * RING_SLOT_SIZE;
}

static inline uint8_t *ring_hva(struct skas_as *as, uint32_t slot)
{
	return as->mb + MB_RING_FOFF + (size_t)slot * RING_SLOT_SIZE;
}

static inline int is_canon(uint64_t v)
{
	return (uint64_t)((int64_t)(v << 16) >> 16) == v;
}

/* under as->lock: a slot whose thread is parked (its uthread was destroyed), else a fresh one, -1 = none */
static int ring_alloc_locked(struct skas_as *as, int *reuse)
{
	for (uint32_t w = 0; w < 2; w++)
		if (as->ring_idle[w]) {
			int b = __builtin_ctzll(as->ring_idle[w]);
			as->ring_idle[w] &= ~(1ull << b);
			*reuse = 1;
			return (int)(w * 64 + (uint32_t)b);
		}
	for (uint32_t i = 0; i < RING_NSLOTS; i++)
		if (!(as->ring_used[i >> 6] & (1ull << (i & 63)))) {
			as->ring_used[i >> 6] |= 1ull << (i & 63);
			*reuse = 0;
			return (int)i;
		}
	return -1;
}

/* park = 1: the slot's thread stays parked for reuse; 0: the slot has no thread (any more) */
static void ring_release(struct skas_as *as, uint32_t slot, int park)
{
	pthread_mutex_lock(&as->lock);
	if (park)
		as->ring_idle[slot >> 6] |= 1ull << (slot & 63);
	else
		as->ring_used[slot >> 6] &= ~(1ull << (slot & 63));
	pthread_mutex_unlock(&as->lock);
}

/* wake every vCPU waiting for an event of this (dying) task */
static void ring_wake_all(struct skas_as *as)
{
	pthread_mutex_lock(&as->lock);
	for (uint32_t i = 0; i < RING_NSLOTS; i++)
		if (as->ring_used[i >> 6] & (1ull << (i & 63)))
			sys_futex((void *)RS32(ring_hva(as, i), RS_EV), FUTEX_WAKE, INT32_MAX, NULL);
	pthread_mutex_unlock(&as->lock);
}

/* called on vCPU threads, which take signals: a poll that fails (EINTR) says nothing about the stub */
static int ring_alive(struct skas_as *as)
{
	if (atomic_load(&as->dead))
		return 0;
	if (as->wpidfd >= 0) {
		struct pollfd p = { as->wpidfd, POLLIN, 0 };
		if (poll(&p, 1, 0) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR)))
			return 0;
	}
	return 1;
}

#define RING_KICK_TIMEOUT_NS 5000000000ull

/* wait until the stub posts an event after `seen`: 0; -1 if the task is gone; -2 if the thread ignored a kick
   for RING_KICK_TIMEOUT_NS (a task can block the kick signal or move its sigaltstack with a forged
   rt_sigreturn; without the timeout it could hold this vCPU forever) */
static __thread int t_nospin;    /* this uthread_run is a kernel half's (um_skas_uthread_run_nospin): no fault spin,
                                    the futex wait at once */

static int ring_wait_ev(struct skas_ut *t, uint32_t seen, uint32_t spin_ns)
{
	_Atomic uint32_t *ev = RS32(t->rs, RS_EV), *hs = RS32(t->rs, RS_HSLEEP);
	uint64_t kick_since = 0;
	if (spin_ns) {
		const uint64_t s0 = mono_ns(), end = s0 + spin_ns;
		unsigned i = 0;
		while (atomic_load_explicit(ev, memory_order_acquire) == seen) {
			__builtin_ia32_pause();
			if ((++i & 63) == 0 && mono_ns() > end)
				break;
		}
		if (prof_on) {
			atomic_fetch_add_explicit(&rg_spins, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&rg_spin_ns, mono_ns() - s0, memory_order_relaxed);
			if (atomic_load_explicit(ev, memory_order_acquire) == seen)
				atomic_fetch_add_explicit(&rg_spin_miss, 1, memory_order_relaxed);
		}
	}
	if (prof_on && atomic_load_explicit(ev, memory_order_acquire) == seen)
		atomic_fetch_add_explicit(&rg_hsleep, 1, memory_order_relaxed);
	while (atomic_load_explicit(ev, memory_order_acquire) == seen) {
		atomic_store(hs, 1);               /* seq_cst: ordered before the re-check (stub: lock incl, then load) */
		if (atomic_load(ev) == seen) {
			const struct timespec ts = { 0, 20 * 1000 * 1000 };
			long r = sys_futex((void *)ev, FUTEX_WAIT, seen, &ts);
			if (r < 0 && errno == ETIMEDOUT && atomic_load(ev) == seen) {
				if (!ring_alive(t->as) || atomic_load(RS32(t->rs, RS_TID)) == 0) {
					atomic_store(hs, 0);
					return -1;
				}
				if (atomic_load(&t->kick) || (t->run_cpu < UM_MAX_CPUS && atomic_load(&PC[t->run_cpu].kick))) {
					uint64_t now = mono_ns();
					if (!kick_since) {
						kick_since = now;
					} else if (now - kick_since > RING_KICK_TIMEOUT_NS) {
						atomic_store(hs, 0);
						return -2;
					}
					syscall(SYS_tgkill, t->as->pid, t->tid, KICK_SIG);  /* again: harmless if stale */
				} else {
					kick_since = 0;
				}
			}
		}
		atomic_store(hs, 0);
		if (atomic_load(ev) == seen && atomic_load(&t->as->dead))
			return -1;
	}
	return 0;
}

/* check the frame of the event just posted; sets t->uc_off/fp_off. -1: not a frame the kernel wrote. */
static int ring_frame(struct skas_ut *t, uint32_t *sig, siginfo_t *si)
{
	const uint8_t *rs = t->rs;
	const uint64_t base = ring_sva(t->slot), lo = base + RS_ALT, hi = base + RING_SLOT_SIZE;
	const uint64_t ucva = *RS64(rs, RS_UC), iva = *RS64(rs, RS_INFO);
	const uint32_t hs = atomic_load(&G.xsave_size);
	*sig = atomic_load(RS32(rs, RS_SIG));
	if (ucva < lo || ucva > hi - sizeof(struct k_ucontext) || (ucva & 7) || iva < lo || iva > hi - sizeof(siginfo_t) ||
	    (iva & 7))
		return -1;
	const uint64_t fpva = ((const volatile struct k_ucontext *)(rs + (ucva - base)))->fpstate;
	if (fpva < lo || (fpva & 63) || hs < 576 || fpva > hi - hs - 4)
		return -1;
	const uint8_t *fp = rs + (fpva - base);
	uint32_t m1, xs;
	memcpy(&m1, fp + 464, 4);
	memcpy(&xs, fp + 464 + 16, 4);
	if (m1 != FP_XSTATE_MAGIC1 || xs != hs)
		return -1;
	memcpy(si, rs + (iva - base), sizeof(*si));
	t->uc_off = (uint32_t)(ucva - base);
	t->fp_off = (uint32_t)(fpva - base);
	t->as->ring_uc[t->slot] = t->uc_off;
	t->as->ring_fpo[t->slot] = t->fp_off;
	return 0;
}

#include "sysrw.h"
#include "sysrw_liblink.h"

/* an XSAVE image XRSTOR (in rt_sigreturn) takes: else -1 (the caller gets EINVAL, as PTRACE_SETREGSET gives) */
static int ring_xsave_ok(const uint8_t *x)
{
	uint32_t mxcsr;
	uint64_t bv, cbv, rsv[6];
	memcpy(&mxcsr, x + 24, 4);
	memcpy(&bv, x + 512, 8);
	memcpy(&cbv, x + 520, 8);
	memcpy(rsv, x + 528, sizeof(rsv));
	if ((mxcsr & ~ring_mxcsr_mask) || (bv & ~G.xfeatures) || cbv)
		return -1;
	for (int i = 0; i < 6; i++)
		if (rsv[i])
			return -1;
	return 0;
}

static int __attribute__((noinline)) ring_put_xsave_padded(uint8_t *fp, const struct um_uregs *u, uint32_t hs)
{
	uint8_t b[UM_XSAVE_MAX] __attribute__((aligned(64)));
	memset(b, 0, hs);
	memcpy(b, u->xsave, u->xsave_size < hs ? u->xsave_size : hs);
	if (u->xsave_size < 576)
		*(uint64_t *)(b + 512) |= 3;  /* legacy x87+SSE state present */
	if (ring_xsave_ok(b))
		return -1;
	memcpy(fp, b, 464);               /* [464, 512) is the kernel's fx_sw_bytes: keep it */
	memcpy(fp + 512, b + 512, hs - 512);
	return 0;
}

/* u -> the frame of the last event (the thread's next state) */
static int ring_apply(struct skas_ut *t, const struct um_uregs *u)
{
	uint8_t *rs = t->rs;
	if (!is_canon(u->rip) || !is_canon(u->fs_base) || !is_canon(u->gs_base))
		return -1;
	if (t->rw_kind) {
		if (rw_apply(t, u))
			return 0;
		if (rw_force_frame(t))
			return -2;
	}
	const uint32_t hs = atomic_load(&G.xsave_size);
	uint8_t *fp = rs + t->fp_off;
	if (u->xsave_size == hs) {
		/* unchanged (the usual case): leave the frame alone, so its cache lines stay where the stub's
		   XRSTOR will read them */
		if (memcmp(fp, u->xsave, hs) != 0) {
			if (ring_xsave_ok(u->xsave))
				return -1;
			memcpy(fp, u->xsave, 464);
			memcpy(fp + 512, u->xsave + 512, hs - 512);
		}
	} else if (u->xsave_size && ring_put_xsave_padded(fp, u, hs)) {
		return -1;
	}                                  /* xsave_size 0 = keep: the frame holds the live image */
	struct k_ucontext *uc = (struct k_ucontext *)(rs + t->uc_off);
	uint64_t *g = uc->gregs;
	g[REG_R8] = u->r8; g[REG_R9] = u->r9; g[REG_R10] = u->r10; g[REG_R11] = u->r11;
	g[REG_R12] = u->r12; g[REG_R13] = u->r13; g[REG_R14] = u->r14; g[REG_R15] = u->r15;
	g[REG_RDI] = u->rdi; g[REG_RSI] = u->rsi; g[REG_RBP] = u->rbp; g[REG_RBX] = u->rbx;
	g[REG_RDX] = u->rdx; g[REG_RAX] = u->rax; g[REG_RCX] = u->rcx; g[REG_RSP] = u->rsp;
	g[REG_RIP] = u->rip; g[REG_EFL] = u->rflags;
	g[REG_CSGSFS] = RING_CSGSFS;       /* input selectors are ignored, as with PTRACE_SETREGS */
	/* the rest of the frame is restored by rt_sigreturn too: force what the kernel wrote (a task could have
	   changed it to block the kick, or move its altstack) */
	uc->uc_flags = UC_FLAGS_RING;
	uc->ss_sp = ring_sva(t->slot) + RS_ALT;
	uc->ss_flags = 0;
	uc->ss_size = RING_SLOT_SIZE - RS_ALT;
	uc->fpstate = ring_sva(t->slot) + t->fp_off;
	uc->uc_sigmask = 0;
	*RS64(rs, RS_FSB) = rw_fs_in(t, u->fs_base);
	*RS64(rs, RS_GSB) = u->gs_base;
	atomic_store(RS32(rs, RS_CMD), 0);
	atomic_store_explicit(RS32(rs, RS_NAP), 0, memory_order_relaxed);  /* ordered by the RS_RUN bump */
	return 0;
}

/* frame of the event -> u */
static void ring_get(struct skas_ut *t, struct um_uregs *u)
{
	const uint8_t *rs = t->rs;
	uint64_t g[23];
	memcpy(g, ((const struct k_ucontext *)(rs + t->uc_off))->gregs, sizeof(g));
	u->r8 = g[REG_R8]; u->r9 = g[REG_R9]; u->r10 = g[REG_R10]; u->r11 = g[REG_R11];
	u->r12 = g[REG_R12]; u->r13 = g[REG_R13]; u->r14 = g[REG_R14]; u->r15 = g[REG_R15];
	u->rdi = g[REG_RDI]; u->rsi = g[REG_RSI]; u->rbp = g[REG_RBP]; u->rbx = g[REG_RBX];
	u->rdx = g[REG_RDX]; u->rax = g[REG_RAX]; u->rcx = g[REG_RCX]; u->rsp = g[REG_RSP];
	u->rip = g[REG_RIP]; u->rflags = g[REG_EFL];
	u->cs = (g[REG_CSGSFS] & 0xffff) == 0x33 ? 0x2b : (g[REG_CSGSFS] & 0xffff);
	u->fs = 0; u->gs = 0;
	u->fs_base = rw_fs_out(t, *RS64(rs, RS_FSB));
	u->gs_base = *RS64(rs, RS_GSB);
	u->xsave_size = atomic_load(&G.xsave_size);
	memcpy(u->xsave, rs + t->fp_off, u->xsave_size);
}

static void ring_classify(struct skas_ut *t, uint32_t sig, const siginfo_t *si, const struct um_uregs *u,
			  struct um_uevent *ev, const uint64_t *g)
{
	if (sig == SIGSYS && si->si_code == 1 /* SYS_SECCOMP */ && (uint64_t)(uintptr_t)si->si_call_addr == u->rip) {
		/* a trapped syscall instruction; rax was rolled back to the syscall number by seccomp */
		ev->kind = UM_UEV_SYSCALL;
		ev->addr = u->rip - 2;
		if (si->si_arch != AUDIT_ARCH_X86_64) {
			uint8_t b[2] = { 0, 0 };
			struct iovec l = { b, 2 }, r = { (void *)(uintptr_t)(u->rip - 2), 2 };
			if (process_vm_readv(t->as->pid, &l, 1, &r, 1, 0) == 2 && b[0] == 0xcd && b[1] == 0x80) {
				ev->imm16 = 0x80;  /* int $0x80 */
			} else {                   /* sysenter (Intel, compat entry) or unknown */
				ev->kind = UM_UEV_EXCEPTION;
				ev->host_signo = SIGILL;
				ev->host_code = 0;
				ev->addr = u->rip;
			}
		}
	} else if (sig == SIGSEGV && (si->si_code == SEGV_MAPERR || si->si_code == SEGV_ACCERR || si->si_code == SEGV_PKUERR)) {
		uint64_t err = g[REG_ERR], cr2 = g[REG_CR2], addr = (uint64_t)(uintptr_t)si->si_addr;
		ev->kind = UM_UEV_FAULT;
		if (g[REG_TRAPNO] == 14) {         /* the precise path's answer, free: it is in the frame already */
			ev->esr = (14ull << 32) | (err & 0xffffffffu);
			ev->addr = cr2;
			ev->not_present = !(err & 1);
			ev->access = (err & 16) ? UM_PROT_EXEC : (err & 2) ? UM_PROT_WRITE : UM_PROT_READ;
		} else {
			ev->addr = addr;
			ev->not_present = si->si_code == SEGV_MAPERR;
			ev->access = addr - u->rip < 16 ? UM_PROT_EXEC : UM_PROT_READ;
		}
	} else if (sig == SIGSEGV || sig == SIGILL || sig == SIGFPE || sig == SIGBUS || sig == SIGTRAP || sig == SIGSYS) {
		ev->kind = UM_UEV_EXCEPTION;
		ev->host_signo = (int32_t)sig;
		ev->host_code = si->si_code;
		ev->addr = u->rip;
		ev->esr = (uint64_t)(uintptr_t)si->si_addr;  /* SIGSYS: si_call_addr (same union slot) */
		if (prof_on)
			prof_exc((int)sig, si->si_code, u->rip);
	} else {
		ev->kind = UM_UEV_INTERRUPT;       /* the kick, or a stray signal: suppressed */
	}
}

/* Ring-mode wait hint. How long XNU takes to answer an event (uthread_run return -> next resume of the same stub thread, by any uthread in N:M mode)
   is learnt per class: Darwin syscall number (class in rax bits 24-25, number in the low 10 bits) or event kind. When
   the class's moving average is above G.nap_ns, the host sets RS_NAP right after it reads the event, and the stub
   handler stops spinning and sleeps: a spin that would run out anyway costs CPU and saves nothing. Classes that
   XNU answers quickly keep the full stub spin, so their resume needs no futex wake. Races between vCPUs on an entry
   only blur the average. */
enum { KT_FAULT, KT_EXC, KT_INTR, KT_N = 4096 };
#define NM_STEAL_US_DEFAULT 1000u   /* N:M: see nm_lease */
#define NM_DEFAULT       0        /* N:M ring uthreads (see nm_lease), opt-in XNU_UM_SKAS_NM=1: off by default:
                                     it makes cold app launches slower */
#define NAP_DEFAULT_NS   15000u   /* 15 us: at the run-macos sspin of 5 us it mostly saves stub CPU; it lets a longer sspin pay */
#define WSPIN_DEFAULT_NS 0u
#define ASPIN_DEFAULT    0        /* adaptive vCPU spin: opt-in, XNU_UM_SKAS_ASPIN=1;
                                     0 = off */
static _Atomic uint32_t kt_ewma[KT_N];       /* ns, moving average (1/8 weight per sample, each sample capped at
                                                twice G.nap_ns: a few slow answers of a fast class, from a timer
                                                interrupt or a cache miss in hostfs, must not make it nap) */
static _Atomic uint64_t kt_n[KT_N], kt_ns[KT_N];  /* profile mode only */

static inline uint32_t kt_class(const struct um_uevent *ev, uint64_t rax)
{
	if (ev->kind == UM_UEV_SYSCALL)
		return (uint32_t)(((rax >> 24) & 3) << 10 | (rax & 1023)) | (ev->imm16 ? 3u << 10 : 0);
	return ev->kind == UM_UEV_FAULT ? KT_FAULT : ev->kind == UM_UEV_EXCEPTION ? KT_EXC : KT_INTR;
}

static inline void kt_learn(struct skas_ut *t, uint64_t now)
{
	struct skas_as *as = t->as;
	const uint32_t s = t->slot;
	if (!as->ring_kt_t[s])
		return;
	const uint32_t k = as->ring_kt_idx[s];
	const uint64_t d = now - as->ring_kt_t[s], c = d < 2ull * G.nap_ns ? d : 2ull * G.nap_ns;
	if (G.nap_ns) {
		_Atomic uint32_t *e = &kt_ewma[k];
		const uint32_t o = atomic_load_explicit(e, memory_order_relaxed);
		atomic_store_explicit(e, (uint32_t)((int64_t)o + ((int64_t)c - (int64_t)o) / 8), memory_order_relaxed);
	}
	if (G.tspin_ns && t->ts_tag[k & 7] == (uint16_t)(k + 1)) {
		/* samples capped at 4x the budget (one slow answer must not make a fast class nap for
		   long); weight 1/4, the first sample is taken as is */
		const uint64_t cap = 4ull * G.tspin_ns, c4 = d < cap ? d : cap;
		uint32_t *e = &t->ts_ew[k & 7];
		*e = *e == UINT32_MAX ? (uint32_t)c4 : (uint32_t)((int64_t)*e + ((int64_t)c4 - (int64_t)*e) / 4);
	}
	if (prof_on) {
		atomic_fetch_add_explicit(&kt_n[k], 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&kt_ns[k], d, memory_order_relaxed);
	}
	as->ring_kt_t[s] = 0;
}

/* Fault spin: default on; XNU_UM_SKAS_FAULT_SPIN=0 turns it off. The stub sleeps through nearly every page fault and its next event comes
   10-25 us after the resume, so the usual vCPU spin (5 us) is burnt for nothing there. With this set, the resume that answers a
   fault spins FS_NS when this thread's recent ones came back within about that time and at most half of the CPUs carry a
   vCPU (in guest code now or within the last ms), else not at all. The stub's wait for its op batch then spins about 10 us before
   the futex, not up to 0x4000 pauses. The rule sees only this guest's vCPUs, not other load on the host. */
#define FS_NS 20000u
#define FS_V 16
static struct {
	_Atomic uint32_t *on;           /* NULL = not configured */
	_Atomic uint32_t fixed;
	uint32_t ncpu;
	uint64_t ms_tk, miss_tk;        /* tsc ticks: 1 ms; a fault resume longer than this was not worth a spin */
	struct { _Atomic uint64_t at; } __attribute__((aligned(64))) v[FS_V];   /* 0 never, UINT64_MAX in guest code, else tsc of its last return */
} FS;

static void fs_init(void)
{
	const char *p = getenv("XNU_UM_SKAS_FAULT_SPIN");
	cpu_set_t m;
	if ((p && *p && atoi(p) <= 0) || !G.spin_ns || G.coloc || sched_getaffinity(0, sizeof(m), &m))
		return;
	const uint64_t m0 = mono_ns(), c0 = __builtin_ia32_rdtsc();
	const struct timespec ts = { 0, 5 * 1000 * 1000 };
	nanosleep(&ts, NULL);
	const uint64_t m1 = mono_ns(), c1 = __builtin_ia32_rdtsc();
	if (m1 <= m0 || c1 <= c0)
		return;
	FS.ms_tk = (c1 - c0) * 1000000ull / (m1 - m0);
	FS.miss_tk = FS.ms_tk * (FS_NS + 6000) / 1000000;       /* + the wakes on the way */
	FS.ncpu = (uint32_t)CPU_COUNT(&m);
	atomic_store(&FS.fixed, 1);
	FS.on = &FS.fixed;
	fprintf(stderr, "skas: fault spin on: the vCPU spins up to %u us after a page fault while CPUs are free "
		"(XNU_UM_SKAS_FAULT_SPIN)\n", FS_NS / 1000);
}

static int fs_room(void)
{
	const uint64_t now = __builtin_ia32_rdtsc();
	uint32_t n = 0;
	for (uint32_t i = 0; i < FS_V; i++) {
		const uint64_t at = atomic_load_explicit(&FS.v[i].at, memory_order_relaxed);
		n += at == UINT64_MAX || (at && (int64_t)(now - at) < (int64_t)FS.ms_tk);
	}
	return 2 * n <= FS.ncpu;
}

static int64_t ring_run1(struct skas_ut *t, struct um_uregs *u, struct um_uevent *ev)
{
	struct skas_as *as = t->as;
	uint8_t *rs = t->rs;
	memset(ev, 0, sizeof(*ev));
	if (t->dead || atomic_load(&as->dead))
		goto dead;
	if (G.nap_ns || G.tspin_ns)
		kt_learn(t, mono_ns());
	if (G.coloc) {
		/* co-located handoff: the stub thread and this vCPU thread never run at the same time, so they can share
		   one CPU: a futex wake then puts the woken one on this CPU's run queue and the waker's FUTEX_WAIT
		   switches to it, with no IPI to an idle CPU (the vCPU threads are pinned, see cpu.c) */
		const int c = sched_getcpu();
		if (c >= 0 && c + 1 != as->ring_pin1[t->slot]) {
			cpu_set_t m;
			CPU_ZERO(&m);
			CPU_SET(c, &m);
			if (sched_setaffinity(t->tid, sizeof(m), &m) == 0)
				as->ring_pin1[t->slot] = c + 1;
		}
	}
	if (__builtin_expect((u->rflags & 0x100) && RL.on, 0) && rwl_step(as))
		goto dead;                      /* single step runs on the original library pages */
	{
		const int ar = ring_apply(t, u);
		if (ar == -2)
			goto dead;              /* no frame from a parked trampoline: the task is gone or broken */
		if (ar)
			return -22;
	}
resume:
	run_enter(t, 0);
	if (atomic_load(&as->dead)) {   /* as_destroy came first: it saw run_n 0, so it did not wait; do not resume */
		run_leave(t);
		goto dead;
	}
	/* pending kick: return INTERRUPT without resuming (the frame holds the applied state) */
	if (atomic_exchange(&t->kick, 0) | (t->run_cpu < UM_MAX_CPUS && atomic_exchange(&PC[t->run_cpu].kick, 0))) {
		run_leave(t);
		ev->kind = UM_UEV_INTERRUPT;
		if (t->rw_kind) {
			u->xsave_size = 0;      /* live in the parked trampoline's registers, or waiting in the slot */
			if (t->rw_full & 2) {
				u->xsave_size = atomic_load(&G.xsave_size);
				memcpy(u->xsave, rs + RS_ALT, u->xsave_size);
			}
			return 0;
		}
		u->xsave_size = atomic_load(&G.xsave_size);
		memcpy(u->xsave, rs + t->fp_off, u->xsave_size);
		return 0;
	}
	uint64_t t0 = prof_on ? mono_ns() : 0;
	uint32_t seen = atomic_load(RS32(rs, RS_EV));
	uint32_t own = 0;
	/* queued as ops go with this resume (see struct skas_as). another uthread's resume may have sent
	   them just now; its batch must be complete before this thread's user code runs, so wait for it. */
	/* Also for a sole uthread: the stub's wait is bounded, and this resume clears RS_CMD */
	if (atomic_load(&as->dq_n) || atomic_load(&as->chain)) {
		pthread_mutex_lock(&as->lock);
		uint32_t q = atomic_load(&as->dq_n);
		if (q) {
			chain_collect_locked(as);
			if (!atomic_load(&as->dead)) {
				/* the mm thread and this thread are woken together; the handler waits until the mm
				   thread reports the batch in RS_MMD (= RS_CMD) */
				/* (the handler reads RS_CMD only after the RS_RUN bump below) */
#ifdef UM_SKAS_TEST_HOOKS
				{   /* TEST ONLY: an unaligned address makes the op fail (EINVAL) without changing anything */
					const uint32_t fk = atomic_exchange(&th_fail_chain, 0);
					if (fk && fk <= q) {
						as->dq[fk - 1][1] |= 1;
						int p = as->pid;   /* forge exactly this chain's collect (an earlier one is read above) */
						if (atomic_compare_exchange_strong(&th_forge_arm, &p, 0))
							atomic_store(&th_forge_res, as->pid);
					}
				}
#endif
				atomic_store(RS32(rs, RS_CMD), mb_post(as, (const uint64_t (*)[7])as->dq, q, t->slot + 1));
				as->chain = q;
				atomic_store(&as->chain_hard, atomic_load(&as->dq_hard));
				own = q;
				atomic_fetch_add(&dq_chains, 1);
#ifdef UM_SKAS_TEST_HOOKS
				tq_add(TQ_CHAIN, as, q, __LINE__, __func__);
#endif
			}
			atomic_store(&as->dq_n, 0);
			atomic_store(&as->dq_hard, 0);
		} else if (atomic_load(&as->chain)) {
			chain_collect_locked(as);
			atomic_fetch_add(&dq_waits, 1);
		}
		pthread_mutex_unlock(&as->lock);
	}
	if (G.defer_check)
		defer_check_entry(as, own);
	const int fs = FS.on != NULL && !t_nospin && t->run_cpu < FS_V;   /* fault spin: vCPU threads only, not kernel halves */
	uint64_t fs_t0 = 0;
	uint32_t spin = t_nospin ? 0 : G.spin_ns;     /* a kernel half (um_skas_uthread_run_nospin): the futex at once */
	if (fs) {
		const uint32_t on = atomic_load_explicit(FS.on, memory_order_relaxed);
		atomic_store_explicit(&FS.v[t->run_cpu].at, UINT64_MAX, memory_order_relaxed);
		atomic_store_explicit(RS32(rs, RS_MSPIN), on ? 2 * G.stub_spin_iters : 0, memory_order_relaxed);
		if (t->fs_fault) {
			fs_t0 = __builtin_ia32_rdtsc();
			if (on)
				spin = t->fs_miss < 160 && fs_room() ? FS_NS : 0;
		}
	}
	atomic_fetch_add(RS32(rs, RS_RUN), 1);
	/* the spin only pays when this uthread's user code traps back within it. When its runs (moving
	   average, samples capped at 4x the spin) are longer than twice the spin, sleep at once: the spin would burn a
	   host CPU that the stub thread itself, or another vCPU's guest code, needs. A resume that wakes a sleeping stub
	   thread keeps its spin and is not sampled: its wait is the stub's wakeup, not the user run. */
	const int ssl = atomic_load(RS32(rs, RS_SSLEEP)) != 0;
	const uint64_t r0 = G.aspin && spin && !ssl ? mono_ns() : 0;
	if (r0 && t->ur_ewma > 2u * spin) {
		spin = 0;
		if (prof_on)
			atomic_fetch_add_explicit(&rg_spin_skip, 1, memory_order_relaxed);
	}
	if (ssl) {
		sys_futex((void *)RS32(rs, RS_RUN), FUTEX_WAKE, 1, NULL);
		/* the stub thread must be scheduled again first (an IPI to an idle CPU here): wait for its event a bit
		   longer before sleeping, or a second futex wake (stub -> vCPU) is on the path */
		if (spin)
			spin += G.wspin_ns;
		if (prof_on)
			atomic_fetch_add_explicit(&rg_swake, 1, memory_order_relaxed);
	}
	if (prof_on)
		atomic_fetch_add_explicit(&rg_resumes, 1, memory_order_relaxed);
	int w = ring_wait_ev(t, seen, spin);
	if (fs) {
		const uint64_t now = __builtin_ia32_rdtsc();
		atomic_store_explicit(&FS.v[t->run_cpu].at, now, memory_order_relaxed);
		if (fs_t0 && w == 0)            /* learnt whether it spun or slept */
			t->fs_miss = (t->fs_miss * 7 + (now - fs_t0 > FS.miss_tk ? 256 : 0)) / 8;
	}
	if (r0) {
		const uint64_t d = mono_ns() - r0, cap = 4ull * G.spin_ns, c = d < cap ? d : cap;
		t->ur_ewma = (uint32_t)((int64_t)t->ur_ewma + ((int64_t)c - (int64_t)t->ur_ewma) / 8);
	}
	if (w < 0) {
		/* UM_BOOTEXT_STUB_GONE: the wait ended without an event from the stub (as_destroy's dead, the stub not
		   alive, or a kick ignored): its thread may still be in user code until a kill lands. This uthread stays
		   counted in run_n, so as_destroy waits too, until the whole stub is gone; as_wait_gone sends the kill itself
		   (pidfd, idempotent) and ends the host after 30 s if the stub cannot exit (e.g. stuck in D state). */
		if (w == -2 && atomic_fetch_add(&ring_nbroken, 1) < 20)
			fprintf(stderr, "skas: stub %d tid %d ignored the kick for %llu s (kick signal blocked by the task?): "
				"killed\n", as->pid, t->tid, RING_KICK_TIMEOUT_NS / 1000000000ull);
		atomic_store(&as->dead, 1);
		TDX_VCPU();
		as_wait_gone(as, 0);
		run_leave(t);
		if (t0)
			pf_add(PF_GUEST, mono_ns() - t0);
		goto dead;
	}
	run_leave(t);
	if (t0)
		pf_add(PF_GUEST, mono_ns() - t0);
	uint32_t sig;
	siginfo_t si;
	if (RW.on) {
		as->ring_rwk[t->slot] = t->rw_kind = atomic_load(RS32(rs, RS_KIND)) != 0;
		if (t->rw_kind) {
			if (rw_get(t, u, ev))
				goto broken;
			goto got;
		}
	}
	if (ring_frame(t, &sig, &si) < 0)
		goto broken;
	ring_get(t, u);
	if (sig == KICK_SIG) {
		/* as in tracer_run: a kick whose flag was already consumed is stale: keep running */
		if (si.si_code == SI_TKILL && si.si_pid == G.host_pid &&
		    !(atomic_exchange(&t->kick, 0) | (t->run_cpu < UM_MAX_CPUS && atomic_exchange(&PC[t->run_cpu].kick, 0))))
			goto resume;
		ev->kind = UM_UEV_INTERRUPT;
	} else {
		ring_classify(t, sig, &si, u, ev, ((const struct k_ucontext *)(rs + t->uc_off))->gregs);
		if (__builtin_expect(RW.hist != NULL, 0) && ev->kind == UM_UEV_SYSCALL)
			atomic_fetch_add_explicit(&RW.hist[(u->rax >> 24 & 3) << 10 | (u->rax & 0x3ff)], 1, memory_order_relaxed);
	}
got:
	if (G.nap_ns || G.tspin_ns) {
		const uint32_t k = as->ring_kt_idx[t->slot] = kt_class(ev, u->rax);
		int nap;
		if (G.tspin_ns) {
			/* spin-through: the stub spins up to the budget (RS_SPIN, see ring_create) unless this
			   thread's answers for this class take longer on average; a class not seen yet spins */
			const uint32_t i = k & 7;
			if (t->ts_tag[i] != (uint16_t)(k + 1)) {
				t->ts_tag[i] = (uint16_t)(k + 1);
				t->ts_ew[i] = UINT32_MAX;
			}
			nap = t->ts_ew[i] != UINT32_MAX && t->ts_ew[i] > G.tspin_ns;
			if (prof_on)
				atomic_fetch_add_explicit(nap ? &rg_tnap : t->ts_ew[i] == UINT32_MAX ? &rg_tnew : &rg_tspin, 1,
							  memory_order_relaxed);
		} else {
			nap = atomic_load_explicit(&kt_ewma[k], memory_order_relaxed) > G.nap_ns;
		}
		if (nap) {
			atomic_store_explicit(RS32(rs, RS_NAP), 1, memory_order_relaxed);
			if (prof_on)
				atomic_fetch_add_explicit(&rg_naps, 1, memory_order_relaxed);
		}
	}
	ck_event(t, u, ev);
	t->fs_fault = ev->kind == UM_UEV_FAULT;
	if (G.nap_ns || G.tspin_ns)
		as->ring_kt_t[t->slot] = mono_ns();
	return 0;
broken:
	if (atomic_fetch_add(&ring_nbroken, 1) < 20)
		fprintf(stderr, "skas: ring slot %u of stub %d (tid %d) holds no valid sigframe: the task broke its stub; "
			"killed\n", t->slot, as->pid, t->tid);
	atomic_store(&as->dead, 1);
	as_kill(as);
dead:
	/* XNU kills the whole task for this event, also if only this thread is gone: its siblings must stop before we return */
	atomic_store(&as->dead, 1);
	as_wait_gone(as, 0);
	t->dead = 1;
	ev->kind = UM_UEV_DEAD;
	return 0;
}

/* create the stub thread of a ring uthread and wait for its first (boot) event. 0, -ENOSPC (no free slot:
   the caller falls back to ptrace) or -errno (the task is broken). */
static int ring_create(struct skas_ut *t)
{
	struct skas_as *as = t->as;
	int reuse = 0;
	pthread_mutex_lock(&as->lock);
	int slot = ring_alloc_locked(as, &reuse);
	if (slot >= 0 && t->ring_nm)
		atomic_store(&as->ring_busy[slot], 1);   /* N:M: no other uthread leases it while its thread boots */
	pthread_mutex_unlock(&as->lock);
	if (slot < 0)
		return -ENOSPC;
	uint8_t *rs = ring_hva(as, (uint32_t)slot);
	const uint64_t sva = ring_sva((uint32_t)slot);
	as->ring_kt_t[slot] = 0;
	if (reuse) {
		/* the parked thread of a destroyed uthread: it waits in its handler; give it a clean FP state */
		uint32_t sig;
		siginfo_t si;
		t->rs = rs;
		t->slot = (uint32_t)slot;
		t->tid = as->ring_tid[slot];
		if (as->ring_rwk[slot] && rw_force_frame(t))
			return -EPROTO;
		as->ring_rwk[slot] = 0;
		if (ring_frame(t, &sig, &si) < 0)
			return -EPROTO;
		const uint32_t hs = atomic_load(&G.xsave_size);
		memcpy(rs + t->fp_off, ring_fp_init, 464);
		memcpy(rs + t->fp_off + 512, ring_fp_init + 512, hs - 512);
		atomic_fetch_add(&ring_nreused, 1);
		return 0;
	}
	memset(rs, 0, RS_ALT);
	as->ring_pin1[slot] = 0;
	as->ring_rwk[slot] = 0;
	rw_slot_range(rs);
	*RS64(rs, RS_SS) = sva + RS_ALT;                    /* stack_t: ss_sp, ss_flags (0), ss_size */
	*RS64(rs, RS_SS + 16) = RING_SLOT_SIZE - RS_ALT;
	atomic_store(RS32(rs, RS_SPIN), G.tspin_iters > G.stub_spin_iters ? G.tspin_iters : G.stub_spin_iters);
	t->rs = rs;
	t->slot = (uint32_t)slot;
	uint64_t op[1][7] = { { SYS_clone,
		CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_CHILD_SETTID |
		CLONE_CHILD_CLEARTID, 0, 0, sva + RS_TID, 0, 0 } };
	int64_t res = 0;
	int rc = mm_call(as, (const uint64_t (*)[7])op, 1, &res);
	if (rc) {
		ring_release(as, (uint32_t)slot, 0);
		atomic_store(&as->ring_busy[slot], 0);
		t->rs = NULL;
		return rc;
	}
	t->tid = (pid_t)res;                                 /* from the task-writable result page: check it */
	if (!tid_in_stub(as, t->tid)) {
		fprintf(stderr, "skas: ring uthread of stub %d (slot %d): clone result %d is not a thread of the stub\n",
			as->pid, slot, t->tid);
		return -EPROTO;
	}
	as->ring_tid[slot] = t->tid;
	/* boot event: the new thread runs ud2 at um_skas_stub_ring_boot on its sigaltstack */
	uint64_t t0 = mono_ns();
	while (atomic_load(RS32(rs, RS_EV)) == 0) {
		if (!ring_alive(as) || mono_ns() - t0 > 2000000000ull) {
			fprintf(stderr, "skas: ring uthread %d of stub %d (slot %d): no boot event after %llu ms (task alive %d, "
				"dead flag %d, tid word %u)\n", t->tid, as->pid, slot,
				(unsigned long long)((mono_ns() - t0) / 1000000), ring_alive(as), atomic_load(&as->dead),
				atomic_load(RS32(rs, RS_TID)));
			return -ETIMEDOUT;
		}
		const struct timespec ms = { 0, 10 * 1000 * 1000 };
		atomic_store(RS32(rs, RS_HSLEEP), 1);
		if (atomic_load(RS32(rs, RS_EV)) == 0)
			sys_futex((void *)RS32(rs, RS_EV), FUTEX_WAIT, 0, &ms);
		atomic_store(RS32(rs, RS_HSLEEP), 0);
	}
	uint32_t sig;
	siginfo_t si;
	if (ring_frame(t, &sig, &si) < 0 || sig != SIGILL ||
	    ((struct k_ucontext *)(rs + t->uc_off))->gregs[REG_RIP] != STUB_VA(um_skas_stub_ring_boot)) {
		fprintf(stderr, "skas: ring uthread %d of stub %d (slot %d): bad boot event (signal %u)\n", t->tid, as->pid,
			slot, sig);
		return -EPROTO;
	}
	atomic_fetch_add(&ring_nthreads, 1);
	return 0;
}

/* N:M ring mode (XNU_UM_SKAS_NM=1). A Linux thread costs about 35 KiB of host kernel memory (kernel stack, task
   and seccomp structures) whether it runs or not, and a task's Darwin threads mostly wait in XNU. So a ring uthread
   owns no stub thread: each uthread_run leases one of its task's stub threads (slots). Between events a stub
   thread only holds the frame of its last event, and the caller keeps the registers, so any uthread of the task
   can be resumed on it: ring_apply writes every register into the frame. The FP image is the one exception: XNU
   passes it only when it changed it (xsave_size 0 = keep), so the frame is where it lives. When a slot is taken
   over, its owner's image is saved first (fpsave) and put into the next slot it runs on. A task has as many stub
   threads as it ever had uthreads running at once, at most one per vCPU in practice, instead of one per uthread. */
static void nm_fp_put(uint8_t *fp, const uint8_t *img, uint32_t hs)
{
	memcpy(fp, img, 464);                 /* [464, 512) is the kernel's fx_sw_bytes: keep it */
	memcpy(fp + 512, img + 512, hs - 512);
}

static void nm_bind(struct skas_ut *t, uint32_t s)
{
	struct skas_as *as = t->as;
	t->slot = s;
	t->rs = ring_hva(as, s);
	t->tid = as->ring_tid[s];
	t->uc_off = as->ring_uc[s];
	t->fp_off = as->ring_fpo[s];
}

/* lease a slot for one run of t: 0, or -errno (the task is then unusable) */
static int nm_lease(struct skas_ut *t)
{
	struct skas_as *as = t->as;
	uint32_t s = t->slot, z = 0;
	if (s < RING_NSLOTS && atomic_load(&as->ring_owner[s]) == t &&
	    atomic_compare_exchange_strong(&as->ring_busy[s], &z, 1)) {
		if (atomic_load(&as->ring_owner[s]) == t)
			return 0;                     /* the usual case: its own slot; its FP image is in the frame */
		atomic_store(&as->ring_busy[s], 0);
	}
	const uint32_t hs = atomic_load(&G.xsave_size);
	pthread_mutex_lock(&as->lock);
	if (s < RING_NSLOTS && atomic_load(&as->ring_owner[s]) == t) {
		/* still its own: a stale lease attempt by a former user of the slot holds it for a moment */
		for (z = 0; !atomic_compare_exchange_weak(&as->ring_busy[s], &z, 1); z = 0)
			__builtin_ia32_pause();
		pthread_mutex_unlock(&as->lock);
		return 0;
	}
	/* a slot without an owner first; else the slot idle longest, if idle at least nm_steal_ns (its owner waits in
	   XNU, not in a short syscall it is about to come back from: taking that one would only make the owner take
	   another next, a slot ping-pong with an FP copy and a stub wakeup each); else one more stub thread; and only
	   when the task has no slot left, the slot idle longest */
	int pick = -1;
	const uint64_t now = mono_ns();
	for (int pass = 0; pass < 3 && pick < 0; pass++) {
		if (pass == 2) {
			pthread_mutex_unlock(&as->lock);
			const uint8_t st = t->fp_state;
			int rc = ring_create(t);         /* sets rs, slot, tid and the boot frame's offsets; busy from allocation */
			pthread_mutex_lock(&as->lock);
			if (!rc) {
				atomic_store(&as->ring_busy[t->slot], 1);
				atomic_store(&as->ring_owner[t->slot], t);
				pthread_mutex_unlock(&as->lock);
				if (st == 2) {
					t->fp_state = 0;         /* the new thread's FP state is the initial one */
					return 0;
				}
				goto fp;
			}
			if (rc != -ENOSPC) {
				pthread_mutex_unlock(&as->lock);
				return rc;
			}
		}
		for (int tries = 0; tries < 4 && pick < 0; tries++) {
			int cand = -1;
			uint64_t best = UINT64_MAX;
			for (uint32_t i = 0; i < RING_NSLOTS; i++) {
				if (!(as->ring_used[i >> 6] & (1ull << (i & 63))) || atomic_load(&as->ring_busy[i]))
					continue;
				struct skas_ut *o = atomic_load(&as->ring_owner[i]);
				if (pass == 0) {
					if (o)
						continue;
					cand = (int)i;
					break;
				}
				uint64_t it = __atomic_load_n(&as->ring_idle_t[i], __ATOMIC_RELAXED);
				if (pass == 1 && (it > now || now - it < G.nm_steal_ns))
					continue;                    /* idle too briefly: its owner is about to come back */
				if (it < best) {
					best = it;
					cand = (int)i;
				}
			}
			if (cand < 0)
				break;
			z = 0;
			if (!atomic_compare_exchange_strong(&as->ring_busy[cand], &z, 1))
				continue;                    /* leased under us (fast path): look again */
			struct skas_ut *o = atomic_load(&as->ring_owner[cand]);
			if (pass == 0 && o) {
				atomic_store(&as->ring_busy[cand], 0);
				continue;
			}
			if (o) {
				/* o waits in XNU (its slot is idle): keep its FP image for its next run */
				if (!o->fpsave && posix_memalign((void **)&o->fpsave, 64, UM_XSAVE_MAX)) {
					o->fpsave = NULL;
					atomic_store(&as->ring_busy[cand], 0);
					pthread_mutex_unlock(&as->lock);
					return -ENOMEM;
				}
				memcpy(o->fpsave, ring_hva(as, (uint32_t)cand) + as->ring_fpo[cand], hs);
				o->fp_state = 1;
				o->slot = UINT32_MAX;
				atomic_fetch_add(&ring_nstolen, 1);
			}
			atomic_store(&as->ring_owner[cand], t);
			pick = cand;
		}
	}
	pthread_mutex_unlock(&as->lock);
	if (pick < 0)
		return -ENOSPC;                      /* every one of RING_NSLOTS stub threads is running a uthread */
	nm_bind(t, (uint32_t)pick);
	atomic_fetch_add(&ring_nreused, 1);
fp:
	if (t->fp_state == 1)
		nm_fp_put(t->rs + t->fp_off, t->fpsave, hs);
	else if (t->fp_state == 2)
		nm_fp_put(t->rs + t->fp_off, ring_fp_init, hs);
	t->fp_state = 0;
	return 0;
}

static int64_t ip_run(struct skas_ut *t, struct um_uregs *u, struct um_uevent *ev);
static int64_t ip_fpsync(struct skas_ut *t, struct um_uregs *u);
static int64_t ring_run(struct skas_ut *t, struct um_uregs *u, struct um_uevent *ev)
{
	if (!t->ring_nm || t->dead || atomic_load(&t->as->dead))
		return ring_run1(t, u, ev);
	int rc = nm_lease(t);
	if (rc) {
		if (atomic_fetch_add(&ring_nbroken, 1) < 20)
			fprintf(stderr, "skas: no stub thread for a uthread of stub %d (%d): task killed\n", t->as->pid, rc);
		atomic_store(&t->as->dead, 1);
		as_kill(t->as);
		return ring_run1(t, u, ev);     /* -> UM_UEV_DEAD */
	}
	if (t->run_cpu < UM_MAX_CPUS)       /* the caller stored the tid before the lease */
		atomic_store(&PC[t->run_cpu].cur, ((uint64_t)(uint32_t)t->as->pid << 32) | (uint32_t)t->tid);
	int64_t r = ring_run1(t, u, ev);
	__atomic_store_n(&t->as->ring_idle_t[t->slot], mono_ns(), __ATOMIC_RELAXED);
	atomic_store_explicit(&t->as->ring_busy[t->slot], 0, memory_order_release);
	return r;
}

/* uthread_destroy of a ring uthread: its thread is parked in its handler (between runs) and stays there,
   for the next uthread_create of the task */
static void ring_destroy(struct skas_ut *t)
{
	if (t->ring_nm) {
		/* N:M: the stub thread stays with the task for the next run of any of its uthreads */
		pthread_mutex_lock(&t->as->lock);
		if (t->slot < RING_NSLOTS && atomic_load(&t->as->ring_owner[t->slot]) == t)
			atomic_store(&t->as->ring_owner[t->slot], NULL);
		pthread_mutex_unlock(&t->as->lock);
		return;
	}
	ring_release(t->as, t->slot, !t->dead && !atomic_load(&t->as->dead));
}

/* A destroyed ring uthread has no tracer thread whose exit would delay its free: keep the last few structs
   around, so that a racing uthread_kick that looked the handle up just before the destroy touches valid memory. */
static struct {
	pthread_mutex_t lk;
	struct skas_ut *q[256];
	uint32_t n;
} GY = { .lk = PTHREAD_MUTEX_INITIALIZER };

static void ut_bury(struct skas_ut *t)
{
	atomic_fetch_add_explicit(&al_ut_buried, 1, memory_order_relaxed);
	pthread_mutex_lock(&GY.lk);
	struct skas_ut *old = GY.q[GY.n % 256];
	GY.q[GY.n % 256] = t;
	GY.n++;
	pthread_mutex_unlock(&GY.lk);
	if (old)
		free(old->fpsave);
	free(old);
}

static int64_t ip_ut_create(struct skas_as *as, um_uthread_t *out);
static int64_t ut_create_real(um_as_t h, um_uthread_t *out)
{
	struct skas_as *as = as_get(h);
	if (!as || !out)
		return -22;
	if (atomic_load(&as->dead))
		return -3;
	if (as->ip)
		return ip_ut_create(as, out);
	struct skas_ut *t;
	if (G.run_mode == UM_SKAS_RUN_RING) {
		const size_t rsz = offsetof(struct skas_ut, xs);  /* no tracer, no FP buffers */
		if (posix_memalign((void **)&t, 64, rsz))
			return -12;
		memset(t, 0, rsz);
		t->magic = UT_MAGIC;
		t->as = as;
		t->run_cpu = UINT32_MAX;
		atomic_fetch_add(&as->refs, 1);
		if (G.nm) {
			/* N:M: no stub thread of its own; each run leases one (or makes one, see nm_lease) */
			t->ring_nm = 1;
			t->slot = UINT32_MAX;
			t->fp_state = 2;
			pthread_mutex_lock(&as->lock);
			int first = 1;
			for (uint32_t w = 0; w < (RING_NSLOTS + 63) / 64; w++)
				first &= as->ring_used[w] == 0;
			pthread_mutex_unlock(&as->lock);
			if (first) {
				/* the task's first uthread makes its stub thread now, as in 1:1 mode: the as pool does this in the
				   background, so a new process's first run needs no clone */
				int rc = ring_create(t);
				if (rc) {
					if (t->tid > 0) {
						atomic_store(&as->dead, 1);
						as_kill(as);
					}
					if (t->rs) {
						ring_release(as, t->slot, 0);
						atomic_store(&as->ring_busy[t->slot], 0);
					}
					t->magic = 0;
					free(t);
					as_put(as);
					return -skas_e2d(rc == -ENOSPC ? EAGAIN : -rc);
				}
				atomic_store(&as->ring_owner[t->slot], t);
				atomic_store_explicit(&as->ring_busy[t->slot], 0, memory_order_release);
				t->fp_state = 0;
			}
			pthread_mutex_lock(&as->lock);
			as->nut++;
			as->sole = as->nut == 1 ? t : NULL;
			as->sole_running = &t->running;
			pthread_mutex_unlock(&as->lock);
			atomic_fetch_add_explicit(&al_ut_made, 1, memory_order_relaxed);
			t->h = ht_add(&HU, t);
			if (!t->h) {
				skas_uthread_destroy_ptr(t);
				return -12;
			}
			*out = t->h;
			return 0;
		}
		int rc = ring_create(t);
		if (rc == 0) {
			pthread_mutex_lock(&as->lock);
			as->nut++;
			as->sole = as->nut == 1 ? t : NULL;
			as->sole_running = &t->running;
			pthread_mutex_unlock(&as->lock);
			atomic_fetch_add_explicit(&al_ut_made, 1, memory_order_relaxed);
			t->h = ht_add(&HU, t);
			if (!t->h) {
				skas_uthread_destroy_ptr(t);
				return -12;
			}
			*out = t->h;
			return 0;
		}
		if (t->tid > 0) {
			/* half-created: the thread exists but never reported in; the task is unusable */
			atomic_store(&as->dead, 1);
			as_kill(as);
		}
		if (t->rs)
			ring_release(as, t->slot, 0);
		t->magic = 0;
		free(t);
		as_put(as);
		if (rc != -ENOSPC)
			return -skas_e2d(-rc);
		atomic_fetch_add(&ring_nfallback, 1);  /* more threads than ring slots: this one is traced */
	}
	if (posix_memalign((void **)&t, 64, sizeof(*t)))
		return -12;
	memset(t, 0, sizeof(*t));
	t->magic = UT_MAGIC;
	t->as = as;
	t->run_cpu = UINT32_MAX;
	atomic_fetch_add(&as->refs, 1);
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 256 * 1024);
	int e = pthread_create(&t->thr, &at, tracer_main, t);
	pthread_attr_destroy(&at);
	if (e) {
		as_put(as);
		free(t);
		return -skas_e2d(e);
	}
	futex_wait_change(&t->done, 0, 0);
	if (t->create_rc) {
		int rc = t->create_rc;
		pthread_join(t->thr, NULL);
		if (t->tid > 0 && !t->dead) {
			/* half-created thread: we cannot end it alone; it is parked in stub code. Detaching would
			   leave it untraced but parked; killing the task is the safe option. */
			atomic_store(&as->dead, 1);
			as_kill(as);
		}
		t->magic = 0;
		as_put(as);
		free(t);
		return -skas_e2d(-rc);
	}
	pthread_mutex_lock(&as->lock);
	as->nut++;
	as->sole = NULL;                   /* a traced uthread: no queued ops for this task any more */
	pthread_mutex_unlock(&as->lock);
	atomic_fetch_add_explicit(&al_ut_made, 1, memory_order_relaxed);
	t->h = ht_add(&HU, t);
	if (!t->h) {
		skas_uthread_destroy_ptr(t);
		return -12;
	}
	*out = t->h;
	return 0;
}

/* ------------------------------------------------------------------ pool of ready address spaces
   A background thread keeps P.want blank address spaces, each with its first uthread already parked
   and seized, so as_create + uthread_create (Darwin fork) are a queue pop when the pool is warm.
   After POOL_FAILS failures in a row (e.g. the process is out of fds) the pool switches off: as_create still works
   on demand. It is not off for good: the pool thread tries one address space again after a pause of 1 s, doubling
   up to 60 s, and switches back on at the first success (pause reset). One stderr line per switch. */
#define POOL_MAX 16
#define POOL_FAILS 8
#define POOL_PAUSE0_MS 1000u
#define POOL_PAUSE_MAX_MS 60000u
static struct {
	pthread_mutex_t lk;
	pthread_cond_t cv;
	struct skas_as *q[POOL_MAX];
	int n, want, fails;
	int off;                     /* switched off after POOL_FAILS failures; retried after pause_ms */
	unsigned pause_ms, retries;  /* current pause; failed retries while off */
	uint64_t off_ns;             /* when it switched off */
	pthread_t thr;
} P = { .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
static _Atomic uint64_t pool_offs, pool_ons;  /* switches, for stats and the host test */

static int as_alive(struct skas_as *as)
{
	if (atomic_load(&as->dead))
		return 0;
	if (as->pidfd >= 0) {
		struct pollfd p = { as->pidfd, POLLIN, 0 };
		if (poll(&p, 1, 0) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR)))  /* -1 EINTR: unknown, alive */
			return 0;
	}
	return 1;
}

static void *pool_main(void *arg)
{
	(void)arg;
	pthread_setname_np(pthread_self(), "skas-pool");
	pthread_mutex_lock(&P.lk);
	for (;;) {
		while (!P.off && P.n >= P.want)
			pthread_cond_wait(&P.cv, &P.lk);
		const unsigned pause = P.off ? P.pause_ms : 0;
		pthread_mutex_unlock(&P.lk);
		if (pause)
			usleep(pause * 1000u);  /* off: one attempt per pause, nothing else to do meanwhile */
		um_as_t h = 0;
		um_uthread_t u = 0;
		int64_t rc = as_create_real(&h);
		if (rc == 0 && (rc = ut_create_real(h, &u)) == 0)
			atomic_store(&as_get(h)->pre, ut_get(u));
		else if (h)
			skas_as_destroy(h);
		pthread_mutex_lock(&P.lk);
		if (rc) {
			if (P.off) {
				P.retries++;
				P.pause_ms = P.pause_ms * 2 < POOL_PAUSE_MAX_MS ? P.pause_ms * 2 : POOL_PAUSE_MAX_MS;
				continue;
			}
			if (++P.fails >= POOL_FAILS) {
				P.off = 1;
				P.pause_ms = POOL_PAUSE0_MS;
				P.retries = 0;
				P.off_ns = mono_ns();
				atomic_fetch_add(&pool_offs, 1);
				fprintf(stderr, "skas: pool of ready address spaces off after %d failures in a row (last %lld); "
				        "as_create works on demand, retry in %u ms\n", P.fails, (long long)rc, P.pause_ms);
				continue;
			}
			pthread_mutex_unlock(&P.lk);
			usleep(10000);
			pthread_mutex_lock(&P.lk);
			continue;
		}
		if (P.off) {
			atomic_fetch_add(&pool_ons, 1);
			fprintf(stderr, "skas: pool of ready address spaces on again after %llu ms off (%u failed retries)\n",
			        (unsigned long long)((mono_ns() - P.off_ns) / 1000000), P.retries);
			P.off = 0;
			P.pause_ms = 0;
		}
		P.fails = 0;
		if (P.n < POOL_MAX)
			P.q[P.n++] = as_get(h);
		else
			skas_as_destroy(h);
	}
	return NULL;
}

static int64_t skas_as_create(um_as_t *out)
{
	if (!G.inited || !out)
		return -22;
	for (;;) {
		struct skas_as *as = NULL;
		pthread_mutex_lock(&P.lk);
		if (P.n) {
			as = P.q[--P.n];
			pthread_cond_signal(&P.cv);
		}
		pthread_mutex_unlock(&P.lk);
		if (!as)
			break;
		if (as_alive(as)) {
			if (CK.mode) {
				pthread_mutex_lock(&as->lock);
				ck_maps(as, "as_create (pool)", 0, 0);
				pthread_mutex_unlock(&as->lock);
			}
			*out = as->h;
			return 0;
		}
		skas_as_destroy(as->h);
	}
	int64_t r = as_create_real(out);
	if (r == 0 && CK.mode) {
		struct skas_as *as = as_get(*out);
		pthread_mutex_lock(&as->lock);
		ck_maps(as, "as_create", 0, 0);
		pthread_mutex_unlock(&as->lock);
	}
	return r;
}

static int64_t skas_uthread_create(um_as_t h, um_uthread_t *out)
{
	struct skas_as *as = as_get(h);
	if (as && out) {
		struct skas_ut *pre = atomic_exchange(&as->pre, NULL);
		if (pre) {
			*out = pre->h;
			return 0;
		}
	}
	return ut_create_real(h, out);
}

/* fine profile, vCPU side. Per-vCPU-thread time split: uthread_run, cpu_idle, hfs_*, rest (XNU code). */
static __thread uint64_t pv_last_ret, pv_last_ut;
static __thread uint32_t pv_last_kind;
enum { PV_RUN, PV_IDLE, PV_HFS, PV_N };
static _Atomic uint64_t pv_ns[PV_N];
static _Atomic uint64_t pv_first, pv_lastseen;
static struct um_hostops pw_orig;
static _Atomic int pw_done;
enum { PH_ROOT, PH_LOOKUP, PH_GETATTR, PH_SETATTR, PH_READ, PH_WRITE, PH_CREATE, PH_REMOVE, PH_RENAME, PH_LINK, PH_READLINK,
       PH_READDIR, PH_GETXATTR, PH_SETXATTR, PH_LISTXATTR, PH_RMXATTR, PH_FSYNC, PH_STATFS, PH_CLOSE, PH_READDIRPLUS,
       PH_SETATTR2, PH_WRITE2, PH_IDLE, PH_N };
static const char *const ph_name[PH_N] = { "hfs_root", "hfs_lookup", "hfs_getattr", "hfs_setattr", "hfs_read",
	"hfs_write", "hfs_create", "hfs_remove", "hfs_rename", "hfs_link", "hfs_readlink", "hfs_readdir", "hfs_getxattr",
	"hfs_setxattr", "hfs_listxattr", "hfs_removexattr", "hfs_fsync", "hfs_statfs", "hfs_close", "hfs_readdirplus",
	"hfs_setattr2", "hfs_write2", "cpu_idle" };
static _Atomic uint64_t ph_n[PH_N], ph_ns[PH_N], ph_bytes[PH_N];
#define PW(idx, ret, name, params, args)                                                \
	static ret pw_##name params                                                       \
	{                                                                                 \
		uint64_t t0 = mono_ns();                                                  \
		ret r = pw_orig.name args;                                                \
		uint64_t pw_d = mono_ns() - t0;                                           \
		atomic_fetch_add_explicit(&ph_n[idx], 1, memory_order_relaxed);           \
		atomic_fetch_add_explicit(&ph_ns[idx], pw_d, memory_order_relaxed);       \
		atomic_fetch_add_explicit(&pv_ns[PV_HFS], pw_d, memory_order_relaxed);    \
		if (r > 0 && (idx == PH_READ || idx == PH_WRITE || idx == PH_READDIR ||   \
			      idx == PH_READDIRPLUS || idx == PH_WRITE2))                     \
			atomic_fetch_add_explicit(&ph_bytes[idx], (uint64_t)r, memory_order_relaxed); \
		return r;                                                                 \
	}
PW(PH_ROOT, int64_t, hfs_root, (uint32_t e, um_hfd_t *o), (e, o))
PW(PH_LOOKUP, int64_t, hfs_lookup, (um_hfd_t d, const char *n, uint32_t f, um_hfd_t *o, struct um_hfs_attr *a), (d, n, f, o, a))
PW(PH_GETATTR, int64_t, hfs_getattr, (um_hfd_t f, struct um_hfs_attr *a), (f, a))
PW(PH_SETATTR, int64_t, hfs_setattr, (um_hfd_t f, const struct um_hfs_attr *a, uint32_t m), (f, a, m))
PW(PH_READ, int64_t, hfs_read, (um_hfd_t f, uint64_t o, void *b, uint64_t l), (f, o, b, l))
PW(PH_WRITE, int64_t, hfs_write, (um_hfd_t f, uint64_t o, const void *b, uint64_t l), (f, o, b, l))
PW(PH_CREATE, int64_t, hfs_create, (um_hfd_t d, const char *n, uint32_t m, uint32_t ty, const char *lt, um_hfd_t *o, struct um_hfs_attr *a), (d, n, m, ty, lt, o, a))
PW(PH_REMOVE, int64_t, hfs_remove, (um_hfd_t d, const char *n, uint32_t isd), (d, n, isd))
PW(PH_RENAME, int64_t, hfs_rename, (um_hfd_t fd, const char *f, um_hfd_t td, const char *to, uint32_t fl), (fd, f, td, to, fl))
PW(PH_LINK, int64_t, hfs_link, (um_hfd_t f, um_hfd_t td, const char *to), (f, td, to))
PW(PH_READLINK, int64_t, hfs_readlink, (um_hfd_t f, char *b, uint64_t l), (f, b, l))
PW(PH_READDIR, int64_t, hfs_readdir, (um_hfd_t d, uint64_t *c, void *b, uint64_t l), (d, c, b, l))
PW(PH_GETXATTR, int64_t, hfs_getxattr, (um_hfd_t f, const char *n, void *b, uint64_t l), (f, n, b, l))
PW(PH_SETXATTR, int64_t, hfs_setxattr, (um_hfd_t f, const char *n, const void *b, uint64_t l, uint32_t fl), (f, n, b, l, fl))
PW(PH_LISTXATTR, int64_t, hfs_listxattr, (um_hfd_t f, char *b, uint64_t l), (f, b, l))
PW(PH_RMXATTR, int64_t, hfs_removexattr, (um_hfd_t f, const char *n), (f, n))
PW(PH_FSYNC, int64_t, hfs_fsync, (um_hfd_t f), (f))
PW(PH_STATFS, int64_t, hfs_statfs, (um_hfd_t f, struct um_hfs_statfs *st), (f, st))
PW(PH_CLOSE, int64_t, hfs_close, (um_hfd_t f), (f))
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
PW(PH_READDIRPLUS, int64_t, hfs_readdirplus, (um_hfd_t d, uint64_t *c, void *b, uint64_t l), (d, c, b, l))
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
PW(PH_SETATTR2, int64_t, hfs_setattr2, (um_hfd_t f, const struct um_hfs_attr *a, uint32_t m, struct um_hfs_attr *o), (f, a, m, o))
PW(PH_WRITE2, int64_t, hfs_write2, (um_hfd_t f, uint64_t o, const void *b, uint64_t l, struct um_hfs_attr *a), (f, o, b, l, a))
#endif
#undef PW
static void pw_cpu_idle(uint32_t cpu, uint64_t deadline)
{
	uint64_t t0 = mono_ns();
	pw_orig.cpu_idle(cpu, deadline);
	uint64_t d = mono_ns() - t0;
	atomic_fetch_add_explicit(&ph_n[PH_IDLE], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&ph_ns[PH_IDLE], d, memory_order_relaxed);
	atomic_fetch_add_explicit(&pv_ns[PV_IDLE], d, memory_order_relaxed);
}

/* Wrap the other modules' cpu_idle and hfs_* entries for timing. Done lazily at the first uthread_run, when every
   module has installed (hostfs installs after skas). Only with XNU_UM_SKAS_STATS; measurement only. */
static void pw_install(void)
{
	if (atomic_exchange(&pw_done, 1))
		return;
	struct um_hostops *o = G.ops;
	pw_orig = *o;
#define W(n) if (o->n) o->n = pw_##n
	W(hfs_root); W(hfs_lookup); W(hfs_getattr); W(hfs_setattr); W(hfs_read); W(hfs_write); W(hfs_create);
	W(hfs_remove); W(hfs_rename); W(hfs_link); W(hfs_readlink); W(hfs_readdir); W(hfs_getxattr); W(hfs_setxattr);
	W(hfs_listxattr); W(hfs_removexattr); W(hfs_fsync); W(hfs_statfs); W(hfs_close); W(cpu_idle);
#ifdef UM_HOSTOPS_HFS_READDIRPLUS
	W(hfs_readdirplus);
#endif
#ifdef UM_HOSTOPS_HFS_ATTR2
	W(hfs_setattr2); W(hfs_write2);
#endif
#undef W
	atomic_store(&pv_first, mono_ns());
}

/* Called by the runtime glue after every other host module installed its ops (skas_module.c, priority 900): the
   runtime copies the table into the kernel-facing one (with host-stack thunks) after the modules, so the hfs_* and
   cpu_idle wrappers must be in place by then. The lazy call below only serves direct libumskas users. */
void um_skas_prof_late_install(void)
{
	if (prof_on)
		pw_install();
}

static void prof_vcpu_enter(struct skas_ut *t)
{
	uint64_t now = mono_ns();
	if (!atomic_load_explicit(&pw_done, memory_order_relaxed))
		pw_install();
	t->p_call = now;
	if (pv_last_ret && pv_last_ut == t->h)
		pf_add(PF_KERN0 + (pv_last_kind & 7), now - pv_last_ret);
}

static void prof_vcpu_leave(struct skas_ut *t, uint32_t kind)
{
	uint64_t now = mono_ns();
	if (t->p_done && now >= t->p_done)
		pf_add(PF_HOUT, now - t->p_done);
	atomic_fetch_add_explicit(&pv_ns[PV_RUN], now - t->p_call, memory_order_relaxed);
	atomic_store_explicit(&pv_lastseen, now, memory_order_relaxed);
	pv_last_ret = now;
	pv_last_ut = t->h;
	pv_last_kind = kind;
}

static void prof_dump(void)
{
	if (!prof_on)
		return;
	char line[512];
	int n = snprintf(line, sizeof(line), "skas profile (count, total ms, mean us):\n");
	if (write(2, line, line_len(n, sizeof(line))) < 0)
		return;
	for (int i = 0; i < PF_N; i++) {
		uint64_t c = atomic_load(&pf_n[i]), ns = atomic_load(&pf_ns[i]);
		if (!c)
			continue;
		n = snprintf(line, sizeof(line), "  %-20s %9lu %10.1f %9.2f\n", pf_name[i], (unsigned long)c, ns / 1e6,
			     ns / 1e3 / (double)c);
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	for (int i = 0; i < PH_N; i++) {
		uint64_t c = atomic_load(&ph_n[i]), ns = atomic_load(&ph_ns[i]), b = atomic_load(&ph_bytes[i]);
		if (!c)
			continue;
		n = snprintf(line, sizeof(line), "  %-20s %9lu %10.1f %9.2f", ph_name[i], (unsigned long)c, ns / 1e6,
			     ns / 1e3 / (double)c);
		if (b && n > 0 && (size_t)n < sizeof(line))
			n += snprintf(line + n, sizeof(line) - (size_t)n, "  (%.1f MiB)", b / 1048576.0);
		if (n > 0 && (size_t)n < sizeof(line) - 1) {
			line[n++] = '\n';
			line[n] = 0;
		}
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	for (int sg = 0; sg < 32; sg++)
		for (int c = 0; c < 8; c++) {
			uint64_t k = atomic_load(&pf_exc_n[sg][c]);
			if (!k)
				continue;
			n = snprintf(line, sizeof(line), "  EXCEPTION sig %-2d code %s %9lu  (first rip %#lx)\n", sg,
				     c == 7 ? "SI_KERNEL" : (const char[][2]){ "0", "1", "2", "3", "4", "5", "6" }[c],
				     (unsigned long)k, (unsigned long)atomic_load(&pf_exc_rip[sg][c]));
			if (write(2, line, line_len(n, sizeof(line))) < 0)
				return;
		}
	uint64_t nb = atomic_load(&ab_n[AB_BATCH]);
	if (nb) {
		static const char *const abn[AB_NAMES] = { "as_batch total", "  as->lock wait", "  under the lock",
			"  mailbox trip", "  stub mm thread" };
		n = snprintf(line, sizeof(line), "  as_batch: %lu batches, %lu waited for as->lock (max %.1f us), %lu queued"
			     "\n", (unsigned long)nb, (unsigned long)atomic_load(&ab_contended),
			     atomic_load(&ab_lockw_max) / 1e3, (unsigned long)atomic_load(&ab_deferred));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
		for (int i = 0; i < AB_NAMES; i++) {
			uint64_t c = atomic_load(&ab_n[i]), ns = atomic_load(&ab_ns[i]);
			if (!c)
				continue;
			n = snprintf(line, sizeof(line), "  %-20s %9lu %10.1f %9.2f\n", abn[i], (unsigned long)c, ns / 1e6,
				     ns / 1e3 / (double)c);
			if (write(2, line, line_len(n, sizeof(line))) < 0)
				return;
		}
		static const char *const aon[AO_N] = { "mmap", "mprotect", "munmap", "other" };
		for (int k = 0; k < AO_N && tsc_per_ns > 0; k++) {
			uint64_t c = atomic_load(&ao_n[k]);
			if (!c)
				continue;
			n = snprintf(line, sizeof(line), "    stub %-9s %9lu ops, mean %7.2f us, max %9.1f us, %lu over 20 us\n",
				     aon[k], (unsigned long)c, atomic_load(&ao_cyc[k]) / tsc_per_ns / 1e3 / (double)c,
				     atomic_load(&ao_max[k]) / tsc_per_ns / 1e3, (unsigned long)atomic_load(&ao_slow[k]));
			if (write(2, line, line_len(n, sizeof(line))) < 0)
				return;
		}
	}
	uint64_t f = atomic_load(&pv_first), l = atomic_load(&pv_lastseen);
	if (f && l > f) {
		n = snprintf(line, sizeof(line),
			     "  vCPU time over %.1f s wall: uthread_run %.1f s, cpu_idle %.1f s, hfs %.1f s (rest is XNU code)\n",
			     (l - f) / 1e9, atomic_load(&pv_ns[PV_RUN]) / 1e9, atomic_load(&pv_ns[PV_IDLE]) / 1e9,
			     atomic_load(&pv_ns[PV_HFS]) / 1e9);
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	if (atomic_load(&rg_spins) || atomic_load(&rg_spin_skip)) {
		const uint64_t ns = atomic_load(&rg_spins);
		n = snprintf(line, sizeof(line), "  ring vCPU spin: %lu spins, %.3f s spun (mean %.2f us), %lu ran out, %lu skipped "
			     "(adaptive %s)\n", (unsigned long)ns, atomic_load(&rg_spin_ns) / 1e9,
			     ns ? atomic_load(&rg_spin_ns) / 1e3 / (double)ns : 0.0, (unsigned long)atomic_load(&rg_spin_miss),
			     (unsigned long)atomic_load(&rg_spin_skip), G.aspin ? "on" : "off");
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	if (atomic_load(&rg_resumes)) {
		n = snprintf(line, sizeof(line), "  ring: %lu resumes, %lu woke a sleeping stub thread, %lu event waits slept, "
			     "%lu nap hints\n", (unsigned long)atomic_load(&rg_resumes), (unsigned long)atomic_load(&rg_swake),
			     (unsigned long)atomic_load(&rg_hsleep), (unsigned long)atomic_load(&rg_naps));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
		n = 0;
		if (G.tspin_ns)
			n = snprintf(line, sizeof(line), "  ring spin-through (%u ns): %lu events spun, %lu napped, "
				     "%lu first of their class\n", G.tspin_ns, (unsigned long)atomic_load(&rg_tspin),
				     (unsigned long)atomic_load(&rg_tnap), (unsigned long)atomic_load(&rg_tnew));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	/* the 12 most frequent XNU answer-time classes (ring mode with the nap hint) */
	uint32_t top[12] = { 0 };
	uint64_t topn[12] = { 0 };
	for (uint32_t i = 0; i < KT_N; i++) {
		uint64_t c = atomic_load_explicit(&kt_n[i], memory_order_relaxed);
		for (int j = 0; j < 12; j++)
			if (c > topn[j]) {
				memmove(&top[j + 1], &top[j], (size_t)(11 - j) * sizeof(top[0]));
				memmove(&topn[j + 1], &topn[j], (size_t)(11 - j) * sizeof(topn[0]));
				top[j] = i;
				topn[j] = c;
				break;
			}
	}
	static const char *const kc[4] = { "event", "mach", "unix", "mdep" }, *const ke[3] = { "fault", "exception", "interrupt" };
	for (int j = 0; j < 12 && topn[j]; j++) {
		const uint32_t i = top[j];
		char nm[24];
		if (i < 3)
			snprintf(nm, sizeof(nm), "%s", ke[i]);
		else
			snprintf(nm, sizeof(nm), "%s %u", kc[i >> 10], i & 1023);
		n = snprintf(line, sizeof(line), "  xnu answer %-14s %9lu  mean %8.2f us  avg now %8.2f us\n", nm,
			     (unsigned long)topn[j], atomic_load(&kt_ns[i]) / 1e3 / (double)topn[j], atomic_load(&kt_ewma[i]) / 1e3);
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
}

static _Atomic uint64_t uc_calls, uc_opens, uc_fail, uc_live;   /* A2 uthread_cpu_ns */
void um_skas_ucpu_stats(uint64_t out[4])
{
	out[0] = atomic_load(&uc_calls); out[1] = atomic_load(&uc_opens);
	out[2] = atomic_load(&uc_fail); out[3] = atomic_load(&uc_live);
}

/* A2 (hostops_b.h uthread_cpu_ns): schedstat field 1 = ns on a CPU (Linux allows a thread CPU clock only inside
   the thread group, so another process's thread is read here; a process clock would mix the stub's threads).
   Callers: only the kernel pair of the XNU thread that owns t, on the host thread that runs that pair (um_kb_user_run
   and um_kb_leave), so calls on one t never overlap, and skas_uthread_destroy_ptr runs after that thread's last
   call (thread exit / execve go through um_kb_leave or the forced reading first). The open's compare-exchange only
   keeps a future second caller from leaking an fd; a call that overlapped destroy could still read a closed or
   reused fd, so a caller outside that contract needs a reference on t first. */
uint64_t um_skas_uthread_cpu_ns(um_uthread_t h)
{
	struct skas_ut *t = ut_get(h);
	if (!t || G.nm || t->ring_nm || t->tid <= 0 || !t->as || t->as->pid <= 0)
		return UINT64_MAX;
	atomic_fetch_add_explicit(&uc_calls, 1, memory_order_relaxed);
	int fd = atomic_load_explicit(&t->cpu_fd1, memory_order_relaxed);
	if (fd < 0)
		return UINT64_MAX;
	if (fd == 0) {
		char p[64];
		snprintf(p, sizeof p, "/proc/%d/task/%d/schedstat", (int)t->as->pid, (int)t->tid);
		const int f = open(p, O_RDONLY | O_CLOEXEC);
		if (f < 0) {
			atomic_store(&t->cpu_fd1, -1);
			atomic_fetch_add_explicit(&uc_fail, 1, memory_order_relaxed);
			return UINT64_MAX;
		}
		/* publish from 0 only: a second caller racing here (none does, see below) closes its own fd */
		int z = 0;
		if (!atomic_compare_exchange_strong(&t->cpu_fd1, &z, f + 1)) {
			close(f);
			if (z < 0)
				return UINT64_MAX;
			fd = z;
		} else {
			atomic_fetch_add_explicit(&uc_opens, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&uc_live, 1, memory_order_relaxed);
			fd = f + 1;
		}
	}
	char b[96];
	const ssize_t n = pread(fd - 1, b, sizeof b - 1, 0);
	if (n <= 0)
		return UINT64_MAX;
	uint64_t v = 0;
	for (ssize_t i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++)
		v = v * 10 + (uint64_t)(b[i] - '0');
	return v;
}

static int64_t skas_uthread_destroy_ptr(struct skas_ut *t)
{
	const int cfd = atomic_exchange(&t->cpu_fd1, 0);
	if (cfd > 0) {
		close(cfd - 1);
		atomic_fetch_sub_explicit(&uc_live, 1, memory_order_relaxed);
	}
	ht_del(&HU, t->h, t);
	t->magic = 0;  /* the handle is dead for the caller from here on */
	pthread_mutex_lock(&t->as->lock);
	t->as->nut--;
	if (t->as->sole == t) {
		t->as->sole = NULL;
		t->as->sole_running = NULL;
	}
	pthread_mutex_unlock(&t->as->lock);
	if (t->rs || t->ring_nm || t->ip) {
		struct skas_as *as = t->as;
		if (!t->ip)
			ring_destroy(t);
		ut_bury(t);
		as_put_async(as);
		return 0;
	}
	atomic_fetch_add(&RP.pending, 1);
	pthread_detach(t->thr);
	t->cmd = CMD_QUIT;
	atomic_fetch_add(&t->req, 1);
	futex_wake_all(&t->req);
	return 0;
}

static int64_t skas_uthread_destroy(um_uthread_t h)
{
	struct skas_ut *t = ut_get(h);
	if (!t) {
		stale_log("uthread_destroy", h);
		return -22;
	}
	return skas_uthread_destroy_ptr(t);
}

static int64_t skas_uthread_run(um_uthread_t h, struct um_uregs *regs, struct um_uevent *ev)
{
	struct skas_ut *t = ut_get(h);
	if (!t)
		stale_log("uthread_run", h);
	if (!t || !regs || !ev)
		return -22;
	if (t->ip && (regs->flags & 1))           /* UM_UREGS_FPSYNC */
		return ip_fpsync(t, regs);
	if (atomic_exchange(&t->inrun, 1)) {
		/* a caller bug: the second run would share the tracer's regs/ev pointers with the first, and
		   one caller would get the other's registers. Refuse it. */
		atomic_fetch_add(&busy_runs, 1);
		static _Atomic int logged;
		if (atomic_fetch_add(&logged, 1) < 20)
			fprintf(stderr, "skas: uthread_run on uthread %#lx (tid %d) while another uthread_run of it is in progress "
				"(cpu %u): refused, returns EBUSY\n", (unsigned long)h, t->tid, t->run_cpu);
		return -16;
	}
	if (__builtin_expect(regs->flags & UM_UREGS_FPSYNC, 0)) {
		const int64_t rc = RW.on && t->rs && !t->ring_nm ? rw_fp_sync(t, regs) : -22;
		atomic_store(&t->inrun, 0);
		return rc;
	}
	if (__builtin_expect(RL.on && !atomic_load_explicit(&RL.kok, memory_order_relaxed), 0)) {
		const int ok = regs->flags & UM_UREGS_FPOK ? 1 : -1;
		int z = 0;
		if (atomic_compare_exchange_strong(&RL.kok, &z, ok))
			fprintf(stderr, "skas: syscall rewrite: %s\n", ok > 0 ? "the kernel supports it" :
				"OFF: this kernel does not support it; every call takes the ordinary path");
	}
	uint32_t cpu = G.cpu_self ? G.cpu_self() : (G.ops && G.ops->cpu_self ? G.ops->cpu_self() : UINT32_MAX);
	if (cpu >= UM_MAX_CPUS)
		cpu = UINT32_MAX;
	t->run_cpu = cpu;
	if (cpu != UINT32_MAX)
		atomic_store(&PC[cpu].cur, ((uint64_t)(uint32_t)t->as->pid << 32) | (uint32_t)t->tid);
	if (t->ip) {
		int64_t rc = ip_run(t, regs, ev);
		atomic_store(&t->inrun, 0);
		return rc;
	}
	/* pending kicks are consumed by the tracer after it applied regs + FP state (see tracer_run):
	   returning early here would leave the caller's input image unapplied */
	if (t->rs || t->ring_nm) {         /* ring mode: this thread does it all */
		if (prof_on)
			prof_vcpu_enter(t);
		int64_t rc = ring_run(t, regs, ev);
		if (cpu != UINT32_MAX)
			atomic_store(&PC[cpu].cur, 0);
		if (prof_on)
			prof_vcpu_leave(t, rc == 0 ? ev->kind : 0);
		atomic_store(&t->inrun, 0);
		return rc;
	}
	if (atomic_load(&t->as->dq_n) || t->as->chain) {  /* a traced run sends nothing with its resume */
		pthread_mutex_lock(&t->as->lock);
		if (G.mm_mode != UM_SKAS_MM_PTRACE)
			dq_flush_locked(t->as);
		pthread_mutex_unlock(&t->as->lock);
	}
	t->regs = regs;
	t->ev = ev;
	t->cmd = CMD_RUN;
	if (prof_on)
		prof_vcpu_enter(t);
	uint32_t d = atomic_load(&t->done);
	atomic_fetch_add(&t->req, 1);
	futex_wake_all(&t->req);
	futex_wait_change(&t->done, d, t_nospin ? 0 : G.spin_ns);
	if (cpu != UINT32_MAX)
		atomic_store(&PC[cpu].cur, 0);
	int64_t rc = t->rc;
	if (prof_on)
		prof_vcpu_leave(t, rc == 0 ? ev->kind : 0);
	atomic_store(&t->inrun, 0);
	return rc;
}

int64_t um_skas_uthread_run_nospin(um_uthread_t h, struct um_uregs *regs, struct um_uevent *ev)
{
	t_nospin = 1;
	int64_t rc = skas_uthread_run(h, regs, ev);
	t_nospin = 0;
	return rc;
}

static void skas_uthread_kick(um_uthread_t h)
{
	struct skas_ut *t = ut_get(h);
	if (!t)
		return;
	atomic_store(&t->kick, 1);
	if (atomic_load(&t->running))
		syscall(SYS_tgkill, t->as->pid, t->tid, KICK_SIG);
}

void um_skas_kick_cpu(uint32_t cpu)
{
	if (cpu >= UM_MAX_CPUS)
		return;
	atomic_store(&PC[cpu].kick, 1);
	uint64_t cur = atomic_load(&PC[cpu].cur);
	if (cur)
		syscall(SYS_tgkill, (pid_t)(cur >> 32), (pid_t)(uint32_t)cur, KICK_SIG);
}

int um_skas_cpu_in_user(uint32_t cpu)
{
	return cpu < UM_MAX_CPUS && atomic_load(&PC[cpu].cur) != 0;
}

#ifdef UM_SKAS_TEST_HOOKS
/* TEST ONLY (um_skas.h): one batch whose op writes an extra completion byte to the done pipe before the stub's own,
   as if an earlier batch had left one. The engine must ignore it and stay exact. Compiled only into
   libumskas-test.a (host/user/skas/Makefile `test`), which only tests/skas/skas_test links; never into xnu-um. */
int um_skas_test_extra_byte(um_as_t h)
{
	struct skas_as *as = as_get(h);
	if (!as)
		return -EINVAL;
	if (G.mm_mode == UM_SKAS_MM_PTRACE)
		return -ENOTSUP;
	static _Atomic int logged;
	if (atomic_fetch_add(&logged, 1) < 20)
		fprintf(stderr, "skas: TEST: an extra completion byte for stub %d\n", as->pid);
	uint64_t x[1][7] = { { SYS_write, STUB_FD_DONE, STUB_BASE + STUB_REQ_OFF + MB_PATH, 1, 0, 0, 0 } };
	int64_t xr = 0;
	pthread_mutex_lock(&as->lock);
	int rc = mm_call_locked(as, (const uint64_t (*)[7])x, 1, &xr);
	pthread_mutex_unlock(&as->lock);
	return rc ? rc : xr == 1 ? 0 : -EIO;
}

/* TEST ONLY (UM_BOOTEXT_STUB_GONE tests): mark a uthread dead as a failed wait in fault_error_code would, or a task dead
   as a kill that did not wait would (the write tracker), without the kill. 0, -EINVAL */
int um_skas_test_ut_mark_dead(um_uthread_t h)
{
	struct skas_ut *t = ut_get(h);
	if (!t)
		return -EINVAL;
	/* ptrace run mode: the real failed wait (wait_stopped saw an exit) has reaped this thread, so do the same: a
	   traced zombie left unreaped holds the stub's thread group (and the pidfd that as_final polls) until its tracer
	   reaps it, and the tracer skips that for a dead uthread (tracer_quit) */
	if (!t->rs && !t->ring_nm && t->tid > 0) {
		as_kill(t->as);
		reap_dead(t->tid);
	}
	t->dead = 1;
	return 0;
}

int um_skas_test_as_mark_dead(um_as_t h)
{
	struct skas_as *as = as_get(h);
	if (!as)
		return -EINVAL;
	atomic_store(&as->dead, 1);
	return 0;
}

int um_skas_test_as_run_n(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return as ? atomic_load(&as->run_n) : -EINVAL;
}

int um_skas_test_dead_exit_hold(int ms)
{
	atomic_store(&tdx_at, 0);
	atomic_store(&tdx_hold_ms, ms);
	return 0;
}

int um_skas_test_dead_exit_fired(void)
{
	return atomic_load(&tdx_fired);
}
#endif /* UM_SKAS_TEST_HOOKS */

int32_t um_skas_as_pid(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return as ? as->pid : -1;
}

int32_t um_skas_uthread_tid(um_uthread_t h)
{
	struct skas_ut *t = ut_get(h);
	return t ? t->tid : -1;
}

/* ------------------------------------------------------------------ free-page reporting
   phys_discard(pa, size): the kernel reports guest RAM it holds free; the host drops its copy by punching a hole
   in the guest RAM memfd (the host physmap and every stub mapping then read zeroes; the host kernel allocates a
   fresh zero page at the next touch). Installed when XNU_UM_PHYS_DISCARD is unset or nonzero. */
static _Atomic uint64_t pd_calls, pd_bytes, pd_errors, pd_ns;

static int64_t skas_phys_discard(uint64_t pa, uint64_t size)
{
	uint64_t pg = G.page_size, t0 = mono_ns();
	if (size == 0 || (pa | size) & (pg - 1) || pa < G.phys_base || pa - G.phys_base > G.phys_size ||
	    size > G.phys_size - (pa - G.phys_base)) {
		atomic_fetch_add(&pd_errors, 1);
		return -EINVAL;
	}
	const int e = UM_IP_LK(LK_PUNCH, 0, um_fpunch(G.physmem_fd, pa - G.phys_base, size));
	if (e) {
		atomic_fetch_add(&pd_errors, 1);
		return -(int64_t)skas_e2d(e);
	}
	atomic_fetch_add(&pd_calls, 1);
	atomic_fetch_add(&pd_bytes, size);
	atomic_fetch_add(&pd_ns, mono_ns() - t0);
	return 0;
}

void um_skas_get_info(struct um_skas_info *o)
{
	memset(o, 0, sizeof(*o));
	pthread_mutex_lock(&HA.lk);
	o->ht_as_fresh = HA.fresh;
	o->ht_as_free = HA.count;
	pthread_mutex_unlock(&HA.lk);
	pthread_mutex_lock(&HU.lk);
	o->ht_ut_fresh = HU.fresh;
	o->ht_ut_free = HU.count;
	pthread_mutex_unlock(&HU.lk);
	o->mb_seq_skips = atomic_load(&mb_seq_skips);
	o->mb_seq_fails = atomic_load(&mb_seq_fails);
	o->mb_extra_bytes = atomic_load(&mb_extra_bytes);
	for (int i = 0; i < 3; i++)
		o->gone_waits[i] = atomic_load(&gone_waits[i]);
	o->destroy_running = atomic_load(&destroy_running);
	o->destroy_dead = atomic_load(&destroy_dead);
	o->stub_base = STUB_BASE;
	o->stub_end = STUB_BASE + STUB_END_OFF;
	o->user_va_end = STUB_BASE;
	o->gadget_exit = STUB_VA(um_skas_stub_exit);
	o->gadget_mm_syscall = STUB_VA(um_skas_stub_mm_syscall);
	o->xsave_size = atomic_load(&G.xsave_size);
	o->kick_signo = KICK_SIG;
	o->spawn_mode = G.spawn_mode;
	o->zygote_pid = G.z_fd >= 0 ? G.z_pid : 0;
	pthread_mutex_lock(&P.lk);
	o->pool_want = P.off ? 0 : (uint32_t)P.want;
	o->pool_ready = (uint32_t)P.n;
	o->pool_off = (uint32_t)P.off;
	o->pool_pause_ms = P.pause_ms;
	pthread_mutex_unlock(&P.lk);
	o->pool_offs = atomic_load(&pool_offs);
	o->pool_ons = atomic_load(&pool_ons);
	o->teardown_pending = (uint32_t)atomic_load(&RP.pending);
	o->check_mode = CK.mode;
	o->check_runs = atomic_load(&CK.checks);
	o->check_mismatches = atomic_load(&CK.mismatches);
	o->check_exec_bad = atomic_load(&CK.exec_bad);
	o->check_rsp_unmapped = atomic_load(&CK.rsp_unmapped);
	o->stale_handles = atomic_load(&stale_handles);
	o->busy_runs = atomic_load(&busy_runs);
	o->phys_discard_calls = atomic_load(&pd_calls);
	o->phys_discard_bytes = atomic_load(&pd_bytes);
	o->phys_discard_errors = atomic_load(&pd_errors);
	o->dax_maps = atomic_load(&DX.maps);
	o->dax_opens = atomic_load(&DX.opens);
	o->dax_evicts = atomic_load(&DX.evicts);
	o->dax_errors = atomic_load(&DX.errors);
	o->dax_dx1_skips = atomic_load(&DX.dx1_skips);
	o->dax_dx1_sends = atomic_load(&DX.dx1_sends);
	o->dax_full_stubs = atomic_load(&DX.full_stubs);
	o->dax_max_opens = atomic_load(&DX.max_opens);
	o->mb_fbyte_only = atomic_load(&mb_fbyte_only);
	o->dax_dx3_splits = atomic_load(&DX.dx3_splits);
	o->dax_dx3_sends = atomic_load(&DX.dx3_sends);
	o->dax_dx3_stale = atomic_load(&DX.dx3_stale);
	o->as_coalesced = atomic_load(&g_coalesced);
	o->run_mode = G.run_mode;
	o->ring_slots = RING_NSLOTS;
	o->ring_threads = atomic_load(&ring_nthreads);
	o->ring_fallbacks = atomic_load(&ring_nfallback);
	o->ring_reused = atomic_load(&ring_nreused);
	o->ring_nm = G.run_mode == UM_SKAS_RUN_RING && G.nm;
	o->nap_ns = G.nap_ns;
	o->nm_steal_us = G.nm_steal_ns / 1000u;
	o->ring_stolen = atomic_load(&ring_nstolen);
	o->ring_broken = atomic_load(&ring_nbroken);
	o->stub_spin_iters = G.stub_spin_iters;
	o->stub_op_kills = atomic_load(&G_stub_op_kills);
	o->gadget_ring_wake = STUB_VA(um_skas_stub_ring_wake_syscall);
	o->gadget_ring_wait = STUB_VA(um_skas_stub_ring_wait_syscall);
	o->gadget_ring_sigret = STUB_VA(um_skas_stub_ring_sigret_syscall);
	o->ring_base = STUB_BASE + STUB_RING_OFF;
	o->ring_slot_size = RING_SLOT_SIZE;
	o->slide_maps = atomic_load(&SW.maps);
	o->gpu_maps = atomic_load(&GW.maps);
	o->defer_ops = atomic_load(&dq_ops);
	o->defer_chains = atomic_load(&dq_chains);
	o->defer_flushes = atomic_load(&dq_flushes);
	o->defer = (uint32_t)G.defer;
	o->pt_on = (uint32_t)PT.on;
	o->pt_trims = atomic_load(&PT.trims);
	o->pt_busy = atomic_load(&PT.busy);
	o->pt_runs = atomic_load(&PT.runs);
	o->pt_skipped = atomic_load(&PT.skipped);
	o->pt_bytes = atomic_load(&PT.bytes);
	o->pt_ops = atomic_load(&PT.ops);
	o->pt_ns = atomic_load(&PT.ns);
	o->pt_errors = atomic_load(&PT.errors);
	o->pt_press_passes = atomic_load(&PT.press_passes);
	o->pt_ev_on = PT.ev_passes != 0;
	o->pt_evicts = atomic_load(&PT.evicts);
	o->pt_ev_runs = atomic_load(&PT.ev_runs);
	o->pt_restores = atomic_load(&PT.restores);
	o->pt_restore_ns = atomic_load(&PT.restore_ns);
	o->pt_restore_max_ns = atomic_load(&PT.restore_max_ns);
	o->pt_restore_errors = atomic_load(&PT.restore_errors);
	o->pt_sh_only_ops = atomic_load(&PT.sh_only_ops);
}

/* ------------------------------------------------------------------ allocation census (default off)
   XNU_UM_SKAS_ALLOC=1: one "skas: alloc" line on stderr at exit; =<n> (n >= 2): also every n seconds. Live address
   spaces / uthreads (made - freed), the handle tables' touched slots (fresh) and free-list length, the uthread
   graveyard, the tracked-task list, pt_main's v[], and glibc's heap: in use vs free in arenas (mallinfo2). A leak
   shows as live or in-use growth; fragmentation as free-in-arenas growth with live flat. */
static void gone_line(void);
static void alloc_line(void)
{
	gone_line();
	struct mallinfo2 mi = mallinfo2();
	char line[1024], hf[160], fc[160] = "";
	uint64_t hcap = 0, ft = 0, fb = 0, fm = 0, fe = 0;
	int hn = 0;
	if (hostfs_open_handles && hostfs_mem_stats && hostfs_fold_stats) {
		hostfs_mem_stats(&hcap, NULL, NULL);
		hostfs_fold_stats(&ft, &fb, &fm, &fe);
		hn = snprintf(hf, sizeof(hf), "hostfs handles %lu (table cap %lu), fold tables %lu, %lu KiB (cap %lu KiB, "
		    "%lu evicted)", (unsigned long)hostfs_open_handles(), (unsigned long)hcap, (unsigned long)ft,
		    (unsigned long)(fb >> 10), (unsigned long)(fm >> 10), (unsigned long)fe);
	} else if (hostfs_open_handles && hostfs_mem_stats) {
		hostfs_mem_stats(&hcap, &ft, &fb);
		hn = snprintf(hf, sizeof(hf), "hostfs handles %lu (table cap %lu), fold tables %lu, %lu KiB",
		    (unsigned long)hostfs_open_handles(), (unsigned long)hcap, (unsigned long)ft, (unsigned long)(fb >> 10));
	} else if (hostfs_open_handles) {
		hn = snprintf(hf, sizeof(hf), "hostfs handles %lu (no table/fold counters in this hostfs)",
		    (unsigned long)hostfs_open_handles());
	} else {
		hn = snprintf(hf, sizeof(hf), "hostfs not linked");
	}
	(void)hn;
	if (hostfs_fold_counts) {
		uint64_t f1 = 0, f2 = 0, f3 = 0, f4 = 0, f5 = 0;
		hostfs_fold_counts(&f1, &f2, &f3, &f4, &f5);
		snprintf(fc, sizeof(fc), " | fold finds %lu found %lu builds %lu stale %lu way-evicted %lu",
		    (unsigned long)f1, (unsigned long)f2, (unsigned long)f3, (unsigned long)f4, (unsigned long)f5);
	}
	const uint64_t am = atomic_load(&al_as_made), af = atomic_load(&al_as_final);
	const uint64_t um = atomic_load(&al_ut_made), ub = atomic_load(&al_ut_buried);
	int n = snprintf(line, sizeof(line),
	    "skas: alloc: as live %lu (made %lu, let go by the kernel %lu) ut handles live %u (made %lu, buried %lu, graveyard %u) | handles as fresh %u"
	    " free %u, ut fresh %u free %u (16 B each, touched) | tracked %u/%u pt_v %u | heap in use %zu KiB, free in arenas"
	    " %zu KiB, mmapped %zu KiB, arenas %zu KiB (top trimmable %zu KiB) | shadow runs %lu used of %lu (%zu B each) | %s%s\n",
	    (unsigned long)(am - af), (unsigned long)am, (unsigned long)atomic_load(&al_as_gone), HU.fresh - HU.count, (unsigned long)um, (unsigned long)ub,
	    GY.n < 256 ? GY.n : 256u, HA.fresh, HA.count, HU.fresh, HU.count, TK.n, TK.cap,
	    atomic_load(&al_pt_vcap), mi.uordblks >> 10, mi.fordblks >> 10, mi.hblkhd >> 10, mi.arena >> 10, mi.keepcost >> 10,
	    (unsigned long)atomic_load(&al_sh_used), (unsigned long)atomic_load(&al_sh_ents), sizeof(struct sh_run), hf,
	    fc);
	if (n > 0 && write(2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1) < 0)
		return;
}

static void *alloc_thread(void *arg)
{
	const unsigned period = (unsigned)(uintptr_t)arg;
	pthread_setname_np(pthread_self(), "skas-alloc");
	for (;;) {
		sleep(period);
		alloc_line();
	}
	return NULL;
}

/* ------------------------------------------------------------------ optional per-op statistics
   XNU_UM_SKAS_STATS=1: the ops table gets timing wrappers; totals go to stderr at exit (and on
   um_skas_stats_dump()). XNU_UM_SKAS_STATS=<n> (n >= 2): also every n seconds while they change. */
enum { ST_AS_CREATE, ST_AS_DESTROY, ST_AS_MAP, ST_AS_UNMAP, ST_AS_PROTECT, ST_AS_BATCH, ST_AS_BATCH_OPS, ST_UT_CREATE,
       ST_UT_DESTROY, ST_RUN, ST_RUN_EV0, ST_N = ST_RUN_EV0 + 8 };
static const char *const st_name[ST_N] = { "as_create", "as_destroy", "as_map", "as_unmap", "as_protect", "as_batch",
	"  (batch ops)", "uthread_create", "uthread_destroy", "uthread_run", "  -> kind 0", "  -> SYSCALL", "  -> FAULT",
	"  -> EXCEPTION", "  -> INTERRUPT", "  -> DEAD", "  -> kind 6", "  -> kind 7" };
static _Atomic uint64_t st_n[ST_N], st_ns[ST_N];
#define ST_BEGIN uint64_t st_t0 = mono_ns()
#define ST_END(i) do { atomic_fetch_add(&st_n[i], 1); atomic_fetch_add(&st_ns[i], mono_ns() - st_t0); } while (0)
static int64_t st_as_create(um_as_t *o) { ST_BEGIN; int64_t r = skas_as_create(o); ST_END(ST_AS_CREATE); return r; }
static int64_t st_as_destroy(um_as_t a) { ST_BEGIN; int64_t r = skas_as_destroy(a); ST_END(ST_AS_DESTROY); return r; }
static int64_t st_as_map(um_as_t a, uint64_t va, uint64_t pa, uint64_t sz, uint32_t p)
{ ST_BEGIN; int64_t r = skas_as_map(a, va, pa, sz, p); ST_END(ST_AS_MAP); return r; }
static int64_t st_as_unmap(um_as_t a, uint64_t va, uint64_t sz) { ST_BEGIN; int64_t r = skas_as_unmap(a, va, sz); ST_END(ST_AS_UNMAP); return r; }
static int64_t st_as_protect(um_as_t a, uint64_t va, uint64_t sz, uint32_t p)
{ ST_BEGIN; int64_t r = skas_as_protect(a, va, sz, p); ST_END(ST_AS_PROTECT); return r; }
/* (hostops as_batch2, filled only while is on): the entry barrier. batch_in++ comes first, then the kernel's
   entered word is cleared; from there on every resume of this AS (run_enter) waits for this call to finish, and the
   call then queues or applies its ops, so they are in place before any later resume's user code.
   XNU_UM_AS2_TEST_STALL_US: tests only, a stall between the barrier and the batch (the take-to-enter window). */
static uint64_t as2_stall_ns;
static int64_t skas_as_batch2(um_as_t h, const struct um_as_op *ops, uint32_t n, volatile uint32_t *entered)
{
	struct skas_as *as = as_get(h);
	if (as)
		atomic_fetch_add(&as->batch_in, 1);
	if (entered)
		__atomic_store_n(entered, 0, __ATOMIC_RELEASE);
	atomic_fetch_add_explicit(&as2_calls, 1, memory_order_relaxed);
	if (as2_stall_ns) {
		const struct timespec ts = { (time_t)(as2_stall_ns / 1000000000ull), (long)(as2_stall_ns % 1000000000ull) };
		nanosleep(&ts, NULL);
	}
	const int64_t r = skas_as_batch(h, ops, n);
	if (as && atomic_fetch_sub(&as->batch_in, 1) == 1 && atomic_load(&as->batch_waiters)) {
		atomic_fetch_add(&as->batch_wq, 1);
		futex_wake_all(&as->batch_wq);
	}
	return r;
}

static int64_t st_as_batch(um_as_t a, const struct um_as_op *op, uint32_t n)
{ ST_BEGIN; int64_t r = skas_as_batch(a, op, n); ST_END(ST_AS_BATCH); atomic_fetch_add(&st_n[ST_AS_BATCH_OPS], n); return r; }
static int64_t st_as_batch2(um_as_t a, const struct um_as_op *op, uint32_t n, volatile uint32_t *e)
{ ST_BEGIN; int64_t r = skas_as_batch2(a, op, n, e); ST_END(ST_AS_BATCH); atomic_fetch_add(&st_n[ST_AS_BATCH_OPS], n); return r; }
static int64_t st_ut_create(um_as_t a, um_uthread_t *o) { ST_BEGIN; int64_t r = skas_uthread_create(a, o); ST_END(ST_UT_CREATE); return r; }
static int64_t st_ut_destroy(um_uthread_t t) { ST_BEGIN; int64_t r = skas_uthread_destroy(t); ST_END(ST_UT_DESTROY); return r; }
static int64_t st_ut_run(um_uthread_t t, struct um_uregs *u, struct um_uevent *ev)
{
	ST_BEGIN;
	int64_t r = skas_uthread_run(t, u, ev);
	ST_END(ST_RUN);
	if (r == 0)
		ST_END(ST_RUN_EV0 + (ev->kind & 7));
	return r;
}

/* printed with the statistics and with the allocation line, also when nothing waited: 0 is an answer */
static void gone_line(void)
{
	char l[448];
	const int n = snprintf(l, sizeof(l), "skas: waits for a dead stub to exit: run path %lu, total %lu us, longest %lu us; in an op %lu, total %lu us, "
			       "longest %lu us; as_destroy with a uthread in user mode %lu, of a dead task not gone %lu: waited %lu, "
			       "total %lu us, longest %lu us; as_destroy calls %lu\n", (unsigned long)atomic_load(&gone_waits[0]), (unsigned long)(atomic_load(&gone_ns[0]) / 1000),
			       (unsigned long)(atomic_load(&gone_max_ns[0]) / 1000), (unsigned long)atomic_load(&gone_waits[1]),
			       (unsigned long)(atomic_load(&gone_ns[1]) / 1000), (unsigned long)(atomic_load(&gone_max_ns[1]) / 1000),
			       (unsigned long)atomic_load(&destroy_running), (unsigned long)atomic_load(&destroy_dead),
			       (unsigned long)atomic_load(&gone_waits[2]), (unsigned long)(atomic_load(&gone_ns[2]) / 1000),
			       (unsigned long)(atomic_load(&gone_max_ns[2]) / 1000), (unsigned long)atomic_load(&destroy_calls));
	if (write(2, l, line_len(n, sizeof(l))) < 0)
		return;
}

static void prof_dump(void);
void um_skas_stats_dump(void)
{
	prof_dump();
	gone_line();
	char line[768];
	int n = snprintf(line, sizeof(line), "skas stats (count, total ms, mean us):\n");
	if (write(2, line, line_len(n, sizeof(line))) < 0)
		return;
	for (int i = 0; i < ST_N; i++) {
		uint64_t c = atomic_load(&st_n[i]), ns = atomic_load(&st_ns[i]);
		if (!c)
			continue;
		if (i == ST_AS_BATCH_OPS)
			n = snprintf(line, sizeof(line), "  %-16s %9lu\n", st_name[i], (unsigned long)c);
		else
			n = snprintf(line, sizeof(line), "  %-16s %9lu %10.1f %9.1f\n", st_name[i], (unsigned long)c, ns / 1e6,
				     ns / 1e3 / (double)c);
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	if (atomic_load(&DX.maps)) {
		n = snprintf(line, sizeof(line), "  dax: %lu window maps, %lu stub file opens, %lu evicted, %lu errors; %lu map ops coalesced\n",
			     (unsigned long)atomic_load(&DX.maps), (unsigned long)atomic_load(&DX.opens),
			     (unsigned long)atomic_load(&DX.evicts), (unsigned long)atomic_load(&DX.errors),
			     (unsigned long)atomic_load(&g_coalesced));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
		n = snprintf(line, sizeof(line), "  dax fds: %lu evictions moved off an fd the batch still names, %lu early sends; "
			     "%lu stubs filled their %d fds, at most %lu file opens in one stub\n",
			     (unsigned long)atomic_load(&DX.dx1_skips), (unsigned long)atomic_load(&DX.dx1_sends),
			     (unsigned long)atomic_load(&DX.full_stubs), SKAS_DAX_FDS, (unsigned long)atomic_load(&DX.max_opens));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
		if (atomic_load(&DX.dx3_splits) || atomic_load(&DX.dx3_stale)) {
			n = snprintf(line, sizeof(line), "  dax splits: %lu maps split at an extent's end, %lu early sends, %lu stale fresh opens\n",
				     (unsigned long)atomic_load(&DX.dx3_splits), (unsigned long)atomic_load(&DX.dx3_sends),
				     (unsigned long)atomic_load(&DX.dx3_stale));
			if (write(2, line, line_len(n, sizeof(line))) < 0)
				return;
		}
	}
	if (atomic_load(&dq_ops)) {
		n = snprintf(line, sizeof(line), "  queued as ops: %lu ops, %lu sent with a resume, %lu applied on their own\n",
			     (unsigned long)atomic_load(&dq_ops), (unsigned long)atomic_load(&dq_chains),
			     (unsigned long)atomic_load(&dq_flushes));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	if (G.defer_mt) {
		n = snprintf(line, sizeof(line), "  deferred ops: %lu ops queued for multi-thread tasks, %lu resumes waited for another's "
			     "batch; %lu additive batches queued with siblings running, %lu faults in a pending additive span "
			     "(%lu back-to-back on the same thread and page); "
			     "%lu as_batch2, %lu resumes waited at the barrier (%lu slept); "
			     "check: %lu resumes checked, %lu bad\n", (unsigned long)atomic_load(&dq_mt_ops),
			     (unsigned long)atomic_load(&dq_waits), (unsigned long)atomic_load(&dq_add_busy),
			     (unsigned long)atomic_load(&dq_refaults), (unsigned long)atomic_load(&dq_rerefaults),
			     (unsigned long)atomic_load(&as2_calls), (unsigned long)atomic_load(&as2_waits),
			     (unsigned long)atomic_load(&as2_sleeps), (unsigned long)atomic_load(&dq_ck_entries),
			     (unsigned long)atomic_load(&dq_ck_bad));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	if (PT.on) {
		n = snprintf(line, sizeof(line), "  page-table trim: %lu trims (%lu MiB in %lu runs remapped, %lu runs kept, "
			     "%lu busy, %lu errors), %lu ops, %.1f ms, %lu passes under memory pressure\n", (unsigned long)atomic_load(&PT.trims),
			     (unsigned long)(atomic_load(&PT.bytes) >> 20), (unsigned long)atomic_load(&PT.runs),
			     (unsigned long)atomic_load(&PT.skipped), (unsigned long)atomic_load(&PT.busy),
			     (unsigned long)atomic_load(&PT.errors), (unsigned long)atomic_load(&PT.ops), atomic_load(&PT.ns) / 1e6,
			     (unsigned long)atomic_load(&PT.press_passes));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
		if (PT.ev_passes) {
			uint64_t rs = atomic_load(&PT.restores);
			n = snprintf(line, sizeof(line), "  VMA eviction: %lu evictions (%lu runs), %lu restores (mean %.1f us, max %.1f us, "
				     "%lu failed), %lu ops on evicted tasks kept in the shadow only\n", (unsigned long)atomic_load(&PT.evicts),
				     (unsigned long)atomic_load(&PT.ev_runs), (unsigned long)rs,
				     rs ? atomic_load(&PT.restore_ns) / 1e3 / (double)rs : 0.0, atomic_load(&PT.restore_max_ns) / 1e3,
				     (unsigned long)atomic_load(&PT.restore_errors), (unsigned long)atomic_load(&PT.sh_only_ops));
			if (write(2, line, line_len(n, sizeof(line))) < 0)
				return;
		}
	}
	if (atomic_load(&GW.maps) || atomic_load(&SW.maps) || atomic_load(&NW.maps) || atomic_load(&PW.maps)) {
		n = snprintf(line, sizeof(line), "  windows: %lu gpu-window maps, %lu slide-window maps, %lu native-window maps, "
			     "%lu pci-window maps\n", (unsigned long)atomic_load(&GW.maps), (unsigned long)atomic_load(&SW.maps),
			     (unsigned long)atomic_load(&NW.maps), (unsigned long)atomic_load(&PW.maps));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
	uint64_t pc = atomic_load(&pd_calls);
	if (pc) {
		n = snprintf(line, sizeof(line), "  %-16s %9lu %10.1f %9.1f  %lu MiB returned, %lu errors\n", "phys_discard",
			     (unsigned long)pc, atomic_load(&pd_ns) / 1e6, atomic_load(&pd_ns) / 1e3 / (double)pc,
			     (unsigned long)(atomic_load(&pd_bytes) >> 20), (unsigned long)atomic_load(&pd_errors));
		if (write(2, line, line_len(n, sizeof(line))) < 0)
			return;
	}
}

static void *st_thread(void *arg)
{
	pthread_setname_np(pthread_self(), "skas-stats");
	unsigned period = (unsigned)(uintptr_t)arg;
	uint64_t last = 0;
	for (;;) {
		sleep(period);
		uint64_t sum = 0;
		for (int i = 0; i < ST_N; i++)
			sum += atomic_load(&st_n[i]);
		if (sum != last)
			um_skas_stats_dump();
		last = sum;
	}
	return NULL;
}

/* ------------------------------------------------------------------ inproc (user/fast/inproc.c)
   An address space whose process has the kernel and this program mapped. Its map ops are plain system calls: made by
   the caller when it runs in that process, else by the process's helper thread (same mailbox layout, but completion
   is a shared futex on MR_DONE). User code runs on the calling thread. */
#define IP_NR_THREAD 0x7fff0001u
#define IP_NR_HMOVE 0x7fff0002u          /* host-owned memory [1], [2] bytes: to IP_HOA, readable */
#define IP_NR_HCOPY 0x7fff0003u          /* page [1] of IP_HOA to guest page [2]: 1 copied, 0 all zero; with [3] zeros are copied too */
#define IP_NR_HDROP 0x7fff0004u          /* unmap [1] bytes at IP_HOA */
#define IP_NR_HNEW  0x7fff0005u          /* [1] bytes of new private memory at IP_HOA */
#define IP_NR_HFILL 0x7fff0006u          /* guest page [2] to page [1] of IP_HOA, unless it is all zero */
#define IP_NR_HPUT  0x7fff0007u          /* [2] bytes at IP_HOA: to [1], with rights [3] */
#define IP_HOA_MAX  (IP_KTMP - IP_HOA)
/* hand_give: pages on their way in, at IP_HOA too. A refusal is not an error: it is noted for the rest of the batch */
#define IP_NR_GMAP  0x7fff0008u          /* fresh private read/write memory, [1] bytes, at IP_HOA: 1, 0 refused */
#define IP_NR_GCOPY 0x7fff0009u          /* guest page [2] to page [1] of IP_HOA: 1, 0 refused */
#define IP_NR_GMOVE 0x7fff000au          /* [2] bytes at IP_HOA to [1]: 1 moved, 0 refused; IP_HOA is unmapped afterwards */
static __thread int ip_give_bad;
static _Atomic uint64_t ho_gives, ho_give_pg, ho_give_no;
/* XNU_UM_INPROC_FTRACE=1: page faults grouped by region, access and the map operations made before user code goes on
   (letter + pages: m = mmap of RAM, n = mmap none, p = mprotect, u = munmap, o = other), dumped and reset by the stats */
#define FT_N 2048
static struct { _Atomic uint32_t used; char k[92]; _Atomic uint64_t n, cy; } ft_tab[FT_N];
static int ft_on = -1;
static __thread char ft_k[92];
static __thread uint32_t ft_l;
static __thread uint64_t ft_t;
static void ft_add(const char *f, unsigned long v)
{
	if (ft_t && ft_l < sizeof(ft_k) - 12)
		ft_l += (uint32_t)snprintf(ft_k + ft_l, sizeof(ft_k) - ft_l, "%s%lu", f, v);
}
static void ft_begin(const struct um_uevent *ev)
{
	if (ft_on < 0) {
		const char *e = getenv("XNU_UM_INPROC_FTRACE");
		ft_on = e && *e == '1';
	}
	if (!ft_on || ev->kind != UM_UEV_FAULT)
		return;
	const uint64_t a = ev->addr;
	const char *g = a >= 0x7ff800000000ull ? "shared" : a >= 0x7ff700000000ull ? "stack" : a >= 0x600000000000ull ? "malloc" :
	                a >= 0x100000000ull && a < 0x200000000ull ? "image" : "other";
	ft_l = (uint32_t)snprintf(ft_k, sizeof(ft_k), "%s %s %s:", g, ev->access & UM_PROT_WRITE ? "write" : ev->access & UM_PROT_EXEC ? "exec" : "read",
				  ev->not_present ? "absent" : "protected");
	ft_t = __builtin_ia32_rdtsc();
}
static void ft_end(void)
{
	if (!ft_t)
		return;
	const uint64_t c = __builtin_ia32_rdtsc() - ft_t;
	uint32_t h = 5381;
	for (const char *q = ft_k; *q; q++)
		h = h * 33 + (uint8_t)*q;
	for (uint32_t i = 0; i < 64; i++) {
		const uint32_t j = (h + i) % FT_N;
		uint32_t z = 0;
		if (atomic_compare_exchange_strong(&ft_tab[j].used, &z, 1)) {
			memcpy(ft_tab[j].k, ft_k, sizeof(ft_k));
			atomic_store(&ft_tab[j].used, 2);
		}
		while (atomic_load(&ft_tab[j].used) == 1)
			;
		if (!strcmp(ft_tab[j].k, ft_k)) {
			atomic_fetch_add(&ft_tab[j].n, 1);
			atomic_fetch_add(&ft_tab[j].cy, c);
			break;
		}
	}
	ft_t = 0;
}
static void ft_dump(void)
{
	if (ft_on != 1)
		return;
	for (int top = 0; top < 40; top++) {
		uint32_t b = 0;
		for (uint32_t i = 1; i < FT_N; i++)
			if (atomic_load(&ft_tab[i].cy) > atomic_load(&ft_tab[b].cy))
				b = i;
		const uint64_t n = atomic_exchange(&ft_tab[b].n, 0), c = atomic_exchange(&ft_tab[b].cy, 0);
		if (!n)
			break;
		um_log("ipfault %llu x %llu cycles %s", (unsigned long long)n, (unsigned long long)(c / n), ft_tab[b].k);
	}
	uint64_t n = 0, c = 0;
	for (uint32_t i = 0; i < FT_N; i++)
		n += atomic_exchange(&ft_tab[i].n, 0), c += atomic_exchange(&ft_tab[i].cy, 0);
	if (n)
		um_log("ipfault rest %llu x %llu cycles", (unsigned long long)n, (unsigned long long)(c / n));
}
static struct { _Atomic uint64_t n, pg, cy; } ip_ops[5];        /* mmap ram, mmap none, mprotect, munmap, other */
static int64_t ip_exec1(struct skas_as *as, const uint64_t op[7])
{
	uint64_t a4 = op[5];
	if (op[0] == IP_NR_THREAD)
		return -um_ip_thread(as->ip, (void (*)(void *))(uintptr_t)op[1], (void *)(uintptr_t)op[2]);
	if (op[0] == IP_NR_HMOVE) {
		if (op[1] + op[2] > UM_KWIN_BASE && op[1] < IP_END)
			return -EFAULT;
		if (syscall(SYS_mremap, op[1], op[2], op[2], MREMAP_MAYMOVE | MREMAP_FIXED, IP_HOA) != (long)IP_HOA)
			return -errno;
		return syscall(SYS_mprotect, IP_HOA, op[2], PROT_READ) ? -errno : 0;
	}
	if (op[0] == IP_NR_HCOPY) {
		const uint64_t *s = (const uint64_t *)(uintptr_t)(IP_HOA + (op[1] << 12)), d = um_ip_ram_va(op[2], 4096);
		uint32_t i = 0;
		if (!d)
			return -EINVAL;
		while (!op[3] && i < 512 && !s[i])
			i++;
		if (i == 512)
			return 0;
		memcpy((void *)(uintptr_t)d, s, 4096);
		return 1;
	}
	if (op[0] == IP_NR_HNEW)
		return syscall(SYS_mmap, IP_HOA, op[1], PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) ==
		       (long)IP_HOA ? 0 : -errno;
	if (op[0] == IP_NR_HFILL) {
		const uint64_t *s = (const uint64_t *)um_ip_ram_va(op[2], 4096);
		uint32_t i = 0;
		if (!s)
			return -EINVAL;
		while (i < 512 && !s[i])
			i++;
		if (i < 512)
			memcpy((void *)(uintptr_t)(IP_HOA + (op[1] << 12)), s, 4096);
		return i < 512;
	}
	if (op[0] == IP_NR_HPUT) {
		if (op[1] + op[2] > UM_KWIN_BASE && op[1] < IP_END)
			return -EFAULT;
		if (!(op[3] & UM_PROT_WRITE) && syscall(SYS_mprotect, IP_HOA, op[2], PROT_READ))
			return -errno;
		return syscall(SYS_mremap, IP_HOA, op[2], op[2], MREMAP_MAYMOVE | MREMAP_FIXED, op[1]) == (long)op[1] ? 0 : -errno;
	}
	if (op[0] == IP_NR_HDROP)
		return syscall(SYS_munmap, IP_HOA, op[1]) ? -errno : 0;
	if (op[0] == IP_NR_GMAP) {
		ip_give_bad = syscall(SYS_mmap, IP_HOA, op[1], PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
				      -1, 0) != (long)IP_HOA;
		return !ip_give_bad;
	}
	if (op[0] == IP_NR_GCOPY) {
		const uint64_t s = ip_give_bad ? 0 : um_ip_ram_va(op[2], 4096);
		if (!s) {
			ip_give_bad = 1;
			return 0;
		}
		memcpy((void *)(uintptr_t)(IP_HOA + (op[1] << 12)), (const void *)(uintptr_t)s, 4096);
		return 1;
	}
	if (op[0] == IP_NR_GMOVE) {
		if (op[1] + op[2] > UM_KWIN_BASE && op[1] < IP_END)
			return -EFAULT;
		if (!ip_give_bad && syscall(SYS_mremap, IP_HOA, op[2], op[2], MREMAP_MAYMOVE | MREMAP_FIXED, op[1]) == (long)op[1])
			return 1;
		(void)syscall(SYS_munmap, IP_HOA, op[2]);
		ip_give_bad = 0;
		return 0;
	}
	if (op[0] == SYS_mmap || op[0] == SYS_munmap || op[0] == SYS_mprotect || op[0] == SYS_madvise) {
		if (op[1] + op[2] > UM_KWIN_BASE && op[1] < IP_END)
			return -EFAULT;          /* user memory over the kernel or the host */
	}
	if (op[0] == SYS_mmap && !(op[4] & MAP_ANONYMOUS)) {
		if (a4 & IP_HFD)
			a4 &= ~IP_HFD;
		else if (a4 == STUB_FD_PHYSMEM)
			a4 = (uint64_t)G.physmem_fd;
		else if (a4 == STUB_FD_GPU)
			a4 = (uint64_t)GW.fd;
		else if (a4 == STUB_FD_NAT)
			a4 = (uint64_t)NW.fd;
		else if (a4 == STUB_FD_PCI)          /* pci_encode checked window and rights: PW.fd is there */
			a4 = (uint64_t)PW.fd;
	}
	const uint64_t t0 = __builtin_ia32_rdtsc();
	const long r = UM_IP_LK(op[0] == SYS_mmap ? LK_UMMAP : op[0] == SYS_mprotect ? LK_UPROT : op[0] == SYS_munmap ? LK_UUNMAP : LK_UOTHER, op[2],
				syscall((long)op[0], op[1], op[2], op[3], op[4], a4, op[6]));
	const int k = op[0] == SYS_mmap ? (op[4] & MAP_ANONYMOUS ? 1 : 0) : op[0] == SYS_mprotect ? 2 : op[0] == SYS_munmap ? 3 : 4;
	ft_add(k == 0 ? " m" : k == 1 ? " n" : k == 2 ? " p" : k == 3 ? " u" : " o", op[2] >> 12);
	atomic_fetch_add_explicit(&ip_ops[k].n, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&ip_ops[k].pg, op[2] >> 12, memory_order_relaxed);
	atomic_fetch_add_explicit(&ip_ops[k].cy, __builtin_ia32_rdtsc() - t0, memory_order_relaxed);
	return r == -1 ? -errno : r;
}

/* Linux allows a process only so many mappings (vm.max_map_count). Before it gets there, an eighth of them still free, the copies are given
   back (ipdrop.h): the rest is for the kernel's own mappings in this process, which nobody can wait for. An op adds
   two mappings at most, so they are counted again when half of the way could be used up. Should a call fail at the limit all the same, the copies go too, and it is
   repeated. as->lock is held for the address space and the caller runs in its process */
static _Atomic uint64_t ip_looks, ip_full_n, ip_full_gone, ip_full_ns, ip_full_max;
static struct um_drop_id ip_file_id(int fd)
{
	struct stat st;
	if (fd < 0 || fstat(fd, &st))
		return (struct um_drop_id){ 0 };
	return (struct um_drop_id){ major(st.st_dev), minor(st.st_dev), st.st_ino };
}
/* the display's memory: the host follows writes through these mappings (tk_note_locked), and they are few and large */
static int ip_drop_keep(void *ctx, uint64_t a, uint64_t z)
{
	const struct skas_as *as = ctx;
	for (uint32_t i = 0; i < as->tk_n; i++)
		if (as->tk[i].va < z && a < as->tk[i].va + as->tk[i].len)
			return 1;
	return 0;
}
static uint32_t ip_map_top(void)                 /* as many it may have */
{
	static _Atomic uint32_t top;
	uint32_t t = atomic_load_explicit(&top, memory_order_relaxed);
	if (!t) {
		const uint64_t lim = um_map_limit();
		t = (uint32_t)((lim < 1u << 30 ? lim : 1u << 30) / 8 * 7);
		atomic_store(&top, t);
	}
	return t;
}
static void ip_look_again(struct skas_as *as, uint32_t n)
{
	const uint32_t top = ip_map_top();
	as->map_n = 0;
	as->map_look = n + 2048 < top ? (top - n) / 2 : 1024;
}
/* how many mappings went */
static uint32_t ip_drop(struct skas_as *as)
{
	const uint64_t t0 = mono_ns();
	struct um_drop d = { .lo = UM_KWIN_BASE, .hi = IP_END, .top = STUB_BASE, .keep = ip_drop_keep, .ctx = as };
	d.ram_id = ip_file_id(G.physmem_fd);
	d.stay[0] = ip_file_id(GW.fd);
	d.stay[1] = ip_file_id(NW.fd);
	d.stay[2] = ip_file_id(PW.fd);
	d.stay[3] = ip_file_id(RL.mfd);                /* the trampolines are mapped once */
	d.files = !atomic_load(&fs_maps_n);
	const uint32_t gone = d.ram_id.ino ? um_drop_copies(&d) : 0;
	const uint64_t ns = mono_ns() - t0, n = atomic_fetch_add(&ip_full_n, 1);
	ip_look_again(as, d.ram + d.file + d.own + d.kernel - gone);
	atomic_fetch_add(&ip_full_gone, gone);
	atomic_fetch_add(&ip_full_ns, ns);
	amax(&ip_full_max, ns);
	if (n < 20 || !gone)
		um_log("inproc: process %d is near Linux's limit of mappings: %u of guest RAM, %u of files, %u of its own, %u of the kernel; "
		       "gave %u back in %llu us with %u calls (error %d)", as->pid, d.ram, d.file, d.own, d.kernel, gone,
		       (unsigned long long)(ns / 1000), d.calls, d.err);
	return gone;
}
/* the same for the handler of a fault in the kernel window, which has no lock. 1: something went, try again */
int um_skas_ip_room(void *arg)
{
	struct skas_as *as = arg;
	if (ip_lk == as)                              /* the interrupted code of this thread has the lock */
		return ip_drop(as) != 0;
	for (int i = 0; pthread_mutex_trylock(&as->lock); i++) {
		if (i == 10000)                       /* 2 s: its holder waits for this thread */
			return 0;
		usleep(200);
	}
	ip_lk = as;
	const uint32_t gone = ip_drop(as);
	ip_lk = NULL;
	pthread_mutex_unlock(&as->lock);
	return gone != 0;
}
static __attribute__((noinline)) void ip_look(struct skas_as *as)
{
	const uint32_t n = um_drop_count();
	atomic_fetch_add(&ip_looks, 1);
	ip_look_again(as, n);
	if (n + 2048 >= ip_map_top())
		ip_drop(as);
}
static int64_t ip_exec(struct skas_as *as, const uint64_t op[7])
{
	if (__builtin_expect(++as->map_n > as->map_look, 0))
		ip_look(as);
	int64_t r = ip_exec1(as, op);
	if (__builtin_expect(r != -ENOMEM, 1) || op[0] == IP_NR_THREAD)
		return r;
	/* new rights for a copy that is not there (any more): without it the next access gets a new one */
	const int copy = op[0] == SYS_mprotect && op[5] == IP_PROT_COPY;
	if (copy && syscall(SYS_munmap, op[1], op[2]) == 0)
		return 0;
	if (!ip_drop(as))
		return r;
	return copy ? syscall(SYS_munmap, op[1], op[2]) ? -errno : 0 : ip_exec1(as, op);
}

static int ip_batch(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, int64_t *res)
{
	int rc = 0;
	struct skas_as *const was = ip_lk;
	ip_lk = as;
	for (uint32_t i = 0; i < n; i++) {
		/* an unmap that the next map replaces anyway */
		const int skip = i + 1 < n && ops[i][0] == SYS_munmap && ops[i + 1][0] == SYS_mmap && (ops[i + 1][4] & MAP_FIXED) &&
				 ops[i + 1][1] <= ops[i][1] && ops[i + 1][1] + ops[i + 1][2] >= ops[i][1] + ops[i][2];
		const int64_t r = rc ? -EIO : skip ? 0 : ip_exec(as, ops[i]);
		if (res)
			res[i] = r;
		if (r < 0 && r >= -4095 && !rc)
			rc = (int)r;
	}
	ip_lk = was;
	return rc;
}

static _Atomic uint64_t ip_direct, ip_posted, ip_dns, ip_pns, ip_nops, ip_flt, ip_sys, ip_oth, ip_tr;
void um_skas_ip_stats(uint64_t o[9]);
void um_skas_ip_stats(uint64_t o[9])
{
	ft_dump();
	static const char *const nm[5] = { "mmap", "mmap none", "mprotect", "munmap", "other" };
	for (int i = 0; i < 5; i++) {
		const uint64_t n = atomic_load(&ip_ops[i].n);
		if (n)
			um_log("inproc: user %s %llu, %llu pages, avg %llu cycles", nm[i], (unsigned long long)n,
			       (unsigned long long)atomic_load(&ip_ops[i].pg), (unsigned long long)(atomic_load(&ip_ops[i].cy) / n));
	}
	if (atomic_load(&ip_full_n))
		um_log("inproc: near Linux's limit of mappings %llu times (counted %llu times): %llu mappings given back, %llu us, longest %llu us",
		       (unsigned long long)atomic_load(&ip_full_n), (unsigned long long)atomic_load(&ip_looks), (unsigned long long)atomic_load(&ip_full_gone),
		       (unsigned long long)atomic_load(&ip_full_ns) / 1000, (unsigned long long)atomic_load(&ip_full_max) / 1000);
	if (atomic_load(&ho_maps))
		um_log("inproc: host-owned memory: %llu maps, %llu pages; taken back %llu pages (%llu empty) in %llu calls, %llu from another process, avg %llu cycles",
		       (unsigned long long)atomic_load(&ho_maps), (unsigned long long)atomic_load(&ho_map_pg), (unsigned long long)atomic_load(&ho_take_pg),
		       (unsigned long long)atomic_load(&ho_take_empty), (unsigned long long)atomic_load(&ho_takes), (unsigned long long)atomic_load(&ho_take_far),
		       (unsigned long long)(atomic_load(&ho_take_cy) / (atomic_load(&ho_takes) ? atomic_load(&ho_takes) : 1)));
	if (atomic_load(&ho_gives))
		um_log("inproc: hand_give: %llu gives, %llu pages, %llu refused", (unsigned long long)atomic_load(&ho_gives),
		       (unsigned long long)atomic_load(&ho_give_pg), (unsigned long long)atomic_load(&ho_give_no));
	o[0] = atomic_load(&ip_direct); o[1] = atomic_load(&ip_dns); o[2] = atomic_load(&ip_posted); o[3] = atomic_load(&ip_pns);
	o[4] = atomic_load(&ip_nops); o[8] = atomic_load(&ip_tr); o[5] = atomic_load(&ip_flt); o[6] = atomic_load(&ip_sys); o[7] = atomic_load(&ip_oth);
}
static int ip_call(struct skas_as *as, const uint64_t (*ops)[7], uint32_t n, int64_t *res)
{
	int rc;
	const uint64_t t0 = __builtin_ia32_rdtsc();
	atomic_fetch_add_explicit(&ip_nops, n, memory_order_relaxed);
	if (um_ip_self == as->ip) {
		atomic_fetch_add_explicit(&ip_direct, 1, memory_order_relaxed);
		rc = ip_batch(as, ops, n, res);
		atomic_fetch_add_explicit(&ip_dns, __builtin_ia32_rdtsc() - t0, memory_order_relaxed);
	} else {
		atomic_fetch_add_explicit(&ip_posted, 1, memory_order_relaxed);
		uint8_t *req = as->mb, *rep = as->mb + 0x1000;
		if (n)
			memcpy(req + MB_OPS, ops, (size_t)n * MB_OPSZ);
		*(volatile uint32_t *)(req + MB_N) = n;
		const uint32_t s = ++as->seq;
		atomic_store((_Atomic uint32_t *)(void *)(req + MB_SEQ), s);
		um_ip_bell(as->ip);
		_Atomic uint32_t *done = (_Atomic uint32_t *)(void *)(rep + MR_DONE);
		uint32_t d;
		while ((d = atomic_load(done)) != s)
			sys_futex(done, FUTEX_WAIT, d, NULL);
		rc = *(volatile int32_t *)(rep + MR_NEXEC);
		if (res)
			memcpy(res, rep + MR_RES, (size_t)n * 8);
		atomic_fetch_add_explicit(&ip_pns, __builtin_ia32_rdtsc() - t0, memory_order_relaxed);
	}
	if (rc && !(n && ops[0][0] == IP_NR_THREAD)) {
		char m[200];
		uint32_t i = 0;
		while (res && i + 1 < n && res[i] >= 0)
			i++;
		snprintf(m, sizeof(m), "inproc: a map operation failed in process %d: error %d, op %llu %#llx+%#llx", as->pid, rc,
			 n ? (unsigned long long)ops[i][0] : 0ull, n ? (unsigned long long)ops[i][1] : 0ull,
			 n ? (unsigned long long)ops[i][2] : 0ull);
		um_host_abort(m);
	}
	return rc;
}

/* the guest process's first thread: map ops asked for by other processes, and kernel unmaps */
static void ip_helper(void *a)
{
	struct skas_as *as = a;
	uint32_t last = 0;
	for (;;) {
		const uint32_t b = um_ip_bell_seq(as->ip);
		if (um_ip_asked(as->ip))        /* the address space is gone; this process is cleaned for the next one */
			return;
		um_ip_serve(as->ip);
		const uint32_t s = atomic_load((_Atomic uint32_t *)(void *)(as->mb + MB_SEQ));
		if (s != last) {
			uint8_t *rep = as->mb + 0x1000;
			*(volatile int32_t *)(rep + MR_NEXEC) = ip_batch(as, (const uint64_t (*)[7])(void *)(as->mb + MB_OPS),
									 *(volatile uint32_t *)(as->mb + MB_N), (int64_t *)(void *)(rep + MR_RES));
			last = s;
			atomic_store((_Atomic uint32_t *)(void *)(rep + MR_DONE), s);
			sys_futex(rep + MR_DONE, FUTEX_WAKE, INT32_MAX, NULL);
			continue;
		}
		/* trylock: the holder may be waiting for this thread */
		if (!um_ip_wait_idle(as->ip, b))
			continue;
		if (!um_ip_trim_old()) {
			um_ip_trim_steps(as->ip, &as->lock, b);
		} else if (pthread_mutex_trylock(&as->lock) == 0) {
			um_ip_trim(as->ip);
			pthread_mutex_unlock(&as->lock);
		}
	}
}

static long ip_spawn_here(struct skas_as *as) { return um_ip_spawn(as->ip, ip_helper, as); }

int64_t um_skas_ip_as_create(um_as_t *out) { return um_skas_ip_as_create2(out, 0); }
int64_t um_skas_ip_as_create2(um_as_t *out, uint32_t flags)
{
	um_ip_reuse_set((flags & UM_IP_AS_REUSE) != 0);
	struct skas_as *as = calloc(1, sizeof(*as));
	if (!as)
		return -12;
	as->pidfd = as->wpidfd = as->mb_fd = as->done_rd = -1;
	as->tk_uffd = as->tk_pm = -1;
	as->mb = memalign(4096, 8192);
	as->map_look = ip_map_top() / 28;            /* no count for a short life */
	as->ip = as->mb ? um_ip_new(as, !(flags & UM_IP_AS_REUSE) || (flags & UM_IP_AS_FRESH)) : NULL;
	if (!as->ip) {
		free(as->mb);
		free(as);
		return -12;
	}
	memset(as->mb, 0, 8192);
	pthread_mutex_init(&as->lock, NULL);
	const long pid = spawn_direct(-1, -1, -1, as);
	if (pid < 0) {
		fprintf(stderr, "skas: inproc: cannot make a guest process: %ld\n", pid);
		free(as->mb);
		free(as);
		return -skas_e2d((int)-pid);
	}
	as->pid = (pid_t)pid;
	as->magic = AS_MAGIC;
	atomic_store(&as->refs, 1);
	atomic_fetch_add_explicit(&al_as_made, 1, memory_order_relaxed);
	as->h = ht_add(&HA, as);
	pthread_mutex_lock(&as->lock);
	(void)ip_call(as, NULL, 0, NULL);           /* returns once the process has its address space ready */
	pthread_mutex_unlock(&as->lock);
	*out = as->h;
	return 0;
}

/* hostops_b.h ip_as_clone */
int64_t um_skas_ip_as_clone(um_as_t *out, um_as_t from, const uint64_t (*r)[2], uint32_t n)
{
	struct skas_as *z = as_get(from);
	*out = 0;
	if (!z || !z->ip || um_ip_self != z->ip || !n || n > UM_IP_CLONE_MAX)
		return -EINVAL;
	struct skas_as *as = calloc(1, sizeof(*as));
	if (!as)
		return -ENOMEM;
	as->pidfd = as->wpidfd = as->mb_fd = as->done_rd = -1;
	as->tk_uffd = as->tk_pm = -1;
	as->mb = memalign(4096, 8192);
	as->map_look = ip_map_top() / 28;            /* no count for a short life */
	as->ip = as->mb ? um_ip_new_slot(as) : NULL;
	if (!as->ip) {
		free(as->mb);
		free(as);
		return -EAGAIN;
	}
	memset(as->mb, 0, 8192);
	pthread_mutex_init(&as->lock, NULL);
	int pid = 0;
	const int e = um_ip_fork(as->ip, ip_helper, as, r, n, &pid);
	if (!pid) {                                  /* no process was made; the slot is free again */
		free(as->mb);
		free(as);
		return -e;
	}
	as->pid = pid;
	as->magic = AS_MAGIC;
	atomic_store(&as->refs, 1);
	atomic_fetch_add_explicit(&al_as_made, 1, memory_order_relaxed);
	as->h = ht_add(&HA, as);
	*out = as->h;
	return -e;
}

/* hostops_b.h ip_as_own */
int um_skas_ip_as_own(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return as && as->ip && um_ip_own(as->ip);
}

int um_skas_ip_self(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return as && as->ip && um_ip_self == as->ip;
}

/* hostops_b.h hand_give: fresh memory at IP_HOA, the copies, then one move over va. A refusal leaves va as it was */
int64_t um_skas_hand_give(um_as_t h, uint64_t va, uint64_t size, const uint64_t *pa)
{
	struct skas_as *as = as_get(h);
	const uint32_t n = (uint32_t)(size >> 12);
	uint64_t op[UM_HOSTED_TAKE + 2][7];
	int64_t res[UM_HOSTED_TAKE + 2];
	if (!as || !as->ip || !n || n > UM_HOSTED_TAKE || ((va | size) & 4095))
		return -EINVAL;
	memset(op, 0, sizeof(op));
	memset(res, 0, sizeof(res));
	op[0][0] = IP_NR_GMAP; op[0][1] = size;
	for (uint32_t i = 0; i < n; i++) {
		op[i + 1][0] = IP_NR_GCOPY; op[i + 1][1] = i; op[i + 1][2] = pa[i];
	}
	op[n + 1][0] = IP_NR_GMOVE; op[n + 1][1] = va; op[n + 1][2] = size;
	pthread_mutex_lock(&as->lock);
	if (atomic_load(&as->dead)) {
		pthread_mutex_unlock(&as->lock);
		return -ESRCH;
	}
	const int r = ip_call(as, (const uint64_t (*)[7])op, n + 2, res);
	pthread_mutex_unlock(&as->lock);
	if (r)
		return r;
	atomic_fetch_add_explicit(&ho_gives, 1, memory_order_relaxed);
	if (res[n + 1] != 1) {
		atomic_fetch_add_explicit(&ho_give_no, 1, memory_order_relaxed);
		return 0;
	}
	atomic_fetch_add_explicit(&ho_give_pg, n, memory_order_relaxed);
	return 1;
}

/* hostops_b.h hosted_take. A failed op stops the VM in ip_call: the memory would be neither here nor there */
/* as->lock held: which of the n pages at IP_HOA in as's process are no longer the file's page (present or swapped, but not of a file).
   No answer: all of them, a copy of an unchanged page has the right bytes too */
static uint32_t ho_changed(const struct skas_as *as, uint32_t n)
{
	uint64_t v[UM_HOSTED_TAKE];
	char path[48];
	uint32_t m = 0;
	snprintf(path, sizeof path, "/proc/%d/pagemap", (int)as->pid);
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	const ssize_t r = fd < 0 ? -1 : pread(fd, v, n * 8, (off_t)(IP_HOA >> 12 << 3));
	if (fd >= 0)
		close(fd);
	if (r != (ssize_t)(n * 8))
		return n >= 32 ? ~0u : (1u << n) - 1;
	for (uint32_t i = 0; i < n; i++)
		if ((v[i] >> 62) != 0 && !(v[i] >> 61 & 1))      /* 63 present, 62 swapped, 61 file page or shared */
			m |= 1u << i;
	return m;
}

int64_t um_skas_hosted_take(um_as_t h, uint64_t va, uint64_t size, const uint64_t *pa, uint32_t *present)
{
	const int file = *present == 1;
	struct skas_as *as = as_get(h);
	const uint32_t n = (uint32_t)(size >> 12);
	uint64_t op[UM_HOSTED_TAKE + 2][7];
	int64_t res[UM_HOSTED_TAKE + 2];
	const uint64_t t0 = __builtin_ia32_rdtsc();
	if (!as || !as->ip || !n || n > UM_HOSTED_TAKE || ((va | size) & 4095))
		return -EINVAL;
	memset(op, 0, sizeof(op));
	memset(res, 0, sizeof(res));
	op[0][0] = IP_NR_HMOVE; op[0][1] = va; op[0][2] = size;
	for (uint32_t i = 0; i < n; i++) {
		op[i + 1][0] = IP_NR_HCOPY; op[i + 1][1] = i; op[i + 1][2] = pa[i];
	}
	op[n + 1][0] = IP_NR_HDROP; op[n + 1][1] = size;
	pthread_mutex_lock(&as->lock);
	if (atomic_load(&as->dead)) {
		pthread_mutex_unlock(&as->lock);
		return -ESRCH;
	}
	int r;
	if (!file) {
		r = ip_call(as, (const uint64_t (*)[7])op, n + 2, res);
	} else if ((r = ip_call(as, (const uint64_t (*)[7])op, 1, res)) == 0) {
		/* out of the program's reach now, so the answer stays true. (Slow spot: one open and two calls for each 16 pages) */
		const uint32_t ch = ho_changed(as, n);
		uint32_t k = 0;
		int64_t rs[UM_HOSTED_TAKE + 2] = { 0 };
		for (uint32_t i = 0; i < n; i++)
			if (ch >> i & 1) {
				memcpy(op[k + 1], op[i + 1], sizeof(op[0]));
				op[++k][3] = 1;
			}
		memcpy(op[k + 1], op[n + 1], sizeof(op[0]));
		r = ip_call(as, (const uint64_t (*)[7])(op + 1), k + 1, rs);
		for (uint32_t i = 0, j = 0; i < n; i++)
			res[i + 1] = ch >> i & 1 ? rs[j++] : 0;
	}
	pthread_mutex_unlock(&as->lock);
	if (r)
		return r;
	*present = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (res[i + 1])
			*present |= 1u << i;
		else
			atomic_fetch_add_explicit(&ho_take_empty, 1, memory_order_relaxed);
	}
	atomic_fetch_add_explicit(&ho_takes, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&ho_take_pg, n, memory_order_relaxed);
	if (um_ip_self != as->ip)
		atomic_fetch_add_explicit(&ho_take_far, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&ho_take_cy, __builtin_ia32_rdtsc() - t0, memory_order_relaxed);
	return 0;
}

/* hostops_b.h hosted_give. As in hosted_take, an op that fails stops the VM */
int64_t um_skas_hosted_give(um_as_t h, uint64_t va, uint64_t size, uint32_t prot, const uint64_t *pa)
{
	struct skas_as *as = as_get(h);
	uint64_t op[MB_MAXOPS][7];
	int64_t res[MB_MAXOPS];
	uint32_t n = 0;
	int r = 0;
	if (!as || !as->ip || !size || size > IP_HOA_MAX || ((va | size) & 4095) || !(prot & UM_PROT_READ) ||
	    va >= STUB_BASE || size > STUB_BASE - va || (va + size > UM_KWIN_BASE && va < IP_END))
		return -EINVAL;
	memset(op, 0, sizeof(op));
	pthread_mutex_lock(&as->lock);
	if (atomic_load(&as->dead)) {
		pthread_mutex_unlock(&as->lock);
		return -ESRCH;
	}
	op[n][0] = IP_NR_HNEW; op[n++][1] = size;
	for (uint64_t i = 0; i < size >> 12 && !r; i++) {
		if (!pa[i])
			continue;
		if (n == MB_MAXOPS) {
			r = ip_call(as, (const uint64_t (*)[7])op, n, res);
			n = 0;
		}
		op[n][0] = IP_NR_HFILL; op[n][1] = i; op[n++][2] = pa[i];
	}
	if (n == MB_MAXOPS && !r) {
		r = ip_call(as, (const uint64_t (*)[7])op, n, res);
		n = 0;
	}
	op[n][0] = IP_NR_HPUT; op[n][1] = va; op[n][2] = size; op[n++][3] = prot;
	if (!r)
		r = ip_call(as, (const uint64_t (*)[7])op, n, res);
	pthread_mutex_unlock(&as->lock);
	return r;
}

/* hostops_b.h fs_open, fs_close, fs_maps */
int64_t um_skas_fs_open(um_hfd_t f, uint32_t write, uint32_t *copied)
{
	const int64_t fd = um_hostfs_fs_open ? um_hostfs_fs_open(f, write, copied) : -78 /* Darwin ENOSYS */;
	if (fd < 0)
		return fd;
	pthread_mutex_lock(&fs_lk);
	for (uint32_t i = 0; i < UM_FS_SLOTS; i++) {
		const uint32_t s = (fs_hint + i) % UM_FS_SLOTS;
		if (!fs_slot[s].fd) {
			fs_hint = s + 1;         /* a number is used again as late as possible */
			fs_slot[s].known = 0;
			__atomic_store_n(&fs_slot[s].fd, (int)fd, __ATOMIC_RELEASE);
			pthread_mutex_unlock(&fs_lk);
			return s;
		}
	}
	pthread_mutex_unlock(&fs_lk);
	close((int)fd);
	return -24;                          /* Darwin EMFILE */
}

int64_t um_skas_fs_close(uint32_t s)
{
	if (s >= UM_FS_SLOTS)
		return -EINVAL;
	pthread_mutex_lock(&fs_lk);
	const int fd = fs_slot[s].fd;
	__atomic_store_n(&fs_slot[s].fd, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&fs_lk);
	return !fd ? -EBADF : close(fd) ? -errno : 0;
}

/* one line of a maps file: "start-end perms off dev ino ..."; id = "dev ino" */
static int fs_line(const char *s, uint64_t v[3], char pr[5], char id[48])
{
	unsigned long long a, b, o, ino;
	char dev[24];
	if (sscanf(s, "%llx-%llx %4s %llx %23s %llu", &a, &b, pr, &o, dev, &ino) != 6)
		return 0;
	v[0] = a; v[1] = b; v[2] = o;
	snprintf(id, 48, "%s %llu", dev, ino);
	return 1;
}

/* fs_lk held: how the maps files name the slot's file. Linux shows an overlay file's own numbers, fstat may not: so look at a mapping */
static void fs_learn(uint32_t s)
{
	char ln[512], id[48], pr[5];
	uint64_t v[3];
	void *p = mmap(NULL, 4096, PROT_NONE, MAP_SHARED, fs_slot[s].fd, 0);
	FILE *f = p == MAP_FAILED ? NULL : fopen("/proc/self/maps", "re");
	while (f && fgets(ln, sizeof(ln), f))
		if (fs_line(ln, v, pr, id) && v[0] <= (uintptr_t)p && (uintptr_t)p < v[1]) {
			memcpy(fs_slot[s].id, id, sizeof(id));
			fs_slot[s].known = 1;
		}
	if (f)
		fclose(f);
	if (p != MAP_FAILED)
		munmap(p, 4096);
}

int64_t um_skas_fs_maps(um_as_t h, struct um_fs_map *out, uint32_t max)
{
	struct skas_as *as = as_get(h);
	char ln[512], id[48], pr[5], path[40];
	uint64_t v[3];
	uint32_t n = 0;
	if (!as || !as->ip)
		return -EINVAL;
	snprintf(path, sizeof(path), "/proc/%d/maps", (int)as->pid);
	FILE *f = fopen(path, "re");
	if (!f)
		return -errno;
	pthread_mutex_lock(&fs_lk);
	for (uint32_t s = 0; s < UM_FS_SLOTS; s++)
		if (fs_slot[s].fd && !fs_slot[s].known)
			fs_learn(s);
	while (fgets(ln, sizeof(ln), f)) {
		if (!fs_line(ln, v, pr, id) || v[0] >= STUB_BASE)
			continue;
		if (pr[3] == 'p') {
			const char *ino = strchr(id, ' ');
			if (v[0] >= UM_KWIN_BASE || !ino || !strcmp(ino, " 0"))
				continue;        /* anonymous, or the kernel's and this program's own files */
			if (n < max)
				out[n] = (struct um_fs_map){ v[0], v[1], UM_FS_PA | UM_FS_PRIV | v[0],
					(pr[0] == 'r' ? UM_PROT_READ : 0) | (pr[1] == 'w' ? UM_PROT_WRITE : 0) | (pr[2] == 'x' ? UM_PROT_EXEC : 0) };
			n++;
			continue;
		}
		for (uint32_t s = 0; s < UM_FS_SLOTS; s++) {
			if (!fs_slot[s].fd || !fs_slot[s].known || strcmp(fs_slot[s].id, id))
				continue;
			if (n < max)
				out[n] = (struct um_fs_map){ v[0], v[1], UM_FS_PA | (uint64_t)s << UM_FS_SLOT_SHIFT | v[2],
					(pr[0] == 'r' ? UM_PROT_READ : 0) | (pr[1] == 'w' ? UM_PROT_WRITE : 0) | (pr[2] == 'x' ? UM_PROT_EXEC : 0) };
			n++;
			break;
		}
	}
	pthread_mutex_unlock(&fs_lk);
	fclose(f);
	return n;
}

/* One change of this process's own mappings for a kernel thread that holds no lock. as->lock all the same: ip_drop unmaps
   what it has read in the maps file, and that address must not have become private memory meanwhile. The kernel can not
   switch threads in here: an interrupt that finds host code running stays pending, and a thread of fast mode runs until
   it blocks */
static int64_t ip_exec_lock(struct skas_as *as, const uint64_t op[7])
{
	pthread_mutex_lock(&as->lock);
	struct skas_as *const was = ip_lk;
	ip_lk = as;
	const int64_t r = atomic_load(&as->dead) ? -ESRCH : ip_exec(as, op);
	ip_lk = was;
	pthread_mutex_unlock(&as->lock);
	return r;
}

/* hostops_b.h hosted_advise. Advice needs no lock of the host: the caller has the addresses for itself */
#define HO_PIECE (2ull << 20)
int64_t um_skas_hosted_advise(um_as_t h, uint64_t va, uint64_t size, uint32_t how)
{
	static const int adv[] = { MADV_FREE, MADV_DONTNEED, 21 /* MADV_PAGEOUT */, 23 /* MADV_POPULATE_WRITE */ };
	struct skas_as *as = as_get(h);
	if (!as || !as->ip || um_ip_self != as->ip)
		return -EPERM;
	if ((how > UM_HA_UNMAP && (how & ~3u) != UM_HA_PROT) || ((va | size) & 4095) || !size)
		return -EINVAL;
	if (how == UM_HA_MAP_RW || how == UM_HA_MAP_R) {
		const struct um_as_op o = { .op = 1,
			.prot = UM_PROT_READ | (how == UM_HA_MAP_RW ? UM_PROT_WRITE : 0), .va = va,
		                            .pa = UM_HOSTED_PA, .size = size };
		uint64_t raw[7];
		const int e = hosted_encode(as, &o, raw);
		if (e)
			return e;
		const int64_t r = ip_exec_lock(as, raw);
		return r < 0 && r >= -4095 ? r : 0;
	}
	if ((how & ~3u) == UM_HA_PROT) {
		const uint64_t raw[7] = { SYS_mprotect, va, size, how & 3 };
		return ip_exec_lock(as, raw);
	}
	if (how == UM_HA_UNMAP) {
		/* Linux holds the map lock of the process while it frees the pages of a munmap, and every other mmap
		   and mprotect waits. So much memory goes in pieces before, and the munmap finds nothing */
		const uint64_t raw[7] = { SYS_munmap, va, size };
		if (va >= STUB_BASE || size > STUB_BASE - va || (va + size > UM_KWIN_BASE && va < IP_END))
			return -EINVAL;
		for (uint64_t o = 0; size > HO_PIECE && o < size; o += HO_PIECE)
			(void)syscall(SYS_madvise, va + o, size - o < HO_PIECE ? size - o : HO_PIECE, MADV_DONTNEED);
		return ip_exec_lock(as, raw);
	}
	if (how == UM_HA_FREE)
		um_ip_lazy_mark(as->ip);
	return syscall(SYS_madvise, va, size, adv[how]) ? -errno : 0;
}

/* hostops_b.h hosted_lazy */
int64_t um_skas_hosted_lazy(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return !as || !as->ip ? -EINVAL : um_ip_lazy_of((int)as->pid);
}

/* hostops_b.h hosted_anon */
int64_t um_skas_hosted_anon(um_as_t h)
{
	struct skas_as *as = as_get(h);
	return !as || !as->ip ? -EINVAL : um_ip_anon(as->ip);
}

/* hostops_b.h hosted_pages; bits NULL: hosted_present */
int64_t um_skas_hosted_pages(um_as_t h, const uint64_t (*r)[2], uint32_t n, uint64_t base, uint64_t *bits)
{
	struct skas_as *as = as_get(h);
	struct page_region v[32];
	char path[48];
	int64_t sum = 0;
	if (!as || !as->ip)
		return -EINVAL;
	snprintf(path, sizeof path, "/proc/%d/pagemap", (int)as->pid);
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	for (uint32_t i = 0; i < n && sum >= 0; i++) {
		uint64_t s = r[i][0];
		while (s < r[i][1]) {
			struct pm_scan_arg a = { .size = sizeof(a), .start = s, .end = r[i][1], .vec = (uintptr_t)v, .vec_len = 32,
			                         .category_inverted = PAGE_IS_PFNZERO | PAGE_IS_FILE,
			                         .category_mask = PAGE_IS_PFNZERO | PAGE_IS_FILE,
			                         .category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED, .return_mask = PAGE_IS_PRESENT };
			const int k = ioctl(fd, PAGEMAP_SCAN, &a);
			if (k < 0) {
				sum = -errno;
				break;
			}
			for (int j = 0; j < k; j++) {
				sum += (int64_t)(v[j].end - v[j].start);
				for (uint64_t p = v[j].start; bits && p < v[j].end; p += 4096)
					bits[(p - base) >> 18] |= 1ull << ((p - base) >> 12 & 63);
			}
			if (a.walk_end <= s) {
				sum = -EAGAIN;         /* what was not looked at must not pass for absent */
				break;
			}
			s = a.walk_end;
		}
	}
	close(fd);
	return sum;
}

int64_t um_skas_hosted_present(um_as_t h, const uint64_t (*r)[2], uint32_t n)
{
	return um_skas_hosted_pages(h, r, n, 0, NULL);
}

/* hostops_b.h hosted_fold. As in hosted_take, an op that fails after the first stops the VM */
int64_t um_skas_hosted_fold(um_as_t h, uint64_t va, uint64_t size, uint32_t prot, uint64_t *bits)
{
	struct skas_as *as = as_get(h);
	const uint32_t n = (uint32_t)(size >> 12);
	const uint64_t r[1][2] = { { va, va + size } };
	const int lp = (prot & UM_PROT_READ ? PROT_READ : 0) | (prot & UM_PROT_WRITE ? PROT_WRITE : 0);
	uint64_t op[UM_HOSTED_FOLD + 1][7];
	int64_t res[UM_HOSTED_FOLD + 1];
	uint32_t k = 0;
	if (!as || !as->ip || !n || n > UM_HOSTED_FOLD || ((va | size) & 4095) || !lp)
		return -EINVAL;
	memset(op, 0, sizeof(op));
	op[0][0] = SYS_mprotect; op[0][1] = va; op[0][2] = size; op[0][3] = PROT_NONE;
	*bits = 0;
	pthread_mutex_lock(&as->lock);
	if (atomic_load(&as->dead)) {
		pthread_mutex_unlock(&as->lock);
		return -ESRCH;
	}
	int e = ip_call(as, (const uint64_t (*)[7])op, 1, res);
	const int64_t p = e ? 0 : um_skas_hosted_pages(h, r, 1, va, bits);
	if (e) {
		pthread_mutex_unlock(&as->lock);
		return e;
	}
	if (p < 0)
		*bits = ~0ull;                 /* cannot look: all of it stays */
	for (uint32_t i = 0, j; i < n; i = j) {
		const uint64_t in = *bits >> i & 1;
		for (j = i + 1; j < n && (*bits >> j & 1) == in; j++)
			;
		op[k][0] = in ? SYS_mprotect : SYS_munmap; op[k][1] = va + ((uint64_t)i << 12); op[k][2] = (uint64_t)(j - i) << 12; op[k++][3] = in ? (uint64_t)lp : 0;
	}
	e = ip_call(as, (const uint64_t (*)[7])op, k, res);
	pthread_mutex_unlock(&as->lock);
	return e ? e : p < 0 ? p : 0;
}

/* hostops_b.h mapped_present */
int64_t um_skas_mapped_present(um_as_t h, const uint64_t (*r)[2], uint32_t n)
{
	struct skas_as *as = as_get(h);
	struct page_region v[32];
	char path[48];
	int64_t sum = 0;
	if (!as || !as->ip)
		return -EINVAL;
	snprintf(path, sizeof path, "/proc/%d/pagemap", (int)as->pid);
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	for (uint32_t i = 0; i < n && sum >= 0; i++) {
		for (uint64_t s = r[i][0]; s < r[i][1];) {
			struct pm_scan_arg a = { .size = sizeof(a), .start = s, .end = r[i][1], .vec = (uintptr_t)v, .vec_len = 32,
			                         .category_mask = PAGE_IS_PRESENT, .return_mask = PAGE_IS_PRESENT };
			const int k = ioctl(fd, PAGEMAP_SCAN, &a);
			if (k < 0) {
				sum = -errno;
				break;
			}
			for (int j = 0; j < k; j++)
				sum += (int64_t)(v[j].end - v[j].start);
			if (a.walk_end <= s)
				break;
			s = a.walk_end;
		}
	}
	close(fd);
	return sum;
}

int64_t um_skas_hosted_unshared(um_as_t h, const uint64_t (*r)[2], uint32_t n)
{
	struct skas_as *as = as_get(h);
	uint64_t v[512];
	char path[48];
	int64_t sum = 0;
	if (!as || !as->ip)
		return -EINVAL;
	snprintf(path, sizeof path, "/proc/%d/pagemap", (int)as->pid);
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	for (uint32_t i = 0; i < n && sum >= 0; i++) {
		for (uint64_t a = r[i][0]; a < r[i][1];) {
			const uint64_t k = (r[i][1] - a) >> 12 < 512 ? (r[i][1] - a) >> 12 : 512;
			if (pread(fd, v, k * 8, (off_t)(a >> 12 << 3)) != (ssize_t)(k * 8)) {
				sum = -EIO;
				break;
			}
			/* bit 56: present and mapped once; bit 62: a swap entry, which without swap is a page being moved. Not a
			 * file's page (bit 61): a private file mapping has those until they are written, and they are not the task's own */
			for (uint64_t j = 0; j < k; j++)
				sum += !(v[j] >> 61 & 1) && ((v[j] >> 56 & 1) || (v[j] >> 62 & 1)) ? 4096 : 0;
			a += k << 12;
		}
	}
	close(fd);
	return sum;
}

int um_skas_ip_thread(um_as_t h, void (*fn)(void *), void *arg)
{
	struct skas_as *as = as_get(h);
	if (!as || !as->ip)
		return EINVAL;
	const uint64_t op[1][7] = { { IP_NR_THREAD, (uint64_t)(uintptr_t)fn, (uint64_t)(uintptr_t)arg } };
	int64_t r = 0;
	pthread_mutex_lock(&as->lock);
	(void)ip_call(as, op, 1, &r);
	pthread_mutex_unlock(&as->lock);
	return (int)-r;
}

static int64_t ip_ut_create(struct skas_as *as, um_uthread_t *out)
{
	struct skas_ut *t;
	const size_t rsz = offsetof(struct skas_ut, xs);
	const uint32_t hs = atomic_load(&G.xsave_size);
	if (G.run_mode != UM_SKAS_RUN_RING)
		return -22;                       /* the frame layout is probed for ring mode only */
	if (posix_memalign((void **)&t, 64, rsz))
		return -12;
	memset(t, 0, rsz);
	if (posix_memalign((void **)&t->fpsave, 64, hs)) {
		free(t);
		return -12;
	}
	memcpy(t->fpsave, ring_fp_init, hs);
	t->magic = UT_MAGIC;
	t->as = as;
	t->ip = 1;
	t->run_cpu = UINT32_MAX;
	atomic_fetch_add(&as->refs, 1);
	pthread_mutex_lock(&as->lock);
	as->nut++;
	pthread_mutex_unlock(&as->lock);
	atomic_fetch_add_explicit(&al_ut_made, 1, memory_order_relaxed);
	t->h = ht_add(&HU, t);
	*out = t->h;
	return 0;
}

/* XSAVEOPT leaves the areas of parts in their initial state as they were: write that state (XNU copies the areas) */
static void ip_fp_canon(uint8_t *x)
{
	static uint32_t off[16], len[16];
	uint64_t bv;
	memcpy(&bv, x + 512, 8);
	if (!(bv & 1)) {
		memset(x, 0, 24);
		x[0] = 0x7f;
		x[1] = 0x03;
		memset(x + 32, 0, 128);
	}
	if (!(bv & 2))
		memset(x + 160, 0, 256);
	for (unsigned i = 2; i < 16; i++) {
		if (!(G.xfeatures >> i & 1) || (bv >> i & 1))
			continue;
		if (!len[i]) {
			unsigned a, b, c, d;
			__cpuid_count(0xd, i, a, b, c, d);
			off[i] = b;
			__atomic_store_n(&len[i], a, __ATOMIC_RELEASE);
		}
		if (off[i] + len[i] <= UM_XSAVE_MAX)
			memset(x + off[i], 0, len[i]);
	}
}
/* uthread_run with flags = UM_UREGS_FPSYNC: the vector state of a thread stopped in a trampoline call. Any process */
static int64_t ip_fpsync(struct skas_ut *t, struct um_uregs *u)
{
	const uint32_t hs = atomic_load(&G.xsave_size);
	ip_fp_canon(t->fpsave);
	memcpy(u->xsave, t->fpsave, hs);
	u->xsave_size = hs;
	return 0;
}
/* XNU_UM_INPROC_TRF bit 2: where a trampoline call spends its time; one busy thread at a time, no atomics */
static struct { uint64_t v[7], n; } ip_ts[8];
static uint64_t ip_ts_last;
void um_skas_ip_tstat(void)
{
	for (int k = 4; k < 8; k++) {
		const uint64_t n = ip_ts[k].n;
		if (n)
		um_log("inproc: trampoline call, variant %d, cycles, %llu calls: XNU %llu, prepare %llu, xrstor %llu, to user code and back %llu, xsave %llu, "
		       "copy registers %llu, finish %llu", k, (unsigned long long)n, (unsigned long long)(ip_ts[k].v[0] / n),
		       (unsigned long long)(ip_ts[k].v[1] / n), (unsigned long long)(ip_ts[k].v[2] / n), (unsigned long long)(ip_ts[k].v[3] / n),
		       (unsigned long long)(ip_ts[k].v[4] / n), (unsigned long long)(ip_ts[k].v[5] / n), (unsigned long long)(ip_ts[k].v[6] / n));
	}
	memset(ip_ts, 0, sizeof(ip_ts));
}

/* as_destroy of an in-process task: when this returns, none of its threads can run user code again. The kernel stops
   them first, so normally there is nothing to do. inrun covers a whole uthread_run: a thread outside one is claimed
   (2), which makes any later uthread_run of it fail with EBUSY; one inside is waited for, and the VM stops at the limit,
   because the kernel is about to reuse the memory it can still write.
   UM_BOOTEXT_STUB_GONE: set by this host (bootext.c). It has this check for in-process tasks and the complete stub exit wait
   of ring mode for the others; the death of a guest process stops the VM, so no death is reported while a
   thread of it runs. A process that is used again had its user mappings dropped and checked before (inproc.c ru_try). */
#define IP_DOWN_MAX_NS 10000000000ull
static _Atomic uint64_t ip_dn_n, ip_dn_walk, ip_dn_claim, ip_dn_busy, ip_dn_max;

static uint32_t ip_down_scan(struct skas_as *as, int *tid)
{
	uint32_t busy = 0;
	pthread_mutex_lock(&HU.lk);            /* a thread leaves the table under this lock before its memory goes */
	for (uint32_t i = 0; i < HU.fresh; i++) {
		struct skas_ut *t = atomic_load(&HU.slot[i]);
		if (!t || t->as != as)
			continue;
		uint32_t z = 0;
		if (atomic_compare_exchange_strong(&t->inrun, &z, 2)) {
			atomic_fetch_add_explicit(&ip_dn_claim, 1, memory_order_relaxed);
		} else if (z == 1) {
			busy++;
			*tid = t->tid;
		}
	}
	pthread_mutex_unlock(&HU.lk);
	return busy;
}

static void ip_down_check(struct skas_as *as)
{
	atomic_fetch_add_explicit(&ip_dn_n, 1, memory_order_relaxed);
#ifdef UM_IP_DOWN_TEST                         /* test build only: a thread that stays in uthread_run for a while, or for ever */
	static _Atomic int tn;
	const char *te = getenv("XNU_UM_IP_DOWN_TEST");
	const int tk = atomic_fetch_add(&tn, 1);
	const int64_t th = te && tk % 8 == 7 ? atoll(te) : 0;   /* ms */
	um_uthread_t tu = 0;
	struct skas_ut *tt = NULL;
	if (th && !ip_ut_create(as, &tu) && (tt = ut_get(tu)))
		atomic_store(&tt->inrun, 1);
#endif
	if (!atomic_load(&as->nut))
		return;
	atomic_fetch_add_explicit(&ip_dn_walk, 1, memory_order_relaxed);
	int tid = 0;
	uint32_t b = ip_down_scan(as, &tid);
	if (b) {
		const uint64_t t0 = mono_ns();
		const uint64_t k = atomic_fetch_add(&ip_dn_busy, 1);
		if (k < 20)
			fprintf(stderr, "skas: inproc: address space of process %d destroyed with %u threads still in user mode (one is %d): waiting\n",
				as->pid, b, tid);
		uint64_t d;
		do {
			const struct timespec ts = { 0, 100000 };
			nanosleep(&ts, NULL);
			d = mono_ns() - t0;
#ifdef UM_IP_DOWN_TEST
			if (tt && th > 0 && d > (uint64_t)th * 1000000)
				atomic_store(&tt->inrun, 0);
#endif
			b = ip_down_scan(as, &tid);
		} while (b && d < IP_DOWN_MAX_NS);
		if (b)
			um_host_abort("inproc: a thread of a destroyed address space is still in user mode after 10 s");
		uint64_t m = atomic_load(&ip_dn_max);
		while (d > m && !atomic_compare_exchange_weak(&ip_dn_max, &m, d))
			;
	}
#ifdef UM_IP_DOWN_TEST
	if (tt)
		skas_uthread_destroy_ptr(tt);
#endif
}

void um_skas_ip_down_stat(void)
{
	fprintf(stderr, "skas: inproc: %llu address spaces destroyed, %llu with threads left (%llu stopped for good), %llu waited for user mode, longest %llu us\n",
		(unsigned long long)atomic_load(&ip_dn_n), (unsigned long long)atomic_load(&ip_dn_walk), (unsigned long long)atomic_load(&ip_dn_claim),
		(unsigned long long)atomic_load(&ip_dn_busy), (unsigned long long)(atomic_load(&ip_dn_max) / 1000));
}

static int64_t ip_run(struct skas_ut *t, struct um_uregs *u, struct um_uevent *ev)
{
	struct ipthr *h = um_ip_thr;
	const uint64_t xa = h && h->trf & 4 ? __builtin_ia32_rdtsc() : 0;
	const uint32_t hs = atomic_load(&G.xsave_size);
	memset(ev, 0, sizeof(*ev));
	if (!h || um_ip_self != t->as->ip)
		um_host_abort("inproc: uthread_run outside the thread's own guest process");
	if (!is_canon(u->rip) || !is_canon(u->fs_base) || !is_canon(u->gs_base))
		return -22;
	if (u->xsave_size == hs) {
		if (ring_xsave_ok(u->xsave))
			return -22;
		memcpy(t->fpsave, u->xsave, hs);
	} else if (u->xsave_size && ring_put_xsave_padded(t->fpsave, u, hs)) {
		return -22;
	}                                         /* 0 = keep: fpsave is the last image */
	u->xsave_size = hs;
	u->rflags = (u->rflags & 0x250dd5) | 0x202; /* what a user program may set, interrupts on */
	extern uint64_t um_ip_rfbm;
	if (!um_ip_rfbm)
		um_ip_rfbm = G.xfeatures & ~0x200ull;
	if (__builtin_expect((u->rflags & 0x100) && RL.on, 0) && rwl_step(t->as))
		return -22;                       /* single step runs on the original library pages */
	h->u = u;
	h->fpimg = t->fpsave;
	h->kickp = &t->kick;
	h->xt = (h->trf & 4) != 0;
	h->fast = (h->trf & 2) && h->sig == -1 && u->rip == h->tr_va + 2 && u->rcx == u->rip && !u->fs_base && (u->rflags & ~0xd5ull) == 0x202;
	t->tid = h->tid > 0 ? h->tid : (h->tid = (int)syscall(SYS_gettid));
	for (;;) {
		if (atomic_load(&t->as->batch_in))
			batch_barrier_wait(t->as);
		atomic_store(&t->running, 1);
		ft_end();
		um_ip_out();
		const uint64_t xb = h->xt ? __builtin_ia32_rdtsc() : 0;
		const int r = um_ip_enter(h, u, t->fpsave, G.xfeatures & ~0x200ull);
		const uint64_t xe = h->xt ? __builtin_ia32_rdtsc() : 0;
		um_ip_in();
		atomic_store(&t->running, 0);
		if (r == 0 && h->sig == -1) {
			ev->kind = UM_UEV_SYSCALL;
			ev->addr = h->tr_va;
			atomic_fetch_add_explicit(&ip_tr, 1, memory_order_relaxed);
			if (h->xt) {
				const uint64_t xf = __builtin_ia32_rdtsc();
				if (ip_ts_last && xa - ip_ts_last < 30000 && h->ts[1] - h->ts[0] < 30000) {
					const uint64_t v[7] = { xa - ip_ts_last, xb - xa, h->ts[0] - xb, h->ts[1] - h->ts[0], h->ts[2] - h->ts[1], xe - h->ts[2], xf - xe };
					for (int i = 0; i < 7; i++)
						ip_ts[h->trf & 7].v[i] += v[i];
					ip_ts[h->trf & 7].n++;
				}
				ip_ts_last = xf;
			}
			return 0;
		}
		if (r == 0 && h->sig != KICK_SIG) {
			if (h->sig == SIGSEGV && h->si.si_code == SEGV_PKUERR)
				um_ip_stray((uint64_t)(uintptr_t)h->si.si_addr, u->rip);
			ring_classify(t, (uint32_t)h->sig, &h->si, u, ev, h->g);
			atomic_fetch_add_explicit(ev->kind == UM_UEV_FAULT ? &ip_flt : ev->kind == UM_UEV_SYSCALL ? &ip_sys : &ip_oth, 1, memory_order_relaxed);
			ft_begin(ev);
			return 0;
		}
		if (atomic_exchange(&t->kick, 0)) {
			ev->kind = UM_UEV_INTERRUPT;
			ip_fp_canon(t->fpsave);
			memcpy(u->xsave, t->fpsave, hs);
			u->xsave_size = hs;
			return 0;
		}
	}
}

int um_skas_install(struct um_hostops *ops, int physmem_memfd, const struct um_skas_config *cfg)
{
	if (G.inited)
		return -EBUSY;
	struct stat st;
	if (!ops || fstat(physmem_memfd, &st) < 0)
		return -EBADF;
	G.ops = ops;
	G.physmem_fd = physmem_memfd;
	G.page_size = (uint64_t)sysconf(_SC_PAGESIZE);
	G.host_pid = getpid();
	G.phys_size = (uint64_t)st.st_size;
	int32_t pool = 0;
	uint32_t stub_spin_ns = 0, cfg_cspin = 0;
	const char *slv = getenv("XNU_UM_SKAS_SLICE_NS");
	G.slice_ns = slv ? (uint32_t)strtoul(slv, NULL, 0) : 0;
	if (cfg) {
		if (cfg->size < offsetof(struct um_skas_config, spawn_mode))
			return -EINVAL;
#define CFG_HAS(f) (cfg->size >= offsetof(struct um_skas_config, f) + sizeof(cfg->f))
		if (CFG_HAS(spawn_mode))
			G.spawn_mode = cfg->spawn_mode;
		if (CFG_HAS(pool))
			pool = cfg->pool;
		if (CFG_HAS(check))
			CK.mode = cfg->check;
		if (CFG_HAS(run_mode))
			G.run_mode = cfg->run_mode == UM_SKAS_RUN_RING ? UM_SKAS_RUN_RING : UM_SKAS_RUN_PTRACE;
		if (CFG_HAS(stub_spin_ns))
			stub_spin_ns = cfg->stub_spin_ns;
		if (CFG_HAS(cspin_ns))
			cfg_cspin = cfg->cspin_ns;
		if (CFG_HAS(slice_ns) && cfg->slice_ns)
			G.slice_ns = cfg->slice_ns;
#undef CFG_HAS
		G.phys_base = cfg->phys_base;
		if (cfg->phys_size)
			G.phys_size = cfg->phys_size;
		G.fault_mode = cfg->fault_mode;
		G.mm_mode = cfg->mm_mode;
		G.spin_ns = cfg->spin_ns;
		G.cpu_self = cfg->cpu_self;
		G.e2d = cfg->errno_to_darwin;
	}
	unsigned a, b, c, d;
	if (__get_cpuid_count(0xd, 0, &a, &b, &c, &d))
		atomic_store(&G.xsave_size, b);  /* refined by the first NT_X86_XSTATE read / ring boot frame */
	const char *rmv = getenv("XNU_UM_SKAS_RUN");
	if (rmv && !strcmp(rmv, "ring"))
		G.run_mode = UM_SKAS_RUN_RING;
	else if (rmv && !strcmp(rmv, "ptrace"))
		G.run_mode = UM_SKAS_RUN_PTRACE;
	if (G.run_mode == UM_SKAS_RUN_RING && !(getauxval(AT_HWCAP2) & 2 /* HWCAP2_FSGSBASE */)) {
		fprintf(stderr, "skas: ring mode needs user FSGSBASE (rdgsbase/wrgsbase), not enabled here: using ptrace\n");
		G.run_mode = UM_SKAS_RUN_PTRACE;
	}
	if (G.run_mode == UM_SKAS_RUN_RING && ring_layout_init() < 0) {
		fprintf(stderr, "skas: ring mode: no usable XSAVE sigframe layout on this host: using ptrace\n");
		G.run_mode = UM_SKAS_RUN_PTRACE;
	}
	if (G.run_mode == UM_SKAS_RUN_RING) {
		/* ring wait tuning (see kt_ewma): XNU_UM_SKAS_NAP=<ns> [NAP_DEFAULT_NS], 0 = off; XNU_UM_SKAS_WSPIN=<ns>
		   [WSPIN_DEFAULT_NS] */
		const char *nv = getenv("XNU_UM_SKAS_NAP"), *wv = getenv("XNU_UM_SKAS_WSPIN");
		uint64_t nap = nv ? strtoull(nv, NULL, 0) : NAP_DEFAULT_NS, ws = wv ? strtoull(wv, NULL, 0) : WSPIN_DEFAULT_NS;
		G.nap_ns = (uint32_t)(nap > 100000000ull ? 100000000ull : nap);
		G.wspin_ns = (uint32_t)(ws > 1000000ull ? 1000000ull : ws);
		const char *av = getenv("XNU_UM_SKAS_ASPIN");   /* adaptive vCPU spin (ring_run1) */
		const char *tv = getenv("XNU_UM_SKAS_ASPIN_NS"); /* stub spin-through budget, ns (0 = off) */
		const uint64_t ts = tv ? strtoull(tv, NULL, 0) : 0;
		G.tspin_ns = (uint32_t)(ts > 1000000ull ? 1000000ull : ts);
		if (G.tspin_ns)
			fprintf(stderr, "skas: ring spin-through: the stub spins up to %.3g us for events this "
				"thread's XNU answers within that on average, and sleeps at once for the others "
				"(XNU_UM_SKAS_ASPIN_NS; replaces the NAP hint's class average)\n", G.tspin_ns / 1e3);
		G.aspin = av ? atoi(av) > 0 : ASPIN_DEFAULT;
		const char *rwv = getenv("XNU_UM_SYSRW");   /* sysrw.h */
		RW.on = rwv && *rwv == '1';
		if (RW.on && getenv("XNU_UM_SYSRW_TEST"))
			rw_guest_table();
		else {
			const char *l = getenv("XNU_UM_SYSRW_LIB"), *p = getenv("XNU_UM_INPROC_SYSRW");
			RL.ring = RW.on && l && *l == '1';
			RL.ip = um_ip_on && p && *p == '1';
			if (RL.ring || RL.ip) {
				const int r = rwl_init();
				fprintf(stderr, "skas: DIAGNOSTIC: syscall rewrite of libsystem_kernel: ring tasks %d, in-process tasks %d, rc %d\n", RL.ring, RL.ip, r);
			}
		}
		const char *rsv = getenv("XNU_UM_SYSRW_STATS");
		pthread_t rst;
		if (RL.on && rsv && atoi(rsv) > 0 && (RW.hist = calloc(4096, 4)) != NULL)
			pthread_create(&rst, NULL, rwl_stats_thread, (void *)(uintptr_t)atoi(rsv));
		const char *cv = getenv("XNU_UM_SKAS_COLOC");
		G.coloc = cv && atoi(cv) > 0;
		fs_init();
		if (G.coloc)
			fprintf(stderr, "skas: ring threads run on the CPU of their vCPU thread (XNU_UM_SKAS_COLOC)\n");
		const char *nmv = getenv("XNU_UM_SKAS_NM");
		G.nm = !RW.on && (nmv ? atoi(nmv) > 0 : NM_DEFAULT);
		const char *nsv = getenv("XNU_UM_SKAS_NM_STEAL_US");
		G.nm_steal_ns = (nsv ? (uint32_t)atoi(nsv) : NM_STEAL_US_DEFAULT) * 1000u;
		if (G.nm)
			fprintf(stderr, "skas: N:M ring uthreads: a task has a stub thread per uthread running at once, not per "
				"uthread (XNU_UM_SKAS_NM)\n");
		if (G.nap_ns || G.wspin_ns)
			fprintf(stderr, "skas: ring waits: stub sleeps at once for events XNU answers in more than %.3g us "
				"on average (0 = never); vCPU spins %.3g us more after waking a stub thread\n", G.nap_ns / 1e3,
				G.wspin_ns / 1e3);
	}
	const char *msv = getenv("XNU_UM_SKAS_MMSPIN_NS");
	uint64_t mm_spin_ns = G.mm_mode == UM_SKAS_MM_MAILBOX && msv ? strtoull(msv, NULL, 0) : 0;
	if (mm_spin_ns > 1000000)
		mm_spin_ns = 1000000;
	const char *bsv = getenv("XNU_UM_SKAS_MBSPIN_NS"), *csv = getenv("XNU_UM_SKAS_CSPIN_NS");
	uint64_t mb_spin_ns = G.mm_mode == UM_SKAS_MM_MAILBOX && bsv ? strtoull(bsv, NULL, 0) : 0;
	uint64_t cspin_ns = G.mm_mode != UM_SKAS_MM_MAILBOX ? 0 : csv ? strtoull(csv, NULL, 0) : CSPIN_NS_DEFAULT;
	if (G.mm_mode == UM_SKAS_MM_MAILBOX && cfg_cspin)       /* --skas cspin=<ns> wins over the environment */
		cspin_ns = cfg_cspin == UINT32_MAX ? 0 : cfg_cspin;
	if (mb_spin_ns > 1000000)
		mb_spin_ns = 1000000;
	if (cspin_ns > 100000)
		cspin_ns = 100000;
	if ((G.run_mode == UM_SKAS_RUN_RING && (stub_spin_ns || G.tspin_ns)) || mm_spin_ns || mb_spin_ns || cspin_ns) {
		/* the stub's spin loops are one pause per iteration: measure what that costs here */
		uint64_t t0 = mono_ns();
		for (int i = 0; i < 20000; i++)
			__builtin_ia32_pause();
		uint64_t per = (mono_ns() - t0) / 20000;
		if (G.run_mode == UM_SKAS_RUN_RING && stub_spin_ns) {
			G.stub_spin_iters = (uint32_t)(stub_spin_ns / (per ? per : 1));
			if (!G.stub_spin_iters)
				G.stub_spin_iters = 1;
		}
		if (G.run_mode == UM_SKAS_RUN_RING && G.tspin_ns)
			G.tspin_iters = (uint32_t)(G.tspin_ns / (per ? per : 1)) + 1;
		if (mm_spin_ns)
			G.mm_spin_iters = (uint32_t)(mm_spin_ns / (per ? per : 1)) + 1;
		if (mb_spin_ns)
			G.mb_spin_iters = (uint32_t)(mb_spin_ns / (per ? per : 1)) + 1;
		if (cspin_ns)
			G.cspin_iters = (uint32_t)(cspin_ns / (per ? per : 1)) + 1;
	}
	int fd = build_code_memfd();
	if (fd < 0)
		return fd;
	G.code_fd = fd;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 256 * 1024);
	int e = pthread_create(&G.spawner, &at, spawner_main, NULL);
	pthread_attr_destroy(&at);
	if (e) {
		close(fd);
		return -e;
	}
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 256 * 1024);
	if (pthread_create(&G.reaper, &at, reaper_main, NULL) == 0)
		RP.started = 1;
	pthread_attr_destroy(&at);
	if (G.spawn_mode == UM_SKAS_SPAWN_ZYGOTE && zygote_start() < 0)
		G.spawn_mode = UM_SKAS_SPAWN_FORK;  /* direct fork-like spawning still works */
	ops->as_create = skas_as_create;
	ops->as_destroy = skas_as_destroy;
	ops->as_map = skas_as_map;
	ops->as_unmap = skas_as_unmap;
	ops->as_protect = skas_as_protect;
	ops->as_batch = skas_as_batch;
	ops->uthread_create = skas_uthread_create;
	ops->uthread_destroy = skas_uthread_destroy;
	ops->uthread_run = skas_uthread_run;
	ops->uthread_kick = skas_uthread_kick;
	/* (hostops v6): free-page reporting; XNU_UM_PHYS_DISCARD=0 leaves the op absent (kernel: off) */
#if UM_HOSTOPS_VERSION >= 6
	const char *pdv = getenv("XNU_UM_PHYS_DISCARD");
	if ((!pdv || !*pdv || *pdv != '0') && ops->phys_discard == NULL)
		ops->phys_discard = skas_phys_discard;
#else
	(void)skas_phys_discard;        /* a v5 header has no phys_discard slot */
#endif
	const char *inj = getenv("XNU_UM_SKAS_FAULTINJ");
	if (inj && *inj) {
		CK.inject = (uint32_t)strtoul(inj, NULL, 0);
		if (CK.inject)
			fprintf(stderr, "skas: FAULT INJECTION: dropping every %u-th unmap op\n", CK.inject);
	}
	const char *ckv = getenv("XNU_UM_SKAS_CHECK");
	if (ckv && *ckv)
		CK.mode = (uint32_t)strtoul(ckv, NULL, 0);
	if (CK.mode) {
		CK.pm_dev = st.st_dev;
		CK.pm_ino = st.st_ino;
		fprintf(stderr, "skas: CHECK mode %#x: shadowing every as_* op, comparing with /proc/<stub>/maps\n", CK.mode);
	}
	const char *dfv = getenv("XNU_UM_SKAS_DEFER");
	/* on by default in ring + mailbox mode; XNU_UM_SKAS_DEFER=0 turns it off */
	G.defer = G.run_mode == UM_SKAS_RUN_RING && G.mm_mode == UM_SKAS_MM_MAILBOX && !(dfv && !strcmp(dfv, "0"));
	/* with the as_batch2 barrier: on by default. XNU_UM_AS_DEFER=0 turns it off (the kernel
	   then
	   falls back to full send waits by itself), =check also asserts at every resume. Needs ring + mailbox mode with
	   XNU_UM_SKAS_DEFER on and no skas check mode; otherwise off (said only when it was asked for explicitly). */
	const char *adv = getenv("XNU_UM_AS_DEFER");
	int adexpl = adv && (!strcmp(adv, "1") || !strcmp(adv, "check"));
	if (!(adv && !strcmp(adv, "0"))) {
		if (!G.defer || CK.mode) {
			if (adexpl)
				fprintf(stderr, "skas: XNU_UM_AS_DEFER needs ring + mailbox mode, XNU_UM_SKAS_DEFER on and no check mode: off\n");
		} else {
			G.defer_mt = 1;
			G.defer_check = adv && !strcmp(adv, "check");
			ops->as_batch2 = skas_as_batch2;  /* only with the barrier (run_enter) active */
			const char *sv = getenv("XNU_UM_AS2_TEST_STALL_US");
			as2_stall_ns = sv && *sv ? strtoull(sv, NULL, 0) * 1000ull : 0;
			const char *nb = getenv("XNU_UM_AS2_TEST_NOBARRIER");
			as2_nobarrier = nb && !strcmp(nb, "1");
			if (as2_stall_ns || as2_nobarrier)
				fprintf(stderr, "skas: as_batch2 test knobs: stall %llu us, barrier %s\n",
					(unsigned long long)(as2_stall_ns / 1000ull), as2_nobarrier ? "OFF" : "on");
			fprintf(stderr, "skas: deferred as ops for multi-thread tasks on%s\n",
				G.defer_check ? " (check: asserting at every resume)"
				: adexpl ? "" : " (default; XNU_UM_AS_DEFER=0 turns it off)");
		}
	} else {
		fprintf(stderr, "skas: deferred as ops off (XNU_UM_AS_DEFER=0)\n");
	}
	/* on by default (10 s); XNU_UM_SKAS_PTTRIM=0 turns it off */
	const char *ptv = getenv("XNU_UM_SKAS_PTTRIM");
	double pts = ptv && *ptv ? strtod(ptv, NULL) : 10;
	if (pts > 0 && (G.mm_mode != UM_SKAS_MM_MAILBOX || CK.mode)) {
		if (ptv && *ptv)
			fprintf(stderr, "skas: XNU_UM_SKAS_PTTRIM needs mailbox mm mode and no check mode: page-table trim off\n");
	} else if (pts > 0) {
		uint64_t idle = pts > 86400 ? 86400000000000ull : (uint64_t)(pts * 1e9);
		PT.period_ns = idle / 2;
		if (PT.period_ns < 10000000ull)
			PT.period_ns = 10000000ull;
		if (PT.period_ns > 2000000000ull)
			PT.period_ns = 2000000000ull;
		PT.idle_passes = (uint32_t)((idle + PT.period_ns - 1) / PT.period_ns);
		/* XNU_UM_SKAS_PTEVICT=<seconds> (default 60, 0 = off): tasks idle that long lose their VMAs too */
		const char *evv = getenv("XNU_UM_SKAS_PTEVICT");
		double evs = evv && *evv ? strtod(evv, NULL) : 60;
		if (evs > 0) {
			uint64_t ev = evs > 86400 ? 86400000000000ull : (uint64_t)(evs * 1e9);
			uint64_t p = (ev + PT.period_ns - 1) / PT.period_ns;
			PT.ev_passes = p < PT.idle_passes ? PT.idle_passes : p > UINT32_MAX - 1 ? UINT32_MAX - 1 : (uint32_t)p;
		}
		PT.on = 1;
		pthread_attr_init(&at);
		pthread_attr_setstacksize(&at, 256 * 1024);
		if (pthread_create(&PT.thr, &at, pt_main, NULL))
			PT.on = 0;
		pthread_attr_destroy(&at);
		fprintf(stderr, "skas: page-table trim %s: tasks idle %.3g s get their page tables freed (checked every %.3g s)\n",
			PT.on ? "on" : "failed to start", idle / 1e9, PT.period_ns / 1e9);
		if (PT.on && PT.ev_passes)
			fprintf(stderr, "skas: VMA eviction on: tasks idle %.3g s lose their VMAs until they run again\n",
				PT.ev_passes * (PT.period_ns / 1e9));
	}
	const char *alv = getenv("XNU_UM_SKAS_ALLOC");
	if (alv && *alv && *alv != '0') {
		atexit(alloc_line);
		const unsigned ap = (unsigned)strtoul(alv, NULL, 0);
		pthread_t at;
		if (ap > 1 && pthread_create(&at, NULL, alloc_thread, (void *)(uintptr_t)ap) == 0)
			pthread_detach(at);
	}
	const char *stv = getenv("XNU_UM_SKAS_STATS");
	if (stv && *stv && *stv != '0') {
		ops->as_create = st_as_create;
		ops->as_destroy = st_as_destroy;
		ops->as_map = st_as_map;
		ops->as_unmap = st_as_unmap;
		ops->as_protect = st_as_protect;
		ops->as_batch = st_as_batch;
		if (ops->as_batch2)
			ops->as_batch2 = st_as_batch2;
		ops->uthread_create = st_ut_create;
		ops->uthread_destroy = st_ut_destroy;
		ops->uthread_run = st_ut_run;
		{
			const uint64_t c0 = rd_tsc(), n0 = mono_ns();
			struct timespec cs = { 0, 20000000 };
			nanosleep(&cs, NULL);
			const uint64_t c1 = rd_tsc(), n1 = mono_ns();
			tsc_per_ns = n1 > n0 ? (double)(c1 - c0) / (double)(n1 - n0) : 0;
		}
		prof_on = 1;
		atexit(um_skas_stats_dump);  /* hosts that leave with _exit(): use XNU_UM_SKAS_STATS=<seconds> */
		unsigned period = (unsigned)strtoul(stv, NULL, 0);
		pthread_t st;
		if (period > 1 && pthread_create(&st, NULL, st_thread, (void *)(uintptr_t)period) == 0)
			pthread_detach(st);
	}
	G.inited = 1;
	if (pool == 0)
		pool = UM_SKAS_POOL_DEFAULT;
	if (pool > POOL_MAX)
		pool = POOL_MAX;
	if (pool > 0) {
		pthread_attr_init(&at);
		pthread_attr_setstacksize(&at, 256 * 1024);
		P.want = pool;
		if (pthread_create(&P.thr, &at, pool_main, NULL))
			P.want = 0;
		pthread_attr_destroy(&at);
	}
	return 0;
}

/* the waits named at as_wait_gone keep the promise in every run and mm mode of this backend */
int um_skas_stub_gone(void)
{
	return G.inited;
}
