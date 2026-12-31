/*
 * SKAS stress blob (Darwin x86_64 ABI). Every thread churns pages of its private region:
 *   S_MAP(p); write magic; verify; S_UNMAP(p); read p  -> must FAULT and read 0 (fresh page).
 *   A read that returns the magic without a fault means the host still mapped the page (stale mapping);
 *   other non-zero data means the page aliased someone else's memory.
 * Every 64 iterations a (non-child) thread forks; the child checks that a probe page its parent has
 * mapped is NOT present in the fresh address space, churns 16 iterations and exits; the parent waits.
 * Identity: r15 = thread id (child: | 0x8000), %gs:0 = parent id; the driver checks both and rsp on
 * every syscall.
 * On entry: rdi = thread id, rsi = iterations, r14 = private region (16 churn pages + counter page at
 * +0x10000). Counters (u64 at r14+0x10000): 0 stale, 8 foreign data, 16 stack, 24 probe leftover,
 * 32 own-page corruption, 40 TSD mismatch.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define S_MAP     0x2000600
#define S_UNMAP   0x2000601
#define S_CHECK   0x2000602
#define S_FORK    0x2000603
#define S_EXIT    0x2000604
#define S_WAIT    0x2000605
#define S_REPORT  0x2000606
#define S_YIELD   0x2000607
#define PROBE_VA  0x500000000
#define CNT       0x10000

.macro DSYS n
	mov	$\n, %eax
	syscall
.endm

	.text
	.globl _start
_start:
	mov	%rdi, %r15
	mov	%rsi, %r13
	xor	%ebx, %ebx
	xor	%r12d, %r12d		/* 0 = original thread, 1 = fork child */
loop:
	mov	%gs:0, %rax		/* TSD identity */
	mov	%r15, %r9
	and	$0x7fff, %r9
	cmp	%r9, %rax
	je	0f
	incq	CNT+40(%r14)
0:	lea	(%rbx,%rbx,4), %rax
	add	%r15, %rax
	and	$15, %eax
	shl	$12, %rax
	lea	(%r14,%rax), %rbp
	mov	%rbp, %rdi
	DSYS	S_MAP
	mov	%r15, %r8
	shl	$40, %r8
	mov	%rbx, %rax
	shl	$8, %rax
	or	%rax, %r8
	or	$0xa5, %r8
	mov	%r8, (%rbp)
	mov	%r8, 0x800(%rbp)
	push	%r8
	pause
	pop	%r9
	cmp	%r8, %r9
	je	0f
	incq	CNT+16(%r14)
0:	cmp	%r8, (%rbp)
	je	0f
	incq	CNT+32(%r14)
0:	mov	%rbp, %rdi
	DSYS	S_UNMAP
	mov	0x800(%rbp), %rax	/* must fault: fresh zero page */
	test	%rax, %rax
	jz	1f
	cmp	%r8, %rax
	jne	2f
	incq	CNT(%r14)		/* stale: our own old data, no fault */
	jmp	1f
2:	incq	CNT+8(%r14)		/* foreign data */
1:	mov	%rbp, %rdi
	DSYS	S_UNMAP
	mov	%r15, %rdi
	DSYS	S_CHECK
	test	$7, %bl
	jnz	3f
	DSYS	S_YIELD
3:	test	%r12, %r12
	jnz	4f
	mov	%ebx, %eax
	and	$63, %eax
	cmp	$63, %eax
	jne	4f
	DSYS	S_FORK
	test	%rax, %rax
	jz	child
5:	DSYS	S_WAIT
	test	%rax, %rax
	jz	4f
	DSYS	S_YIELD
	jmp	5b
4:	inc	%rbx
	cmp	%r13, %rbx
	jb	loop

	xor	%r8d, %r8d
6:	lea	1(%r8), %rdi
	mov	CNT(%r14,%r8,8), %rsi
	DSYS	S_REPORT
	inc	%r8
	cmp	$6, %r8
	jb	6b
	DSYS	S_EXIT
	ud2

child:
	or	$0x8000, %r15
	mov	$1, %r12d
	xor	%eax, %eax
	mov	%rax, CNT(%r14)
	mov	%rax, CNT+8(%r14)
	mov	%rax, CNT+16(%r14)
	mov	%rax, CNT+24(%r14)
	mov	%rax, CNT+32(%r14)
	mov	%rax, CNT+40(%r14)
	mov	$PROBE_VA, %rax
	mov	(%rax), %rax		/* parent has it mapped; a fresh AS must fault (driver maps zero) */
	test	%rax, %rax
	jz	7f
	incq	CNT+24(%r14)
7:	mov	%rbx, %r13
	add	$17, %r13
	inc	%rbx
	jmp	loop
	.section .note.GNU-stack,"",@progbits
