/*
 * Host unit test for x86_64/um_trap_core.h (return-to-user loop decisions).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <um/hostops.h>

struct mirror_isf {
	uint16_t trapno, cpu;
	uint32_t _pad;
	uint64_t trapfn, err, rip, cs, rflags, rsp, ss;
};
typedef struct {
	uint64_t rdi, rsi, rdx, r10, r8, r9;
	uint64_t cr2, r15, r14, r13, r12, r11, rbp, rbx, rcx, rax;
	uint32_t gs, fs, ds, es;
	struct mirror_isf isf;
} um_x86_ss64_t;
#define UM_REGCONV_HAVE_SS64 1
#include "../x86_64/um_regconv.h"
#include "../x86_64/um_trap_core.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define CLS(c) ((uint64_t)(c) << 24)

static void
test_classify(void)
{
	/* `syscall` by class (idt64.s hndl_syscall) */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, CLS(2) | 4) == UM_ACT_UNIX);     /* write */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, CLS(1) | 31) == UM_ACT_MACH);    /* mach_msg_trap */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, CLS(3) | 3) == UM_ACT_MDEP);     /* thread_fast_set_cthread_self */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, CLS(4)) == UM_ACT_DIAG);
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, 0x14) == UM_ACT_EXC_SYSCALL);    /* class 0 */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, CLS(5) | 1) == UM_ACT_EXC_SYSCALL); /* IPC class: not dispatched by hndl_syscall */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, CLS(0x7f)) == UM_ACT_EXC_SYSCALL);
	/* upper 32 bits of rax are ignored like `movl R64_RAX(%r15), %eax` */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0, 0xdead000000000000ull | CLS(2) | 20) == UM_ACT_UNIX);
	/* int gates on a 64-bit task */
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0x80, CLS(2) | 4) == UM_ACT_EXC_SYSCALL);
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0x81, 0) == UM_ACT_EXC_SYSCALL);
	CHECK(um_trap_classify(UM_UEV_SYSCALL, 0x33, 0) == UM_ACT_EXC_SYSCALL);
	CHECK(um_trap_classify(UM_UEV_FAULT, 0, 0) == UM_ACT_FAULT);
	CHECK(um_trap_classify(UM_UEV_EXCEPTION, 0, 0) == UM_ACT_EXCEPTION);
	CHECK(um_trap_classify(UM_UEV_INTERRUPT, 0, 0) == UM_ACT_INTERRUPT);
	CHECK(um_trap_classify(UM_UEV_DEAD, 0, 0) == UM_ACT_DEAD);
	CHECK(um_trap_classify(0, 0, 0) == UM_ACT_BAD_EVENT);
	CHECK(um_trap_classify(99, 0, 0) == UM_ACT_BAD_EVENT);
}

