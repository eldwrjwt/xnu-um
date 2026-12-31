/*
 * xnu-um x86_64: pure decision logic of the return-to-user loop (um_trap.c).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * No XNU types here: host unit test tests/test_trap_core.c includes it directly.
 * Requires um_regconv.h (syscall class, sysentry, trap numbers, signal mapping) to be included first.
 */
#ifndef UM_X86_TRAP_CORE_H
#define UM_X86_TRAP_CORE_H

#ifndef UM_X86_REGCONV_H
#error "include um_regconv.h before um_trap_core.h"
#endif

/* What the loop does with one um_uevent (osfmk/x86_64/idt64.s hndl_syscall / hndl_alltraps). */
enum um_trap_action {
	UM_ACT_UNIX = 1,        /* hndl_unix_scall64: syscalls_unix++, sti, unix_syscall64(state) */
	UM_ACT_MACH,            /* hndl_mach_scall64: syscalls_mach++, sti, mach_call_munger64(state) */
	UM_ACT_MDEP,            /* hndl_mdep_scall64: sti, machdep_syscall64(state) */
	UM_ACT_DIAG,            /* hndl_diag_scall64: diagCall64(state) with interrupts still off */
	UM_ACT_EXC_SYSCALL,     /* unknown class / int gate on a 64-bit task: sti, i386_exception(EXC_SYSCALL, rax, 1) */
	UM_ACT_FAULT,           /* um_pmap_fast_fault, else user_trap(T_PAGE_FAULT) */
	UM_ACT_EXCEPTION,       /* user_trap(trapno from um_trap_exception_frame) */
	UM_ACT_INTERRUPT,       /* unmask (pending lines are delivered), AST check with the PFZ test */
	UM_ACT_DEAD,            /* stub vanished: kill the task */
	UM_ACT_BAD_EVENT,       /* unknown event kind from the host */
};

static inline int
um_trap_classify(uint32_t kind, uint32_t imm16, uint64_t rax)
{
	switch (kind) {
	case UM_UEV_SYSCALL:
		if (um_x86_sysentry_from_imm16(imm16) != UM_X86_SYSENTRY_SYSCALL) {
			/* int $0x80/0x81/0x82 or an unknown gate: policy in um_regconv.h */
			return UM_ACT_EXC_SYSCALL;
		}
		switch (um_x86_syscall_class(rax)) {
		case UM_SYSCALL_CLASS_MACH: return UM_ACT_MACH;
		case UM_SYSCALL_CLASS_UNIX: return UM_ACT_UNIX;
		case UM_SYSCALL_CLASS_MDEP: return UM_ACT_MDEP;
		case UM_SYSCALL_CLASS_DIAG: return UM_ACT_DIAG;
		default: return UM_ACT_EXC_SYSCALL;
		}
	case UM_UEV_FAULT:     return UM_ACT_FAULT;
	case UM_UEV_EXCEPTION: return UM_ACT_EXCEPTION;
	case UM_UEV_INTERRUPT: return UM_ACT_INTERRUPT;
	case UM_UEV_DEAD:      return UM_ACT_DEAD;
	default:               return UM_ACT_BAD_EVENT;
	}
}

/* x86 vectors that push an error code (Intel SDM vol. 3 table 6-1) */
static inline int
um_x86_vector_has_errcode(uint32_t v)
{
	return v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17 || v == 21;
}

/*
 * Is trap number 'te' something the host signal 'signo' can be raised for? (Linux x86 traps.c:
 * #DE/#OF/#MF/#XM -> SIGFPE, #UD -> SIGILL, #DB/#BP -> SIGTRAP, #TS/#NP/#SS/#GP -> SIGSEGV
 * (SIGBUS for #NP/#SS/#GP in some paths), #AC -> SIGBUS.) #PF is excluded: page faults arrive as
 * UM_UEV_FAULT, a PF trapno in an EXCEPTION would make user_trap() vm_fault a bogus cr2.
 */
