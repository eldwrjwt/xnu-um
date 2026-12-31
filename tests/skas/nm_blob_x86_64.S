/*
 * N:M ring test blob (Darwin x86_64 ABI). Each uthread keeps its own canaries, derived from its seed (rdi on entry):
 * ymm0-13 (both 128-bit lanes: the legacy XSAVE area and the AVX area), MXCSR rounding bits and r12 (GPR).
 * Loop: syscall T_NOP with rdi = mismatches so far, then verify everything. A uthread that resumes with another
 * uthread's FP image (or a stale one) counts mismatches; the driver fails the test on the first nonzero rdi.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define T_NOP 0x2000505

	.text
	.globl _start
_start:
	mov	%rdi, %r12		/* seed */
	xor	%r15d, %r15d		/* mismatches */
	mov	%r12d, %eax		/* MXCSR: all exceptions masked, rounding mode = seed & 3 */
	and	$3, %eax
	shl	$13, %eax
	or	$0x1f80, %eax
	mov	%eax, %r13d
	sub	$16, %rsp
	mov	%eax, (%rsp)
	ldmxcsr	(%rsp)
	.irp k,0,1,2,3,4,5,6,7,8,9,10,11,12,13
	lea	\k(%r12), %rax
	vmovq	%rax, %xmm14
	not	%rax
	vmovq	%rax, %xmm15
	vpunpcklqdq %xmm15, %xmm14, %xmm\k	/* low lane: seed+k, ~(seed+k) */
	vinserti128 $1, %xmm\k, %ymm\k, %ymm\k	/* high lane: the same */
	.endr

loop:
	mov	%r15, %rdi
	mov	$T_NOP, %eax
	syscall
	stmxcsr	(%rsp)
	mov	(%rsp), %eax
	cmp	%eax, %r13d
	setne	%dl
	movzbl	%dl, %edx
	add	%rdx, %r15
	.irp k,0,1,2,3,4,5,6,7,8,9,10,11,12,13
	lea	\k(%r12), %rcx
	vmovq	%xmm\k, %rax
	cmp	%rcx, %rax
	setne	%dl
	movzbl	%dl, %edx
	add	%rdx, %r15
	not	%rcx
	vpextrq	$1, %xmm\k, %rax
	cmp	%rcx, %rax
	setne	%dl
	movzbl	%dl, %edx
	add	%rdx, %r15
	not	%rcx
	vextracti128 $1, %ymm\k, %xmm14
	vmovq	%xmm14, %rax
	cmp	%rcx, %rax
	setne	%dl
	movzbl	%dl, %edx
	add	%rdx, %r15
	.endr
	jmp	loop
