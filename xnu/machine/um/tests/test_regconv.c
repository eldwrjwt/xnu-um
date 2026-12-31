/*
 * Host unit test for x86_64/um_regconv.h (x86_saved_state64 + XSAVE <-> struct um_uregs).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The mirror below is a field-for-field copy of osfmk/mach/i386/thread_status.h
 * (struct x86_saved_state64 / x86_64_intr_stack_frame, xnu-12377.121.6). The expected offsets
 * were taken from that header; the kernel build re-asserts them against the real type
 * (x86_64/um_trap.c).
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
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

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

_Static_assert(offsetof(um_x86_ss64_t, r10) == 24, "syscall args contiguous rdi,rsi,rdx,r10,r8,r9");
_Static_assert(offsetof(um_x86_ss64_t, cr2) == 48, "cr2");
_Static_assert(offsetof(um_x86_ss64_t, rax) == 120, "rax");
_Static_assert(offsetof(um_x86_ss64_t, isf) == 144, "isf");
_Static_assert(sizeof(um_x86_ss64_t) == 208, "x86_saved_state64 size");
/* hostops: GPR part in x86_thread_state64_t order */
_Static_assert(offsetof(struct um_uregs, rax) == 0 && offsetof(struct um_uregs, rsp) == 56 &&
    offsetof(struct um_uregs, r8) == 64 && offsetof(struct um_uregs, rip) == 128 &&
    offsetof(struct um_uregs, gs) == 160 && offsetof(struct um_uregs, gs_base) == 176, "um_uregs");
_Static_assert(offsetof(struct um_uregs, xsave) % 64 == 0, "xsave alignment");

static void
test_roundtrip(void)
{
	um_x86_ss64_t ss, ss2;
	static struct um_uregs r;
	uint8_t fp[2688], fp2[2688];
	uint64_t *w = (uint64_t *)(void *)&ss;

	for (size_t i = 0; i < sizeof(ss) / 8; i++) {
		w[i] = 0x1111111111111111ull * (i + 1);
	}
	ss.gs = 0x0f; ss.fs = 0; ss.ds = ss.es = 0x23;
	ss.isf.rflags = 0x246 | UM_EFL_IOPL | UM_EFL_NT;   /* privileged bits must be stripped */
	ss.isf.cs = 0x8;                                  /* kernel cs must never leak to user */
	for (size_t i = 0; i < sizeof(fp); i++) {
		fp[i] = (uint8_t)(i * 7 + 3);
	}

	um_x86_ss_to_uregs(&ss, fp, 832, 0x7000deadb000ull, &r);
	CHECK(r.rax == ss.rax && r.rbx == ss.rbx && r.rcx == ss.rcx && r.rdx == ss.rdx);
	CHECK(r.rdi == ss.rdi && r.rsi == ss.rsi && r.rbp == ss.rbp && r.rsp == ss.isf.rsp);
	CHECK(r.r8 == ss.r8 && r.r9 == ss.r9 && r.r10 == ss.r10 && r.r11 == ss.r11);
	CHECK(r.r12 == ss.r12 && r.r13 == ss.r13 && r.r14 == ss.r14 && r.r15 == ss.r15);
	CHECK(r.rip == ss.isf.rip);
	CHECK(r.rflags == 0x246);
	CHECK(r.cs == 0x2b);
	CHECK(r.gs_base == 0x7000deadb000ull && r.fs_base == 0);
	CHECK(r.gs == 0x0f);
	CHECK(r.xsave_size == 832 && memcmp(r.xsave, fp, 832) == 0);

	/* host modifies registers: syscall return value + carry, new TSD-independent regs */
	r.rax = 0x42;
	r.rdx = 0x43;
	r.rflags |= UM_EFL_CF;
	memset(&ss2, 0, sizeof(ss2));
	memset(fp2, 0, sizeof(fp2));
	uint32_t n = um_x86_uregs_to_ss(&r, &ss2, fp2, sizeof(fp2));
	CHECK(n == 832);
	CHECK(memcmp(fp2, fp, 832) == 0 && fp2[832] == 0);
	CHECK(ss2.rax == 0x42 && ss2.rdx == 0x43 && (ss2.isf.rflags & UM_EFL_CF));
	CHECK(ss2.rdi == ss.rdi && ss2.r10 == ss.r10 && ss2.r15 == ss.r15 && ss2.isf.rsp == ss.isf.rsp);
	CHECK(ss2.isf.cs == 0x2b && ss2.isf.ss == 0x23);
	CHECK((ss2.isf.rflags & (UM_EFL_IOPL | UM_EFL_NT)) == 0 && (ss2.isf.rflags & UM_EFL_IF));
	CHECK(ss2.cr2 == 0);  /* untouched */

	/* FP image larger than the thread's save area is truncated, smaller is partial */
	r.xsave_size = 2688;
	n = um_x86_uregs_to_ss(&r, &ss2, fp2, 512);
	CHECK(n == 512);
	/* thread without FP state */
	um_x86_ss_to_uregs(&ss, NULL, 0, 0, &r);
	CHECK(r.xsave_size == 0);
	n = um_x86_uregs_to_ss(&r, &ss2, fp2, sizeof(fp2));
	CHECK(n == 0);
}