static void
test_exception_frame(void)
{
	struct um_trap_exc_frame f;

	/* hostops contract: esr = trapno << 32 | err */
	f = um_trap_exception_frame((13ull << 32) | 0x1a, UM_LINUX_SIGSEGV, UM_LINUX_SI_KERNEL);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION && f.err == 0x1a);
	f = um_trap_exception_frame(6ull << 32, UM_LINUX_SIGILL, 2);
	CHECK(f.trapno == UM_T_INVALID_OPCODE && f.err == 0);
	f = um_trap_exception_frame(3ull << 32, UM_LINUX_SIGTRAP, 0x80);
	CHECK(f.trapno == UM_T_INT3);
	f = um_trap_exception_frame(19ull << 32, UM_LINUX_SIGFPE, 6);
	CHECK(f.trapno == UM_T_SSE_FLOAT_ERROR);
	/* no esr: signal mapping */
	f = um_trap_exception_frame(0, UM_LINUX_SIGSEGV, UM_LINUX_SI_KERNEL);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION && f.err == 0);
	f = um_trap_exception_frame(0, UM_LINUX_SIGFPE, UM_LINUX_FPE_INTDIV);
	CHECK(f.trapno == UM_T_DIVIDE_ERROR);
	f = um_trap_exception_frame(0, UM_LINUX_SIGTRAP, UM_LINUX_TRAP_BRKPT);
	CHECK(f.trapno == UM_T_INT3);
	f = um_trap_exception_frame(0, UM_LINUX_SIGTRAP, UM_LINUX_TRAP_TRACE);
	CHECK(f.trapno == UM_T_DEBUG);
	/* #AC: XNU's vector 17 is T_WATCHPOINT and user_trap() would panic -> #GP */
	f = um_trap_exception_frame(0, UM_LINUX_SIGBUS, UM_LINUX_BUS_ADRALN);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION);
	f = um_trap_exception_frame(17ull << 32, UM_LINUX_SIGBUS, UM_LINUX_BUS_ADRALN);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION);
	/* SIGSYS (host seccomp: Linux syscall from Darwin code) -> #GP */
	f = um_trap_exception_frame(0, 31, 1);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION);
	/* host/skas today puts si_addr into esr: must not be misread as trapno<<32|err */
	f = um_trap_exception_frame(0x0000000100003f00ull, UM_LINUX_SIGTRAP, UM_LINUX_TRAP_BRKPT);
	CHECK(f.trapno == UM_T_INT3 && f.err == 0);          /* "trapno" 1 with err != 0 rejected */
	f = um_trap_exception_frame(0x0000000100003f00ull, UM_LINUX_SIGILL, 2);
	CHECK(f.trapno == UM_T_INVALID_OPCODE && f.err == 0);
	f = um_trap_exception_frame(0x0000000d12345678ull, UM_LINUX_SIGBUS, 2);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION && f.err == 0);  /* err > 0xffff rejected */
	f = um_trap_exception_frame(0x00007ff7bfeff000ull, UM_LINUX_SIGSEGV, UM_LINUX_SI_KERNEL);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION && f.err == 0);
	/* a #PF trapno in an EXCEPTION is never used (bogus cr2 for vm_fault) */
	f = um_trap_exception_frame((14ull << 32) | 6, UM_LINUX_SIGSEGV, 1);
	CHECK(f.trapno == UM_T_GENERAL_PROTECTION && f.err == 0);
	/* every result is a vector user_trap() handles */
	for (int sig = 0; sig < 40; sig++) {
		for (int code = -1; code < 0x90; code++) {
			for (uint64_t te = 0; te < 40; te += 1) {
				f = um_trap_exception_frame(te << 32, sig, code);
				CHECK(um_trap_user_trapno_ok(f.trapno));
			}
		}
	}
}

static void
test_misc(void)
{
	/* 16 KiB stack at 0x...4000, thread_kernel_state 72 bytes (x86_kernel_state 64 + allocation_name 8) */
	CHECK(um_trap_stack_top(0x10000004000ull, 0x4000, 72) == 0x10000007fb0ull);
	CHECK((um_trap_stack_top(0x10000004000ull, 0x4000, 64) & 15) == 0);
	CHECK(um_trap_stack_top(0x10000004000ull, 0x4000, 64) == 0x10000007fc0ull);
	/* PF error code for user_trap: host's own if esr carries #PF, else synthesised */
	CHECK(um_x86_pf_errcode((14ull << 32) | 0x7, UM_PROT_WRITE, 0) == 0x7);
	CHECK(um_x86_pf_errcode(0, UM_PROT_WRITE, 1) == (UM_X86_PF_U | UM_X86_PF_W));
	CHECK(um_x86_pf_errcode(0, UM_PROT_EXEC, 0) == (UM_X86_PF_U | UM_X86_PF_P | UM_X86_PF_I));
	CHECK(um_x86_pf_errcode(0, UM_PROT_READ, 1) == UM_X86_PF_U);
}

int
main(void)
{
	test_classify();
	test_exception_frame();
	test_misc();
	if (failures) {
		printf("test_trap_core: %d failures\n", failures);
		return 1;
	}
	printf("test_trap_core: all passed\n");
	return 0;
}
