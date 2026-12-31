/*
 * FP-state regression blob (Darwin x86_64 ABI): canaries in zmm0-31 (covers xmm0-15, ymm and zmm
 * upper halves, zmm16-31), the x87 stack (3 x 80-bit), x87 control word and MXCSR. Each iteration
 * takes one trap, then verifies everything:
 *   i%4 == 0  zero-fill fault (store to a fresh unmapped page)
 *   i%4 == 1  protect fault (T_PROTECT page R via syscall, then store -> permission fault, "COW style")
 *   i%4 == 2  kick: T_KICK arms a host kicker, then spin until the driver sets r9 on INTERRUPT
 *   i%4 == 3  plain syscall (T_NOP)
 * On entry: rdi = iterations, r14 = DATA_VA (scratch, RW), r13 = HEAP_VA (demand region).
 * Reports: 1 = total mismatches, 10+k = mismatches after event kind k, 20 = iterations done.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define SYS_exit   0x2000001
#define T_REPORT   0x2000500
#define T_PROTECT  0x2000502
#define T_NOP      0x2000505
#define T_KICK     0x200050a

.macro DSYS n
	mov	$\n, %eax
	syscall
.endm

	.text
	.globl _start
_start:
	mov	%rdi, %r12		/* iterations */
	xor	%ebx, %ebx		/* i */
	xor	%r15d, %r15d		/* mismatches */
	mov	%r13, %rbp		/* next fresh page */
	call	load_all

loop:
	mov	%ebx, %eax
	and	$3, %eax
	cmp	$0, %eax
	je	ev_zero
	cmp	$1, %eax
	je	ev_prot
	cmp	$2, %eax
	je	ev_kick
	DSYS	T_NOP
	jmp	check
ev_zero:
	movq	$1, (%rbp)		/* not-present write fault, demand zero page */
	add	$0x1000, %rbp
	jmp	check
ev_prot:
	lea	0x1000(%r14), %rdi	/* DATA_VA + 0x1000: a page the driver keeps mapped */
	mov	$1, %esi		/* UM_PROT_READ */
	DSYS	T_PROTECT
	lea	0x1000(%r14), %rdi
	movq	%rbx, (%rdi)		/* permission write fault; driver re-protects RW */
	jmp	check
ev_kick:
	xor	%r9d, %r9d
	DSYS	T_KICK
1:	pause
	test	%r9, %r9
	jz	1b
check:
	call	verify
	test	%eax, %eax
	jz	2f
	inc	%r15
	mov	%ebx, %ecx
	and	$3, %ecx
	incq	0x100(%r14,%rcx,8)	/* per-kind counter */
	call	load_all
2:	inc	%rbx
	cmp	%r12, %rbx
	jb	loop

	mov	$1, %edi
	mov	%r15, %rsi
	DSYS	T_REPORT
	xor	%r8d, %r8d
3:	lea	10(%r8), %rdi
	mov	0x100(%r14,%r8,8), %rsi
	DSYS	T_REPORT
	inc	%r8
	cmp	$4, %r8
	jb	3b
	mov	$20, %edi
	mov	%rbx, %rsi
	DSYS	T_REPORT
	xor	%edi, %edi
	DSYS	SYS_exit
	ud2

/* load canaries */
load_all:
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	vmovdqu64 zmm_tab+64*\r(%rip), %zmm\r
	.endr
	fninit
	fldcw	fcw_canary(%rip)
	fldt	x87_tab+32(%rip)
	fldt	x87_tab+16(%rip)
	fldt	x87_tab+0(%rip)		/* st0 = tab[0] */
	ldmxcsr	mxcsr_canary(%rip)
	ret

/* eax = 0 if all canaries intact */
verify:
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	vpcmpeqq zmm_tab+64*\r(%rip), %zmm\r, %k1
	kortestb %k1, %k1
	jnc	bad
	.endr
	stmxcsr	0x800(%r14)
	mov	0x800(%r14), %eax
	cmp	mxcsr_canary(%rip), %eax
	jne	bad
	fnstcw	0x804(%r14)
	movzwl	0x804(%r14), %eax
	movzwl	fcw_canary(%rip), %ecx
	cmp	%ecx, %eax
	jne	bad
	fstpt	0x810(%r14)
	fstpt	0x820(%r14)
	fstpt	0x830(%r14)
	fldt	0x830(%r14)		/* put the stack back as it was */
	fldt	0x820(%r14)
	fldt	0x810(%r14)
	xor	%ecx, %ecx
	lea	x87_tab(%rip), %r10
4:	mov	0x810(%r14,%rcx), %rax
	cmp	(%r10,%rcx), %rax
	jne	bad
	movzwl	0x818(%r14,%rcx), %eax
	movzwl	8(%r10,%rcx), %edx
	cmp	%edx, %eax
	jne	bad
	add	$16, %rcx
	cmp	$48, %rcx
	jb	4b
	xor	%eax, %eax
	ret
bad:
	mov	$1, %eax
	ret

	.balign 64
zmm_tab:
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	.irp q, 0,1,2,3,4,5,6,7
	.quad 0xa5c30000f00d0000 + (\r << 8) + \q + (\q << 40)
	.endr
	.endr
	.balign 16
x87_tab:	/* 80-bit values, 16-byte slots: 1.5, -2.75, 1e10-ish */
	.quad 0xc000000000000000
	.word 0x3fff, 0, 0, 0
	.quad 0xb000000000000000
	.word 0xc000, 0, 0, 0
	.quad 0x9502f90000000000
	.word 0x4020, 0, 0, 0
mxcsr_canary:	.long 0x9fc0	/* FZ + DAZ set, masks on: differs from the 0x1f80 a signal handler gets */
fcw_canary:	.word 0x0c7f	/* round toward zero, 24-bit precision off: differs from fninit's 0x037f */
	.section .note.GNU-stack,"",@progbits
