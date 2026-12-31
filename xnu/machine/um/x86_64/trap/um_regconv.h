/*
 * xnu-um x86_64: conversion between XNU's saved user state and the host-ops register file.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The canonical user register state of a thread stays where XNU keeps it
 * (thread->machine.iss = x86_saved_state64_t, thread->machine.ifps = XSAVE image,
 * thread->machine.cthread_self = TSD base) so every unmodified consumer (unix_syscall64,
 * mach_call_munger64, machine_thread_get/set_state, sendsig, ptrace, exception delivery,
 * core dumps) keeps working. struct um_uregs is only the transport format of
 * ops->uthread_run(); we convert on every user entry/exit.
 *
 * Pure logic. Before including, define the type um_x86_ss64_t:
 *   kernel:  typedef x86_saved_state64_t um_x86_ss64_t;
 *   tests:   a layout-identical mirror (tests/test_regconv.c asserts the offsets).
 */
#ifndef UM_X86_REGCONV_H
#define UM_X86_REGCONV_H

#ifndef UM_REGCONV_HAVE_SS64
#error "define um_x86_ss64_t and UM_REGCONV_HAVE_SS64 before including um_regconv.h"
#endif

/* Darwin x86_64 user selectors (osfmk/i386/seg.h: USER64_CS = 0x2b, USER_DS = 0x23) */
#define UM_DARWIN_USER64_CS 0x2bu
#define UM_DARWIN_USER_DS   0x23u

/* RFLAGS bits user code may change (XNU: EFL_USER_SET / EFL_USER_CLEAR in i386/eflags.h) */
#define UM_EFL_CF   0x00000001u
#define UM_EFL_IF   0x00000200u
#define UM_EFL_IOPL 0x00003000u
#define UM_EFL_NT   0x00004000u
#define UM_EFL_RF   0x00010000u
#define UM_EFL_VM   0x00020000u
#define UM_EFL_VIF  0x00080000u
#define UM_EFL_VIP  0x00100000u
#define UM_EFL_USER_SET   (UM_EFL_IF | 0x2u)
#define UM_EFL_USER_CLEAR (UM_EFL_IOPL | UM_EFL_NT | UM_EFL_RF | UM_EFL_VM | UM_EFL_VIF | UM_EFL_VIP)

static inline uint64_t
um_x86_sanitize_rflags(uint64_t rf)
{
	return (rf & ~(uint64_t)UM_EFL_USER_CLEAR) | UM_EFL_USER_SET;
}

/*
 * XNU state -> transport.
 *  fp/fp_size: thread's XSAVE image (NULL if the thread never touched FP: the host then
 *              uses its default initial FP state, signalled by xsave_size == 0).
 */
static inline void
um_x86_ss_to_uregs(const um_x86_ss64_t *ss, const void *fp, uint32_t fp_size,
    uint64_t tsd_base, struct um_uregs *r)
{
	r->rax = ss->rax; r->rbx = ss->rbx; r->rcx = ss->rcx; r->rdx = ss->rdx;
	r->rdi = ss->rdi; r->rsi = ss->rsi; r->rbp = ss->rbp; r->rsp = ss->isf.rsp;
	r->r8 = ss->r8;   r->r9 = ss->r9;   r->r10 = ss->r10; r->r11 = ss->r11;
	r->r12 = ss->r12; r->r13 = ss->r13; r->r14 = ss->r14; r->r15 = ss->r15;
	r->rip = ss->isf.rip;
	r->rflags = um_x86_sanitize_rflags(ss->isf.rflags);
	r->cs = UM_DARWIN_USER64_CS;
	r->fs = ss->fs;
	r->gs = ss->gs;
	r->fs_base = 0;
	r->gs_base = tsd_base;
	r->flags = 0;
	if (fp != NULL && fp_size != 0) {
		uint32_t n = fp_size < UM_XSAVE_MAX ? fp_size : UM_XSAVE_MAX;
		const uint8_t *s = (const uint8_t *)fp;
		for (uint32_t i = 0; i < n; i++) {
			r->xsave[i] = s[i];
		}
		r->xsave_size = n;
	} else {
		r->xsave_size = 0;
	}
}

/*
 * transport -> XNU state. Returns the number of FP bytes stored into fp (0 if none).
 * The XSAVE image is copied verbatim (both sides use the standard, non-compacted XSAVE layout,
 * which is also the layout of XNU's x86_avx512_thread_state); the caller marks ifps valid.
 */
