/*
 * icallcode_tramp.S: register set-up for icallcode.c. Each trampoline saves the callee-saved registers, loads the
 * registers the copied timed loop expects, calls the loop at ENTRY (the copied "mov $20000000, cnt; xor j, j" prologue,
 * then the loop, then an appended ret) and returns the loop's sum.
 *   uint64_t icc_run_darwin(fn_t *seq, size_t n, void *entry): darwin build: seq r14, n rbx, sum r13 (j r15, cnt r12)
 *   uint64_t icc_run_linux(fn_t *seq, size_t n, void *entry):  Linux build:  seq rbp, n rbx, sum r12 (j r13, cnt r15)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.globl	icc_run_darwin
	.type	icc_run_darwin, @function
	.p2align 4
icc_run_darwin:
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	subq	$8, %rsp
	movq	%rdi, %r14
	movq	%rsi, %rbx
	xorl	%r13d, %r13d
	callq	*%rdx
	movq	%r13, %rax
	addq	$8, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	retq
	.size	icc_run_darwin, .-icc_run_darwin

	.globl	icc_run_linux
	.type	icc_run_linux, @function
	.p2align 4
icc_run_linux:
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	subq	$8, %rsp
	movq	%rdi, %rbp
	movq	%rsi, %rbx
	xorl	%r12d, %r12d
	callq	*%rdx
	movq	%r12, %rax
	addq	$8, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	retq
	.size	icc_run_linux, .-icc_run_linux

	.section .note.GNU-stack,"",@progbits