static void
test_classes(void)
{
	CHECK(um_x86_syscall_class(0x2000004) == UM_SYSCALL_CLASS_UNIX);   /* write */
	CHECK(um_x86_syscall_class(0x100001f) == UM_SYSCALL_CLASS_MACH);   /* mach_msg_trap */
	CHECK(um_x86_syscall_class(0x3000003) == UM_SYSCALL_CLASS_MDEP);   /* thread_fast_set_cthread_self */
	CHECK(um_x86_syscall_class(0x4000000) == UM_SYSCALL_CLASS_DIAG);
	CHECK(um_x86_syscall_class(0xffffffff02000004ull) == UM_SYSCALL_CLASS_UNIX); /* upper bits ignored */
	CHECK(um_x86_syscall_class(4) == UM_SYSCALL_CLASS_NONE);

	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGILL, 0) == UM_T_INVALID_OPCODE);
	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGTRAP, UM_LINUX_TRAP_BRKPT) == UM_T_INT3);
	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGTRAP, UM_LINUX_TRAP_TRACE) == UM_T_DEBUG);
	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGFPE, UM_LINUX_FPE_INTDIV) == UM_T_DIVIDE_ERROR);
	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGFPE, 3) == UM_T_SSE_FLOAT_ERROR);
	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGBUS, UM_LINUX_BUS_ADRALN) == UM_T_ALIGNMENT_CHECK);
	CHECK(um_x86_signal_to_trapno(UM_LINUX_SIGSEGV, UM_LINUX_SI_KERNEL) == UM_T_GENERAL_PROTECTION);

	uint8_t i80[2] = { 0xcd, 0x80 }, i81[2] = { 0xcd, 0x81 }, ud2[2] = { 0x0f, 0x0b };
	CHECK(um_x86_decode_int_gate(i80) == 0x80);
	CHECK(um_x86_decode_int_gate(i81) == 0x81);
	CHECK(um_x86_decode_int_gate(ud2) == -1);
}

static void
test_sysentry_esr(void)
{
	CHECK(um_x86_sysentry_from_imm16(0) == UM_X86_SYSENTRY_SYSCALL);
	CHECK(um_x86_sysentry_from_imm16(0x80) == UM_X86_SYSENTRY_INT80);
	CHECK(um_x86_sysentry_from_imm16(0x82) == UM_X86_SYSENTRY_INT82);
	CHECK(um_x86_sysentry_from_imm16(0x83) == UM_X86_SYSENTRY_BAD);

	/* host-provided esr: trapno 14, write to a present read-only page from user mode (err 7) */
	uint64_t esr = ((uint64_t)UM_T_PAGE_FAULT << 32) | 0x7;
	CHECK(um_x86_esr_trapno(esr) == 14 && um_x86_esr_err(esr) == 7);
	CHECK(um_x86_pf_errcode(esr, 1, 1) == 0x7);          /* esr wins over the decoded fields */
	/* no esr: synthesise from access/not_present */
	CHECK(um_x86_pf_errcode(0, 1, 1) == UM_X86_PF_U);                                  /* read, not present */
	CHECK(um_x86_pf_errcode(0, 2, 0) == (UM_X86_PF_U | UM_X86_PF_P | UM_X86_PF_W));   /* write, protection */
	CHECK(um_x86_pf_errcode(0, 4, 1) == (UM_X86_PF_U | UM_X86_PF_I));                 /* ifetch */
	/* esr of a non-PF trap is ignored for the PF error code */
	CHECK(um_x86_pf_errcode((uint64_t)13 << 32, 2, 1) == (UM_X86_PF_U | UM_X86_PF_W));

	CHECK(um_x86_exception_trapno(((uint64_t)13 << 32) | 0x10, UM_LINUX_SIGSEGV, UM_LINUX_SI_KERNEL) == 13);
	CHECK(um_x86_exception_trapno(((uint64_t)6 << 32), UM_LINUX_SIGSEGV, 0) == UM_T_INVALID_OPCODE);
	CHECK(um_x86_exception_trapno(0, UM_LINUX_SIGILL, 0) == UM_T_INVALID_OPCODE);
}

int
main(void)
{
	test_roundtrip();
	test_classes();
	test_sysentry_esr();
	if (failures) {
		printf("test_regconv: %d FAILURES\n", failures);
		return 1;
	}
	printf("test_regconv: all passed\n");
	return 0;
}
