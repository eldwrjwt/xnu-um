/*
 * inproc on arm64: what differs from x86_64 (runtime/inproc_arch.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * No isolation: user code can read and write kernel memory. The way in and out is ipentry.S; Darwin's thread register is TPIDR_EL0,
 * so the entry code puts the host's back before any C runs and leaves the user's in h->ufs.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "inproc_arch.h"
#include <errno.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/rseq.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FPSIMD_MAGIC_ 0x46508001u
#define ESR_MAGIC_    0x45535201u
void *um_arch_uc_rec(void *uc, uint32_t magic);         /* arch.c */
void um_host_abort(const char *why) __attribute__((noreturn));
struct fp_rec { uint32_t magic, size, fpsr, fpcr; __uint128_t v[32]; };

/* ---- start */
#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif
static int g_mark;                            /* first word of struct pthread in a thread that pthread_create made */
static uint32_t g_psr = 0xf0000000u;          /* the bits of pstate that user code owns: NZCV, and DIT and SSBS where the CPU has them */
static void *mark_main(void *a)
{
	*(int *)a = *(const int *)pthread_self();
	return NULL;
}
int ia_check(void)
{
	const unsigned long hw = getauxval(AT_HWCAP);
	pthread_t t;
	g_psr |= (hw >> 24 & 1) << 24 | (hw >> 28 & 1) << 12;       /* HWCAP_DIT, HWCAP_SSBS */
	if (pthread_create(&t, NULL, mark_main, &g_mark) || pthread_join(t, NULL)) {
		fprintf(stderr, "xnu-um: inproc: cannot make a thread\n");
		return -1;
	}
	const long pg = sysconf(_SC_PAGESIZE);
	const unsigned long fr = getauxval(AT_MINSIGSTKSZ);
	const int keys = prctl(61 /* PR_PAC_GET_ENABLED_KEYS */, 0, 0, 0, 0);    /* -1: the CPU has none */
	if (pg != (long)IP_PG)
		fprintf(stderr, "xnu-um: inproc: this Linux has pages of %ld bytes, 4096 are needed\n", pg);
	else if (sizeof(struct ipthr) + 2 * fr + 16384 > IA_ASZ)
		fprintf(stderr, "xnu-um: inproc: a signal frame of %lu bytes is too large\n", fr);
	else if (keys > 0)
		fprintf(stderr, "xnu-um: inproc: pointer authentication keys are still on (%#x)\n", (unsigned)keys);
	else
		return 0;
	return -1;
}
int ia_key_alloc(void) { return -1; }
int ia_key_set(uint64_t va, uint64_t size, int prot, int key) { (void)va; (void)size; (void)prot; (void)key; errno = ENOSYS; return -1; }

/* ---- thread control blocks: struct pthread, then [thread pointer] two words, then the thread variables */
static long tcb_below(void) { return (long)(ia_tp() - (uint64_t)pthread_self()); }
int ia_tid_off(void)
{
	const uint8_t *t = (const uint8_t *)(uintptr_t)ia_tp();
	const int me = (int)syscall(SYS_gettid);
	int r = 0;
	for (long o = -tcb_below(); o < 0; o += 4)
		if (*(const int *)(const void *)(t + o) == me) {
			if (r)
				return 0;                /* two places: not the layout this file knows */
			r = (int)o;
		}
	return r;
}
void ia_tls_fill(uint8_t *t, const void *img, uint64_t fsz, uint64_t sz, uint64_t align)
{
	uint8_t *d = t + ((16 + align - 1) & ~(align - 1));
	memset(d, 0, sz);
	memcpy(d, img, fsz);
	/* The first word of struct pthread: glibc 2.34 has "more than one thread" there. With 0 the locks and malloc of this thread skip the
	   atomic step (tls/one.c: counts lost, assertion). pthread_create sets it, clone() does not: as a real thread has it (ia_check). */
	*(int *)(void *)(t - tcb_below()) = g_mark;
	*(int *)(void *)(t + __rseq_offset + 4) = -2;        /* rseq not registered */
}

