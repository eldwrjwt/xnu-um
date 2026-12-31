/*
 * xnu-um x86_64: kernel-mode synchronous exceptions other than #PF (PROPOSALS P-M9, kernel side, hostops v5).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * On a Mac, ud1/ud2 in kernel code (clang -ftrap-function, os_hard_trap, XNU's soft traps), int3
 * (DebuggerTrapWithState: panics and stackshot) and #DE reach kernel_trap() through the IDT. Here the
 * host sees SIGILL/SIGTRAP/SIGFPE on a vCPU thread; with hostops v5 it calls um_ktrap_entry() on the
 * faulting stack with the register file. This builds the x86_saved_state64 kernel_trap() expects,
 * runs it, and hands the (possibly advanced) registers back:
 *   - #UD: handle_kernel_breakpoint() decodes `ud1l code(%eax),%eax`, resumes recoverable soft traps
 *     at the next instruction, or panics with XNU's reason string;
 *   - #BP: kdp_i386_trap() -> handle_debugger_trap() runs the debugger operation DebuggerTrapWithState
 *     saved (stackshot, panic) and returns;
 *   - anything else: kernel_trap()'s panic path.
 * Registered by um_start.c through set_ktrap_entry. A host that leaves the slot NULL keeps the old
 * behaviour (host crash dump).
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/misc_protos.h>
#include <i386/cpu_data.h>
#include <i386/eflags.h>
#include <i386/seg.h>
#include <i386/thread.h>
#include <i386/trap.h>
#include <i386/trap_internal.h>
#include "../um_private.h"
#include "um_x86.h"

uint64_t um_ktrap_count[UM_MAX_CPUS];

int um_ktrap_entry(uint32_t cpu, uint32_t trapno, void *regs);

int
um_ktrap_entry(uint32_t cpu, uint32_t trapno, void *regs)
{
	struct um_uregs *r = regs;
	x86_saved_state_t st;
	x86_saved_state64_t *ss = &st.ss_64;
	bool irq = um_irq_enabled();

	if (r == NULL || (trapno != T_INVALID_OPCODE && trapno != T_INT3 && trapno != T_DIVIDE_ERROR)) {
		return 1;
	}
	if (cpu < UM_MAX_CPUS) {
		um_ktrap_count[cpu]++;
	}
	bzero(&st, sizeof(st));
	st.flavor = x86_SAVED_STATE64;
	ss->rax = r->rax; ss->rbx = r->rbx; ss->rcx = r->rcx; ss->rdx = r->rdx;
	ss->rdi = r->rdi; ss->rsi = r->rsi; ss->rbp = r->rbp; ss->isf.rsp = r->rsp;
	ss->r8 = r->r8;   ss->r9 = r->r9;   ss->r10 = r->r10; ss->r11 = r->r11;
	ss->r12 = r->r12; ss->r13 = r->r13; ss->r14 = r->r14; ss->r15 = r->r15;
	ss->isf.rip = r->rip;
	/* kernel_trap() restores the interrupt state from IF: give it the soft mask's */
	ss->isf.rflags = (r->rflags & ~(uint64_t)EFL_IF) | (irq ? EFL_IF : 0);
	ss->isf.cs = KERNEL64_CS;
	ss->isf.ss = KERNEL_DS;
	ss->isf.trapno = trapno;
	ss->isf.err = 0;
	ss->cr2 = 0;

	kernel_trap(&st, NULL);         /* returns only if the trap was handled */

	(void)ml_set_interrupts_enabled(irq);
	r->rax = ss->rax; r->rbx = ss->rbx; r->rcx = ss->rcx; r->rdx = ss->rdx;
	r->rdi = ss->rdi; r->rsi = ss->rsi; r->rbp = ss->rbp; r->rsp = ss->isf.rsp;
	r->r8 = ss->r8;   r->r9 = ss->r9;   r->r10 = ss->r10; r->r11 = ss->r11;
	r->r12 = ss->r12; r->r13 = ss->r13; r->r14 = ss->r14; r->r15 = ss->r15;
	r->rip = ss->isf.rip;
	return 0;
}
