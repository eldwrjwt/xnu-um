/*
 * xnu-um x86_64 hostops thunks (see runtime/hstack.c). Thunk i: r11 = i, jump to the common part, which
 * switches to this thread's host stack unless already on it (um_hst_depth != 0) or there is none.
 * Host-stack frame (top = um_hst_top): top-8 kernel rsp, top-16 return address, top-24 saved rbp (rbp
 * points here, so frame-pointer backtraces continue into the kernel frames), top-48 = rsp at the call
 * with the caller's first stack argument copied to (%rsp) (hfs_create has 7 arguments).
 * Clobbers only rax/r10/r11/rcx (caller-saved, not argument registers except rcx after the call).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.p2align 4
	.globl um_hst_thunk0
	.type um_hst_thunk0, @function
um_hst_thunk0:
	.set i, 0
	.rept 128
	.p2align 4
	movl $i, %r11d
	jmp um_hst_common
	.set i, i + 1
	.endr
	.size um_hst_thunk0, . - um_hst_thunk0

	.p2align 4
	.type um_hst_common, @function
um_hst_common:
	leaq um_hst_real(%rip), %rax
	movq (%rax,%r11,8), %r11
	movq um_hst_depth@GOTTPOFF(%rip), %rax
	cmpl $0, %fs:(%rax)
	jne 1f
	movq um_hst_top@GOTTPOFF(%rip), %r10
	movq %fs:(%r10), %r10
	testq %r10, %r10
	jz 1f
	incl %fs:(%rax)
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
	movq um_hst_depth@GOTTPOFF(%rip), %rcx
	decl %fs:(%rcx)
	ret
1:	jmp *%r11
	.size um_hst_common, . - um_hst_common
	.section .note.GNU-stack,"",@progbits
