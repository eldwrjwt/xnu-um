/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * x86_64 on Windows: the ways in that other systems have in arch/x86_64.
 *
 * um_win_irq, um_win_kfault, um_win_ktrap: a thread that was redirected starts here with rsp 128 below where it was
 * interrupted and every other register as it was. Below rsp lay Windows' record of the interruption until just now, so
 * what the trampolines of irq.S want there is put there only here. A kick that comes meanwhile finds host code.
 *
 * um_hst_thunk0: as arch/x86_64/hstack.S, which explains it, but thread-local variables are found through the slots. */
#include "teb.h"
	.text
	.globl um_win_irq
um_win_irq:
	pushq %gs:TEB_SLOT(SLOT_V0)
	jmp um_irq_tramp

	.globl um_win_kfault
um_win_kfault:
	pushq %gs:TEB_SLOT(SLOT_V3)
	pushq %gs:TEB_SLOT(SLOT_V2)
	pushq %gs:TEB_SLOT(SLOT_V1)
	pushq %gs:TEB_SLOT(SLOT_V0)
	jmp um_kfault_tramp

	.globl um_win_ktrap
um_win_ktrap:
	pushq %gs:TEB_SLOT(SLOT_V3)
	pushq %gs:TEB_SLOT(SLOT_V2)
	pushq %gs:TEB_SLOT(SLOT_V1)
	pushq %gs:TEB_SLOT(SLOT_V0)
	jmp um_ktrap_tramp

	.p2align 4
	.globl um_hst_thunk0
um_hst_thunk0:
	.set i, 0
	.rept 128
	.p2align 4
	movl $i, %r11d
	jmp um_hst_common
	.set i, i + 1
	.endr

	.p2align 4
um_hst_common:
	leaq um_hst_real(%rip), %rax
	movq (%rax,%r11,8), %r11
	movq %gs:TEB_SLOT(SLOT_HST_DEPTH), %rax
	testq %rax, %rax                   /* a thread without a host stack */
	jz 1f
	cmpl $0, (%rax)
	jne 1f
	movq %gs:TEB_SLOT(SLOT_HST_TOP), %r10
	movq (%r10), %r10
	testq %r10, %r10
	jz 1f
	incl (%rax)
	movq %rsp, -8(%r10)
	movq (%rsp), %rax
	movq %rax, -16(%r10)
	movq %rbp, -24(%r10)
	movq 8(%rsp), %rax
	leaq -24(%r10), %rbp
	leaq -48(%r10), %rsp
	movq %rax, (%rsp)
	callq *%r11
	movq 16(%rbp), %rsp
	movq (%rbp), %rbp
	movq %gs:TEB_SLOT(SLOT_HST_DEPTH), %rcx
	decl (%rcx)
	ret
1:	jmp *%r11