static inline uint32_t
um_x86_uregs_to_ss(const struct um_uregs *r, um_x86_ss64_t *ss, void *fp, uint32_t fp_size)
{
	uint32_t n = 0;

	ss->rax = r->rax; ss->rbx = r->rbx; ss->rcx = r->rcx; ss->rdx = r->rdx;
	ss->rdi = r->rdi; ss->rsi = r->rsi; ss->rbp = r->rbp; ss->isf.rsp = r->rsp;
	ss->r8 = r->r8;   ss->r9 = r->r9;   ss->r10 = r->r10; ss->r11 = r->r11;
	ss->r12 = r->r12; ss->r13 = r->r13; ss->r14 = r->r14; ss->r15 = r->r15;
	ss->isf.rip = r->rip;
	ss->isf.rflags = um_x86_sanitize_rflags(r->rflags);
	ss->isf.cs = UM_DARWIN_USER64_CS;
	ss->isf.ss = UM_DARWIN_USER_DS;
	ss->fs = (uint32_t)r->fs;
	ss->gs = (uint32_t)r->gs;
	if (fp != NULL && r->xsave_size != 0) {
		uint8_t *d = (uint8_t *)fp;
		n = r->xsave_size < fp_size ? r->xsave_size : fp_size;
		for (uint32_t i = 0; i < n; i++) {
			d[i] = r->xsave[i];
		}
	}
	return n;
}

/* Darwin syscall classes (osfmk/mach/i386/syscall_sw.h) */
#define UM_SYSCALL_CLASS_SHIFT 24
#define UM_SYSCALL_CLASS_MASK  (0xFFu << UM_SYSCALL_CLASS_SHIFT)
#define UM_SYSCALL_CLASS_NONE  0
#define UM_SYSCALL_CLASS_MACH  1
#define UM_SYSCALL_CLASS_UNIX  2
#define UM_SYSCALL_CLASS_MDEP  3
#define UM_SYSCALL_CLASS_DIAG  4
#define UM_SYSCALL_CLASS_IPC   5

static inline uint32_t
um_x86_syscall_class(uint64_t rax)
{
	return ((uint32_t)rax & UM_SYSCALL_CLASS_MASK) >> UM_SYSCALL_CLASS_SHIFT;
}

/* Host signal -> x86 trap number (osfmk/i386/trap.h T_*), for UM_UEV_EXCEPTION events. */
#define UM_T_DIVIDE_ERROR       0
#define UM_T_DEBUG              1
#define UM_T_INT3               3
#define UM_T_OVERFLOW           4
#define UM_T_OUT_OF_BOUNDS      5
#define UM_T_INVALID_OPCODE     6
#define UM_T_GENERAL_PROTECTION 13
#define UM_T_PAGE_FAULT         14
#define UM_T_FLOATING_POINT_ERROR 16
#define UM_T_ALIGNMENT_CHECK    17
#define UM_T_SSE_FLOAT_ERROR    19

/* Linux signal numbers / si_codes as delivered by the host (x86_64 Linux ABI) */
#define UM_LINUX_SIGILL  4
#define UM_LINUX_SIGTRAP 5
#define UM_LINUX_SIGBUS  7
#define UM_LINUX_SIGFPE  8
#define UM_LINUX_SIGSEGV 11
#define UM_LINUX_TRAP_BRKPT 1
#define UM_LINUX_TRAP_TRACE 2
#define UM_LINUX_FPE_INTDIV 1
#define UM_LINUX_FPE_INTOVF 2
#define UM_LINUX_BUS_ADRALN 1
#define UM_LINUX_SI_KERNEL  0x80

static inline int
um_x86_signal_to_trapno(int signo, int code)
{
	switch (signo) {
	case UM_LINUX_SIGILL:
		return UM_T_INVALID_OPCODE;
	case UM_LINUX_SIGTRAP:
		return (code == UM_LINUX_TRAP_TRACE) ? UM_T_DEBUG : UM_T_INT3;
	case UM_LINUX_SIGFPE:
		if (code == UM_LINUX_FPE_INTDIV) {
			return UM_T_DIVIDE_ERROR;
		}
		if (code == UM_LINUX_FPE_INTOVF) {
			return UM_T_OVERFLOW;
		}
		return UM_T_SSE_FLOAT_ERROR;
	case UM_LINUX_SIGBUS:
		return (code == UM_LINUX_BUS_ADRALN) ? UM_T_ALIGNMENT_CHECK : UM_T_GENERAL_PROTECTION;
	case UM_LINUX_SIGSEGV:
	default:
		/* SIGSEGV without a fault address (si_code SI_KERNEL) is #GP, e.g. int $0x80, privileged insn */
		return UM_T_GENERAL_PROTECTION;
	}
}

