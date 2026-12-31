/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * int a64r_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
 * One host system call with up to 8 arguments. Returns the carry flag (Darwin's error mark), or 2 when a signal was
 * pending and the call was not made. The signal handler sends a thread found between a64r_begin and a64r_sys to
 * a64r_skip, so a signal can not slip in between the check and a call that then blocks. */
#ifdef __APPLE__
#define S(n) _##n
#else
#define S(n) n
#endif
	.text
	.p2align 4
	.globl S(a64r_call), S(a64r_begin), S(a64r_sys), S(a64r_skip)
S(a64r_call):
	pushq %rbp
	movq %rsp, %rbp
	pushq %rbx
	pushq %r12
	movq %rdi, %rax
	movq %rsi, %rbx
	movq %rdx, %r12
	movq %rcx, %r11
	pushq 56(%rbx)
	pushq 48(%rbx)
	pushq $0
	movq (%rbx), %rdi
	movq 8(%rbx), %rsi
	movq 16(%rbx), %rdx
	movq 24(%rbx), %r10
	movq 32(%rbx), %r8
	movq 40(%rbx), %r9
S(a64r_begin):
	cmpl $0, (%r11)
	jne S(a64r_skip)
S(a64r_sys):
	syscall
	setc %cl
	movq %rax, (%r12)
	movq %rdx, 8(%r12)
	movzbl %cl, %eax
1:	leaq -16(%rbp), %rsp
	popq %r12
	popq %rbx
	popq %rbp
	ret
S(a64r_skip):
	movl $2, %eax
	jmp 1b
#ifndef __APPLE__
	.section .note.GNU-stack,"",@progbits
#endif
