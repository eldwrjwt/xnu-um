/* fault_bench blob: rdi = base VA, rsi = pages. Pass 1 writes one byte per page (each page faults in through the
   host), pass 2 and pass 3 write again; TSC deltas of pass 2 and 3 are reported in rdi/rsi of a final syscall.
   Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
	.text
	.globl _start
_start:
	mov	%rdi, %rbx
	mov	%rsi, %r12
	xor	%ecx, %ecx
1:	mov	%rcx, %rax
	shl	$12, %rax
	movb	$1, (%rbx,%rax)
	inc	%rcx
	cmp	%r12, %rcx
	jb	1b
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, %r13
	xor	%ecx, %ecx
2:	mov	%rcx, %rax
	shl	$12, %rax
	movb	$2, (%rbx,%rax)
	inc	%rcx
	cmp	%r12, %rcx
	jb	2b
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, %r14
	xor	%ecx, %ecx
3:	mov	%rcx, %rax
	shl	$12, %rax
	movb	$3, (%rbx,%rax)
	inc	%rcx
	cmp	%r12, %rcx
	jb	3b
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, %rsi
	sub	%r14, %rsi
	mov	%r14, %rdi
	sub	%r13, %rdi
	mov	$0x2000014, %eax
	syscall
	ud2
	.section .note.GNU-stack,"",@progbits