/*
 * UM_UEV_SYSCALL entry kinds (coordinator decision, PROPOSALS.md P-R2): `syscall` arrives with
 * imm16 = 0; `int $0x80/0x81/0x82` arrive as SYSEMU stops with imm16 = the vector.
 * XNU x86_64 (idt64.s): `syscall` dispatches by rax class (hndl_syscall); the int gates go to
 * hndl_unix_scall / hndl_mach_scall / hndl_mdep_scall, which are the 32-bit ABI entries (they call
 * unix_syscall/mach_call_munger/machdep_syscall on a saved_state32). Darwin 64-bit libsystem never
 * uses them; xnu-um has no 32-bit tasks, so on a 64-bit task an int gate is raised as
 * EXC_SYSCALL like an unknown class (the same thing hndl_syscall does for a bad class).
 */
enum um_x86_sysentry {
	UM_X86_SYSENTRY_SYSCALL = 0,     /* dispatch by um_x86_syscall_class(rax) */
	UM_X86_SYSENTRY_INT80   = 0x80,  /* unix (32-bit ABI) */
	UM_X86_SYSENTRY_INT81   = 0x81,  /* mach (32-bit ABI) */
	UM_X86_SYSENTRY_INT82   = 0x82,  /* machdep (32-bit ABI) */
	UM_X86_SYSENTRY_BAD     = -1,
};

static inline int
um_x86_sysentry_from_imm16(uint32_t imm16)
{
	switch (imm16) {
	case 0: return UM_X86_SYSENTRY_SYSCALL;
	case 0x80: return UM_X86_SYSENTRY_INT80;
	case 0x81: return UM_X86_SYSENTRY_INT81;
	case 0x82: return UM_X86_SYSENTRY_INT82;
	default: return UM_X86_SYSENTRY_BAD;
	}
}

/*
 * um_uevent.esr on x86_64 (coordinator decision P-R2): trapno << 32 | x86 error code, filled by the
 * stub-side SIGSEGV handler from the Linux sigframe (REG_TRAPNO, REG_ERR). 0 = not recovered.
 * PF error code bits (Intel SDM): P=1 (protection violation, else not-present), W=2, U=4, RSVD=8, I=16.
 */
#define UM_X86_PF_P     0x1u
#define UM_X86_PF_W     0x2u
#define UM_X86_PF_U     0x4u
#define UM_X86_PF_RSVD  0x8u
#define UM_X86_PF_I     0x10u

static inline uint32_t um_x86_esr_trapno(uint64_t esr) { return (uint32_t)(esr >> 32); }
static inline uint32_t um_x86_esr_err(uint64_t esr)    { return (uint32_t)esr; }

/*
 * PF error code for user_trap() (saved_state isf.err). Use the host's real one when esr carries a
 * page fault, else synthesise it from the already-decoded access kind / not_present
 * (UM_PROT_READ/WRITE/EXEC as in hostops.h). Always a user-mode fault (U).
 */
static inline uint32_t
um_x86_pf_errcode(uint64_t esr, uint32_t access, uint32_t not_present)
{
	if (esr != 0 && um_x86_esr_trapno(esr) == UM_T_PAGE_FAULT) {
		return um_x86_esr_err(esr) | UM_X86_PF_U;
	}
	uint32_t e = UM_X86_PF_U;
	if (!not_present) {
		e |= UM_X86_PF_P;
	}
	if (access & 2u /* UM_PROT_WRITE */) {
		e |= UM_X86_PF_W;
	}
	if (access & 4u /* UM_PROT_EXEC */) {
		e |= UM_X86_PF_I;
	}
	return e;
}

/*
 * Trap number for a UM_UEV_EXCEPTION: prefer the host-recovered trapno (esr), fall back to the
 * signal mapping. #GP from a SIGSEGV carries trapno 13 and the selector error code.
 */
static inline int
um_x86_exception_trapno(uint64_t esr, int signo, int code)
{
	if (esr != 0) {
		return (int)um_x86_esr_trapno(esr);
	}
	return um_x86_signal_to_trapno(signo, code);
}

/* Legacy trap gates used by 32-bit Darwin ABI, recognised in the faulting instruction bytes
   (only needed if a host delivers them as #GP instead of a SYSEMU stop) */
static inline int
um_x86_decode_int_gate(const uint8_t insn[2])
{
	if (insn[0] == 0xcd && (insn[1] == 0x80 || insn[1] == 0x81 || insn[1] == 0x82)) {
		return insn[1];
	}
	return -1;
}

#endif /* UM_X86_REGCONV_H */
