/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Guest memory accesses that may be refused. Each function is a leaf that changes no stack and no saved register before
 * its access, so the fault handler can send it to its end with "refused". Return: 0 done, 1 refused; the compare and
 * exchange functions return 0 stored, 2 value differs (current value written back), 1 refused.
 * All: rdi = guest address, rsi = value pointer, rdx = pointer to the new value (exchange only). */
#ifdef __APPLE__
#define S(n) _##n
#else
#define S(n) n
#endif
	.text
	.globl S(a64g_begin), S(a64g_end), S(a64g_fail), S(a64g_begin16), S(a64g_end16), S(a64g_fail16)
	.p2align 4
S(a64g_begin):

	.globl S(a64g_ld1)
S(a64g_ld1):
	movb (%rdi), %cl
	movb %cl, (%rsi)
	xorl %eax, %eax
	ret
	.globl S(a64g_ld2)
S(a64g_ld2):
	movw (%rdi), %cx
	movw %cx, (%rsi)
	xorl %eax, %eax
	ret
	.globl S(a64g_ld4)
S(a64g_ld4):
	movl (%rdi), %ecx
	movl %ecx, (%rsi)
	xorl %eax, %eax
	ret
	.globl S(a64g_ld8)
S(a64g_ld8):
	movq (%rdi), %rcx
	movq %rcx, (%rsi)
	xorl %eax, %eax
	ret
	.globl S(a64g_ld16)
S(a64g_ld16):
	testb $15, %dil
	jne 1f
	movaps (%rdi), %xmm0		/* one access: atomic on processors with AVX */
	movups %xmm0, (%rsi)
	xorl %eax, %eax
	ret
1:	movups (%rdi), %xmm0
	movups %xmm0, (%rsi)
	xorl %eax, %eax
	ret

	.globl S(a64g_st1)
S(a64g_st1):
	movb (%rsi), %cl
	movb %cl, (%rdi)
	xorl %eax, %eax
	ret
	.globl S(a64g_st2)
S(a64g_st2):
	movw (%rsi), %cx
	movw %cx, (%rdi)
	xorl %eax, %eax
	ret
	.globl S(a64g_st4)
S(a64g_st4):
	movl (%rsi), %ecx
	movl %ecx, (%rdi)
	xorl %eax, %eax
	ret
	.globl S(a64g_st8)
S(a64g_st8):
	movq (%rsi), %rcx
	movq %rcx, (%rdi)
	xorl %eax, %eax
	ret
	.globl S(a64g_st16)
S(a64g_st16):
	movups (%rsi), %xmm0
	testb $15, %dil
	jne 1f
	movaps %xmm0, (%rdi)
	xorl %eax, %eax
	ret
1:	movups %xmm0, (%rdi)
	xorl %eax, %eax
	ret

	.globl S(a64g_cas1)
S(a64g_cas1):
	movb (%rsi), %al
	movb (%rdx), %cl
	lock cmpxchgb %cl, (%rdi)
	jne 1f
	xorl %eax, %eax
	ret
1:	movb %al, (%rsi)
	movl $2, %eax
	ret
	.globl S(a64g_cas2)
S(a64g_cas2):
	movw (%rsi), %ax
	movw (%rdx), %cx
	lock cmpxchgw %cx, (%rdi)
	jne 1f
	xorl %eax, %eax
	ret
1:	movw %ax, (%rsi)
	movl $2, %eax
	ret
	.globl S(a64g_cas4)
S(a64g_cas4):
	movl (%rsi), %eax
	movl (%rdx), %ecx
	lock cmpxchgl %ecx, (%rdi)
	jne 1f
	xorl %eax, %eax
	ret
1:	movl %eax, (%rsi)
	movl $2, %eax
	ret
	.globl S(a64g_cas8)
S(a64g_cas8):
	movq (%rsi), %rax
	movq (%rdx), %rcx
	lock cmpxchgq %rcx, (%rdi)
	jne 1f
	xorl %eax, %eax
	ret
1:	movq %rax, (%rsi)
	movl $2, %eax
	ret
S(a64g_fail):
	movl $1, %eax
	ret
S(a64g_end):

	/* 16 bytes: rbx is needed, kept in r8 */
	.p2align 4
	.globl S(a64g_cas16)
S(a64g_cas16):
	movq %rbx, %r8
	movq (%rdx), %rbx
	movq 8(%rdx), %rcx
	movq (%rsi), %rax
	movq 8(%rsi), %rdx
S(a64g_begin16):
	lock cmpxchg16b (%rdi)
S(a64g_end16):
	movq %r8, %rbx
	jne 1f
	xorl %eax, %eax
	ret
1:	movq %rax, (%rsi)
	movq %rdx, 8(%rsi)
	movl $2, %eax
	ret
S(a64g_fail16):
	movq %r8, %rbx
	movl $1, %eax
	ret
#ifndef __APPLE__
	.section .note.GNU-stack,"",@progbits
#endif
