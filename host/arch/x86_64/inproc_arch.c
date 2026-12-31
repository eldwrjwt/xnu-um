/*
 * inproc on x86_64: what differs from other architectures (user/fast/inproc_arch.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime_int.h"
#include "inproc_arch.h"
#include "x86_64/inproc_pkey.h"
#include "um/hostops_b.h"
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/rseq.h>
#include <sys/uio.h>

extern const char um_ip_tramp[], um_ip_tramp_pk[], um_ip_sigentry_pk[], um_ip_sigentry[], um_ip_sigrestore[];
uint32_t um_ip_upkru;                /* key register of user code, 0 = keys off */
uint32_t um_ip_rw;                            /* the per-site trampolines are in use (ipentry.S) */
int ia_key_alloc(void)
{
	const int k = (int)syscall(SYS_pkey_alloc, 0, 0);
	if (k <= 0)
		return -1;
	const int st = um_pkey_try(k, k);
	if (st) {
		if (WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV)
			um_log("inproc: this Linux cannot deliver a signal while a protection key is closed: no keys");
		else
			um_log("inproc: the trial of a signal with a closed protection key failed (status %#x): no keys", st);
		syscall(SYS_pkey_free, k);
		return -1;
	}
	um_ip_upkru = 1u << (2 * k);
	return k;
}

/* ------------------------------------------------ thread control blocks: the thread variables end at the thread pointer */
int ia_tid_off(void)
{
	const uint8_t *t = __builtin_thread_pointer();
	for (int o = 0; o < 0x900; o += 4)
		if (*(const int *)(const void *)(t + o) == getpid())
			return o;
	return 0;
}
void ia_tls_fill(uint8_t *t, const void *img, uint64_t fsz, uint64_t sz, uint64_t align)
{
	(void)align;
	const uint64_t *mine = __builtin_thread_pointer();
	uint64_t *q = (uint64_t *)(void *)t;
	memset(t - sz, 0, sz);
	memcpy(t - sz, img, fsz);
	q[0] = q[2] = (uint64_t)(uintptr_t)t;
	((uint32_t *)(void *)t)[6] = 1;                      /* multiple_threads */
	q[5] = mine[5];                                      /* stack and pointer guards */
	q[6] = mine[6];
	*(int *)(void *)(t + __rseq_offset + 4) = -2;        /* rseq not registered */
}

/* ------------------------------------------------ a guest process, from inside */
/* user code's system calls stop with SIGSYS; host code (its text is in [IP_HOST, IP_VDSO + 1 MiB)) may make any */
void ia_filter_on(void)
{
	static const uint32_t top = (uint32_t)((IP_VDSO + 0x100000) & 0xffffffffu);
	/* a private futex reaches only this process, but all memory of the host program is shared with others: whoever
	   uses one (a lock inside glibc) would lose a wake or never get one. Better a message than a hang: um_ip_sigc */
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_futex, 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, FUTEX_PRIVATE_FLAG, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(IP_HOST >> 32), 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer)),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, top, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
	};
	struct sock_fprog pg = { sizeof(f) / sizeof(f[0]), f };
	if (syscall(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &pg))
		_exit(121);
}
struct ksa { const void *h; unsigned long flags; const void *rest; uint64_t mask; };
void ia_signals_on(const int *sig, unsigned n)
{
	const struct ksa sa = { um_ip_upkru ? um_ip_sigentry_pk : um_ip_sigentry, SA_SIGINFO | SA_ONSTACK | SA_NODEFER | SA_RESTART | 0x04000000 /* SA_RESTORER */, um_ip_sigrestore, 0 };
	for (unsigned i = 0; i < n; i++)
		syscall(SYS_rt_sigaction, sig[i], &sa, NULL, 8);
}
void ia_upg_init(void)
{
	*(uint64_t *)(IP_UPG + UPG_ENTRY * IP_PG) = (uint64_t)(uintptr_t)(um_ip_upkru ? um_ip_tramp_pk : um_ip_tramp);
}

/* ------------------------------------------------ user registers */
void ia_regs_out(struct ipthr *h, const siginfo_t *si, const ucontext_t *uc, int part)
{
	(void)si;
	struct um_uregs *u = h->u;
	memcpy(h->g, uc->uc_mcontext.gregs, sizeof(h->g));
	const uint64_t *g = h->g;
	u->r8 = g[REG_R8]; u->r9 = g[REG_R9]; u->r10 = g[REG_R10]; u->r11 = g[REG_R11];
	u->r12 = g[REG_R12]; u->r13 = g[REG_R13]; u->r14 = g[REG_R14]; u->r15 = g[REG_R15];
	u->rdi = g[REG_RDI]; u->rsi = g[REG_RSI]; u->rbp = g[REG_RBP]; u->rbx = g[REG_RBX];
	u->rdx = g[REG_RDX]; u->rax = g[REG_RAX]; u->rcx = g[REG_RCX];
	if (!part) {                                  /* else: iretq to a bad address: user state, but the registers are all loaded */
		u->rsp = g[REG_RSP];
		u->rip = g[REG_RIP];
		u->rflags = g[REG_EFL];
	}
	u->cs = 0x2b;
	u->fs = u->gs = 0;
	u->fs_base = h->ufs == h->upg ? 0 : h->ufs;
	__asm__ volatile("rdgsbase %0" : "=r"(u->gs_base));
	memcpy(h->fpimg, uc->uc_mcontext.fpregs, u->xsave_size);
	memcpy(u->xsave, h->fpimg, u->xsave_size);
}

/* the trampoline saved the user registers in the thread's page and the vector state in h->fpimg; now on the host stack */
uint64_t um_ip_rfbm;
_Static_assert(offsetof(struct ipthr, ts) == 72 && offsetof(struct ipthr, xt) == 96 && offsetof(struct ipthr, trf) == 100 && offsetof(struct ipthr, fast) == 108, "ipentry.S offsets");
_Static_assert(offsetof(struct ipthr, fpimg) == 64 && offsetof(struct ipthr, upg) == 40, "ipentry.S offsets");
_Static_assert(offsetof(struct um_uregs, fs_base) == 168 && offsetof(struct um_uregs, rip) == 128, "ipentry.S offsets");
void um_ip_trampc(struct ipthr *h) __attribute__((noreturn));
void um_ip_trampc(struct ipthr *h)
{
	const uint64_t *t = (const uint64_t *)(uintptr_t)(h->upg + 512);
	struct um_uregs *u = h->u;
	const uint64_t f = t[18];
	memcpy(u, t, 128);
	h->tr_va = t[16];
	u->rip = u->rcx = t[16] + 2;
	u->rflags = 0x202 | (f >> 8 & 0xd5) | (f & 1) << 11;
	u->r11 = u->rflags;
	u->gs_base = t[22];
	u->fs_base = 0;
	u->cs = 0x2b;
	u->fs = u->gs = 0;
	if ((h->trf & 1) && (u->flags & UM_UREGS_FPOK))
		u->xsave_size = 0;           /* stays in fpimg; XNU asks for it when it needs it (UM_UREGS_FPSYNC) */
	else
		memcpy(u->xsave, h->fpimg, u->xsave_size);
	h->sig = -1;
	h->early = 0;
	um_ip_leave(h, 0);
}
