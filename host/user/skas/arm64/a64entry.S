/*
 * xnu-um arm64 in-process user runs: the way in and out (see a64inproc.c).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "a64inproc.h"
	.text

/* void um_a64_enter(struct a64_rec *rec, void *frame): asynchronous signals are blocked. Returns through um_a64_leave.
   After the msr the thread has the user's thread pointer: no thread-local access until um_a64_sig puts ours back. */
	.globl um_a64_enter
	.type um_a64_enter, %function
	.p2align 2
um_a64_enter:
	stp x29, x30, [sp, #-176]!
	stp x19, x20, [sp, #16]
	stp x21, x22, [sp, #32]
	stp x23, x24, [sp, #48]
	stp x25, x26, [sp, #64]
	stp x27, x28, [sp, #80]
	stp d8, d9, [sp, #96]
	stp d10, d11, [sp, #112]
	stp d12, d13, [sp, #128]
	stp d14, d15, [sp, #144]
	mrs x9, fpcr
	str x9, [sp, #160]
	mov x9, sp
	str x9, [x0, #R_HOST_SP]
	ldr x10, [x0, #R_USER_TP]
	mov w11, #1
	str w11, [x0, #R_IN_USER]
	mov sp, x1
	msr tpidr_el0, x10
	mov x8, #139            /* __NR_rt_sigreturn */
	svc #0
	brk #0x58
	.size um_a64_enter, . - um_a64_enter

/* the user run's last signal frame returns here, sp = R_HOST_SP */
	.globl um_a64_leave
	.type um_a64_leave, %function
	.p2align 2
um_a64_leave:
	hint #36                /* bti j */
	ldr x9, [sp, #160]
	msr fpcr, x9
	ldp d14, d15, [sp, #144]
	ldp d12, d13, [sp, #128]
	ldp d10, d11, [sp, #112]
	ldp d8, d9, [sp, #96]
	ldp x27, x28, [sp, #80]
	ldp x25, x26, [sp, #64]
	ldp x23, x24, [sp, #48]
	ldp x21, x22, [sp, #32]
	ldp x19, x20, [sp, #16]
	ldp x29, x30, [sp], #176
	ret
	.size um_a64_leave, . - um_a64_leave

/* Every signal handler of the process is entered here: x0 = sig, x1 = siginfo, x2 = ucontext, x30 = the sigreturn stub.
   A thread that was in user code has the user's thread pointer; its record is found from the signal stack, not from
   it. */
	.globl um_a64_sig
	.type um_a64_sig, %function
	.p2align 2
um_a64_sig:
	hint #34                /* bti c */
	ldr x10, [x2, #UC_SS_SIZE]
	mov x11, #(A64_ALT_SIZE & 0xffff)
	movk x11, #(A64_ALT_SIZE >> 16), lsl #16
	cmp x10, x11
	b.ne 1f
	ldr x9, [x2, #UC_SS_SP]
	sub x9, x9, #A64_REC_SIZE
	ldr w11, [x9, #R_IN_USER]
	cbz w11, 1f
	mrs x12, tpidr_el0
	str x12, [x9, #R_USER_TP]
	ldr x13, [x9, #R_HOST_TP]
	msr tpidr_el0, x13
	stp x29, x30, [sp, #-32]!
	mov x29, sp
	str x9, [sp, #16]
	mov x3, x9
	bl um_a64_user_signal
	ldr x9, [sp, #16]
	ldp x29, x30, [sp], #32
	cbz w0, 2f
	ldr x13, [x9, #R_USER_TP]       /* back to the same user code */
	msr tpidr_el0, x13
2:	ret
1:	adrp x10, um_a64_prev
	add x10, x10, :lo12:um_a64_prev
	ldr x16, [x10, w0, uxtw #3]
	br x16
	.size um_a64_sig, . - um_a64_sig
	.section .note.GNU-stack,"",%progbits
