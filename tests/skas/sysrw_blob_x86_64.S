/* Guest code of sysrw_test. gs base = this thread's area (sysrw_test.c, struct area). SPDX-License-Identifier: BSD-2-Clause-Patent */
#define IN(i)  %gs:(0x000 + 8 * (i))
#define OUT(i) %gs:(0x100 + 8 * (i))
	.text
/* +0: register self-test loop: load every register from IN, call the site, store every register to OUT */
	jmp	probe
	.org 16
/* +16: benchmark loop: run user code for USER tsc cycles, then one timed call */
	jmp	bench
	.org 21
	jmp	fresh
	.org 26
	jmp	forge
	.org 32
probe:
	vmovdqu64 %gs:0x300, %zmm5
	vmovdqu64 %gs:0x300, %zmm21
	kmovq	%gs:0x300, %k3
1:	movq	$0x5a5a5a5a, -40(%rsp)		/* red zone canary, below the call's return address */
	pushq	IN(15)
	popfq
	mov	IN(0), %r8
	mov	IN(1), %r9
	mov	IN(2), %r10
	mov	IN(3), %r11
	mov	IN(4), %r12
	mov	IN(5), %r13
	mov	IN(6), %r14
	mov	IN(7), %r15
	mov	IN(8), %rdi
	mov	IN(9), %rsi
	mov	IN(10), %rbp
	mov	IN(11), %rbx
	mov	IN(12), %rdx
	mov	IN(13), %rcx
	mov	IN(14), %rax
	call	*%gs:0x208
	mov	%rax, OUT(14)
	mov	%rcx, OUT(13)
	pushfq
	popq	%rax
	mov	%rax, OUT(15)
	mov	%r8, OUT(0)
	mov	%r9, OUT(1)
	mov	%r10, OUT(2)
	mov	%r11, OUT(3)
	mov	%r12, OUT(4)
	mov	%r13, OUT(5)
	mov	%r14, OUT(6)
	mov	%r15, OUT(7)
	mov	%rdi, OUT(8)
	mov	%rsi, OUT(9)
	mov	%rbp, OUT(10)
	mov	%rbx, OUT(11)
	mov	%rdx, OUT(12)
	mov	%rsp, OUT(16)
	mov	-40(%rsp), %rax
	mov	%rax, OUT(17)
	vmovdqu64 %zmm5, %gs:0x340
	vmovdqu64 %zmm21, %gs:0x380
	kmovq	%k3, %gs:0x3c0
	incq	%gs:0x210
	cld
2:	cmpq	$0, %gs:0x218			/* HANG: only a kick gets us out (the host clears it on INTERRUPT) */
	je	1b
	pause
	jmp	2b

bench:	mov	%gs:0x220, %rbx			/* USER, tsc cycles */
	test	%rbx, %rbx
	jz	4f
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	add	%rax, %rbx
3:	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	cmp	%rbx, %rax
	jb	3b
4:	rdtsc
	shl	$32, %rdx
	lea	(%rax,%rdx), %rbp
	mov	$1, %edi
	call	*%gs:0x208
	rdtsc
	shl	$32, %rdx
	or	%rdx, %rax
	sub	%rbp, %rax
	mov	%rax, %gs:0x228			/* latency of the last call */
	jmp	bench

/* +21: a new thread's first call: the vector state it was born with goes to memory first */
fresh:	vmovdqu64 %zmm5, %gs:0x340
	vmovdqu64 %zmm21, %gs:0x380
	kmovq	%k3, %gs:0x3c0
	call	*%gs:0x208
	ud2
/* +26: jump into the stub's own code with chosen registers: IN(20) fs base (0 = leave), IN(21) target */
forge:	mov	IN(20), %rax
	test	%rax, %rax
	jz	1f
	wrfsbase %rax
1:	mov	IN(13), %rcx
	mov	IN(11), %rbx
	mov	IN(3), %r11
	mov	IN(4), %r12
	jmp	*%gs:0x0a8