static inline int
um_x86_trapno_matches_signal(uint32_t te, int signo)
{
	switch (signo) {
	case UM_LINUX_SIGFPE:  return te == UM_T_DIVIDE_ERROR || te == UM_T_OVERFLOW ||
		       te == UM_T_FLOATING_POINT_ERROR || te == UM_T_SSE_FLOAT_ERROR;
	case UM_LINUX_SIGILL:  return te == UM_T_INVALID_OPCODE;
	case UM_LINUX_SIGTRAP: return te == UM_T_DEBUG || te == UM_T_INT3;
	case UM_LINUX_SIGSEGV: return te == 10 || te == 11 || te == 12 || te == UM_T_GENERAL_PROTECTION;
	case UM_LINUX_SIGBUS:  return te == 11 || te == 12 || te == UM_T_GENERAL_PROTECTION;
	default:               return 0;
	}
}

/*
 * Trap frame (isf.trapno, isf.err) for a UM_UEV_EXCEPTION.
 * hostops.h defines esr = trapno << 32 | error code for x86_64, but a host may fill it with
 * something else (host/user/skas currently stores si_addr there). The recovered trapno is only trusted if
 * it is consistent with the host signal AND its error code is plausible (0 for vectors without one,
 * a 16-bit selector error code otherwise); else the signal mapping decides and err = 0.
 * rip needs no adjustment: the host reports Linux's rip, which already has XNU's semantics
 * (faults such as #UD/#GP point at the instruction, int3/#DB traps point after it).
 */
/*
 * Trap numbers osfmk/i386/trap.c user_trap() has a case for (anything else panics "Unexpected user
 * trap"). Note XNU's vector 17 is T_WATCHPOINT, not #AC: alignment-check SIGBUS (never raised for
 * Darwin code, RFLAGS.AC is not user-settable in practice) becomes #GP = EXC_BAD_ACCESS.
 */
static inline int
um_trap_user_trapno_ok(uint32_t t)
{
	switch (t) {
	case 0: case 1: case 3: case 4: case 5: case 6: case 10: case 11: case 12: case 13:
	case 16: case 19:
		return 1;
	default:
		return 0;   /* 7/9/14 are not raised as EXCEPTION events; 2/8/17/18 panic in user_trap */
	}
}

struct um_trap_exc_frame {
	uint32_t trapno;
	uint32_t err;
};

static inline struct um_trap_exc_frame
um_trap_exception_frame(uint64_t esr, int signo, int code)
{
	struct um_trap_exc_frame f;
	uint32_t te = um_x86_esr_trapno(esr), ee = um_x86_esr_err(esr);

	if (esr != 0 && te < 32 && um_x86_trapno_matches_signal(te, signo) &&
	    (um_x86_vector_has_errcode(te) ? (ee <= 0xffffu) : (ee == 0))) {
		f.trapno = te;
		f.err = um_x86_vector_has_errcode(te) ? ee : 0;
		return f;
	}
	f.trapno = (uint32_t)um_x86_signal_to_trapno(signo, code);
	f.err = 0;
	if (!um_trap_user_trapno_ok(f.trapno)) {
		f.trapno = UM_T_GENERAL_PROTECTION;
	}
	return f;
}

/*
 * Top of a thread's kernel stack for the C loop: the thread_kernel_state block (STACK_IKS,
 * osfmk/i386/thread.h) occupies the last iks_size bytes, Switch_context saves callee-saved registers
 * there. Same value cswitch.s stores in cpu_kernel_stack, aligned down to 16 for the SysV call.
 */
static inline uint64_t
um_trap_stack_top(uint64_t stack, uint64_t stack_size, uint64_t iks_size)
{
	return (stack + stack_size - iks_size) & ~(uint64_t)15;
}

#endif /* UM_X86_TRAP_CORE_H */