/* ---- a guest process, from inside */
/* What Linux's restart rule takes from x0 comes back in the signal's 16 bits of data; see install_filter in a64inproc.c */
#define X0_ONES 0x7fffu
#define X0_KEPT 0x7ffeu
#define X0_LOST 0xfffeu
_Static_assert((IP_HOST & 0xffffffffu) == 0 && (IP_VDSO + 0x100000) >> 32 == IP_HOST >> 32, "the filter compares the halves of an address");
void ia_filter_on(void)
{
	static const uint32_t top = (uint32_t)((IP_VDSO + 0x100000) & 0xffffffffu);
	struct sock_filter f[] = {
		/* host code: [IP_HOST, IP_VDSO + 1 MiB). It may do everything but a private futex: um_ip_sigc says who and stops */
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(IP_HOST >> 32), 0, 8),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer)),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, top, 6, 0),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_futex, 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, FUTEX_PRIVATE_FLAG, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_KEPT),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		/* user code */
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)-514, 2, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)-516, 6, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_KEPT),
		/* -514 */
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xffffffffu, 9, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, X0_KEPT, 9, 0),
		BPF_STMT(BPF_ALU | BPF_OR | BPF_K, SECCOMP_RET_TRAP),
		BPF_STMT(BPF_RET | BPF_A, 0),
		/* -516 */
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xffffffffu, 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, X0_KEPT, 4, 0),
		BPF_STMT(BPF_ALU | BPF_OR | BPF_K, SECCOMP_RET_TRAP | 0x8000u),
		BPF_STMT(BPF_RET | BPF_A, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | 0x8000u | X0_ONES),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_ONES),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_LOST),
	};
	const struct sock_fprog p = { sizeof(f) / sizeof(f[0]), f };
	if (syscall(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &p))
		_exit(121);
}
extern const char um_ip_sigentry[], um_ip_sigrestore[];
static uint64_t async_mask(void)
{
	static const int sync[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS };
	uint64_t mask = ~0ull;
	for (unsigned i = 0; i < sizeof(sync) / sizeof(sync[0]); i++)
		mask &= ~(1ull << (sync[i] - 1));
	return mask;
}
/* Inside every handler all signals wait that no instruction raises: the entry code is never interrupted half way */
void ia_signals_on(const int *sig, unsigned n)
{
	const struct { const void *h; unsigned long flags; const void *rest; uint64_t mask; } sa = {
		um_ip_sigentry, SA_SIGINFO | SA_ONSTACK | SA_NODEFER | SA_RESTART | 0x04000000 /* SA_RESTORER */, um_ip_sigrestore, async_mask() };
	for (unsigned i = 0; i < n; i++)
		if (syscall(SYS_rt_sigaction, sig[i], &sa, NULL, 8))
			_exit(122);
}
void ia_thread_init(struct ipthr *h) { (void)h; }
/* There are no rewritten call sites here, so nobody reads the word. But the check of a cleaned process wants to find exactly this page filled:
   that shows that its scan sees pages at all (inproc.c ru_try) */
void ia_upg_init(void) { *(volatile uint64_t *)(IP_UPG + UPG_ENTRY * IP_PG) = 1; }

/* One run of user code. 1: a kick was pending, user code did not run; else what um_ip_leave was given. Asynchronous signals are blocked from
   the look at the flag until rt_sigreturn has loaded the user's registers, so a kick is seen here or stops the user code. */
int um_ip_go(struct ipthr *h, void *frame, uint64_t user_tp);
int um_ip_enter(struct ipthr *h, const struct um_uregs *u, const void *xsave, uint64_t rfbm)
{
	struct { siginfo_t si; ucontext_t uc; } f __attribute__((aligned(16)));     /* struct rt_sigframe */
	const uint64_t all = async_mask();
	uint64_t old;
	int r = 1;
	(void)xsave; (void)rfbm;                /* the vector registers are in u */
	syscall(SYS_rt_sigprocmask, SIG_BLOCK, &all, &old, 8);
	if (!atomic_load(h->kickp)) {
#ifdef IA_TEST
		/* Linux reads the frame itself: it must not lie in the kernel window, which is mapped page by page on a fault */
		if ((uint64_t)(uintptr_t)&f >= UM_KWIN_BASE && (uint64_t)(uintptr_t)&f < IP_HOST)
			um_host_abort("inproc: signal frame in the kernel window");
#endif
		mcontext_t *m = &f.uc.uc_mcontext;
		struct fp_rec *p = (struct fp_rec *)(void *)m->__reserved;
		memset(&f, 0, offsetof(__typeof__(f), uc.uc_mcontext.__reserved) + sizeof(*p) + 16);        /* 16: the record that ends the list */
		memcpy(&f.uc.uc_sigmask, &old, 8);
		f.uc.uc_stack.ss_sp = (uint8_t *)h + 1024;                 /* as thr_enter set it: rt_sigreturn sets it again */
		f.uc.uc_stack.ss_size = IA_ASZ - 1024;
		memcpy(m->regs, u->x, sizeof(u->x));
		m->regs[29] = u->fp;
		m->regs[30] = u->lr;
		m->sp = u->sp;
		m->pc = u->pc;
		m->pstate = u->cpsr & g_psr;
		p->magic = FPSIMD_MAGIC_;
		p->size = sizeof(*p);
		p->fpsr = u->fpsr;
		p->fpcr = u->fpcr;
		memcpy(p->v, u->v, sizeof(p->v));
		r = um_ip_go(h, &f, u->tpidrro_el0);
	}
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &old, NULL, 8);
	return r;
}

/* ---- a signal frame */
uint64_t ia_pc(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h)
{
	(void)h;
	return si->si_signo == SIGSYS ? (uint64_t)(uintptr_t)si->si_call_addr : uc->uc_mcontext.pc;
}
void ia_set_pc(ucontext_t *uc, uint64_t pc) { uc->uc_mcontext.pc = pc; }
uint32_t ia_access(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h)
{
	(void)si; (void)h;
	const uint64_t *r = um_arch_uc_rec((void *)(uintptr_t)uc, ESR_MAGIC_);
	if (!r)
		return 0;
	return ia_esr_access(r[1]);
}
static uint64_t sys_x0(const siginfo_t *si, const ucontext_t *uc)
{
	const uint32_t d = (uint32_t)si->si_errno & 0xffff, up = d & 0x7fff;
	if (d == X0_KEPT)
		return uc->uc_mcontext.regs[0];
	if (d == X0_LOST) {
		static const char m[] = "\nxnu-um: inproc: Linux overwrote x0 of a system call and its value cannot be told; stopping\n";
		(void)!write(2, m, sizeof(m) - 1);
		syscall(SYS_exit_group, 135);
	}
	return (uint64_t)(up == X0_ONES ? 0xffffffffu : up) << 32 | (uint32_t)(d & 0x8000 ? -516 : -514);
}
void ia_sys_args(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h, uint64_t a[6])
{
	(void)h;
	for (int i = 0; i < 6; i++)
		a[i] = uc->uc_mcontext.regs[i];
	a[0] = sys_x0(si, uc);
}
void ia_regs_out(struct ipthr *h, const siginfo_t *si, const ucontext_t *uc, int part)
{
	const mcontext_t *m = &uc->uc_mcontext;
	struct um_uregs *u = h->u;
	const struct fp_rec *f = um_arch_uc_rec((void *)(uintptr_t)uc, FPSIMD_MAGIC_);
	if (part || !f)                       /* rt_sigreturn loads everything at once */
		_exit(123);
	const uint64_t *e = um_arch_uc_rec((void *)(uintptr_t)uc, ESR_MAGIC_);
	h->g[0] = e ? e[1] : 0;               /* for skas/arm64/skas_arm64.c */
	memcpy(u->x, m->regs, sizeof(u->x));
	if (si->si_signo == SIGSYS)
		u->x[0] = sys_x0(si, uc);
	u->fp = m->regs[29];
	u->lr = m->regs[30];
	u->sp = m->sp;
	u->pc = ia_pc(si, uc, h);
	u->cpsr = (uint32_t)m->pstate;
	u->tpidrro_el0 = h->ufs;
	u->fpsr = f->fpsr;
	u->fpcr = f->fpcr;
	memcpy(u->v, f->v, sizeof(u->v));
}
#ifdef UM_SYCPU
void ia_hold(const ucontext_t *uc, const struct ipthr *h) { (void)uc; (void)h; }
void ia_hold_say(void) { }
#endif
