/*
 * Flat Darwin x86_64-ABI test program for the SKAS engine (loaded at TEXT_VA by skas_test).
 * Darwin syscalls: rax = class<<24 | n, args rdi rsi rdx r10 r8 r9, error = CF.
 * Fake "test" syscalls (class 2, 0x500+) are implemented by the driver.
 * On entry: r15 = stub exit gadget VA, r14 = DATA_VA.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define SYS_exit      0x2000001
#define SYS_write     0x2000004
#define T_REPORT      0x2000500
#define T_UNMAP       0x2000501
#define T_PROTECT     0x2000502
#define T_TCREATE     0x2000503
#define T_TEXIT       0x2000504
#define T_NOP         0x2000505
#define T_SPIN        0x2000506
#define T_BENCH_BEGIN 0x2000507
#define T_BENCH_END   0x2000508
#define T_MAPS        0x2000509

#define HEAP_VA     0x300000000
#define BENCHW_VA   0x400000000
#define BENCHR_VA   0x500000000
#define STACK2_TOP  0x700000100000
#define COMMPAGE    0x7fffffe00000
#define NBENCH_SYS  20000
#define NBENCH_PF   2000
#define NCOUNT      100000

.macro DSYS n
	mov	$\n, %eax
	syscall
.endm
/* REPORT id, value-in-rsi */
.macro REPORT id
	mov	$\id, %edi
	DSYS	T_REPORT
.endm

	.text
	.globl _start
_start:
	/* 1: write(1, msg, len) */
	mov	$1, %edi
	lea	msg(%rip), %rsi
	mov	$msg_end - msg, %edx
	DSYS	SYS_write
	mov	%rax, %rsi
	REPORT	1

	/* 2,3: Darwin TSD via %gs (gs_base set by the driver) */
	mov	%gs:0, %rsi
	REPORT	2
	mov	%gs:8, %rsi
	REPORT	3

	/* 4,5: unknown syscall -> CF=1, rax = ENOSYS(78) */
	DSYS	0x2000999
	setc	%sil
	movzbl	%sil, %esi
	mov	%rax, %rbx
	REPORT	4
	mov	%rbx, %rsi
	REPORT	5
	/* 6: Mach trap class (mach_reply_port = 26) */
	DSYS	0x100001a
	mov	%rax, %rsi
	REPORT	6

	/* 7: demand faults: write to unmapped page, then read the next one */
	mov	$HEAP_VA, %rbx
	mov	$0x1234567890abcdef, %rax
	movq	%rax, %xmm1			/* must survive the fault round trips */
	movq	$0x1122, (%rbx)			/* FAULT W not-present */
	mov	0x1000(%rbx), %rax		/* FAULT R not-present */
	mov	(%rbx), %rsi
	REPORT	7
	/* 8: as_protect(HEAP, R) then write -> FAULT W present */
	mov	%rbx, %rdi
	mov	$1, %esi
	DSYS	T_PROTECT
	movq	$0x55, 8(%rbx)
	mov	8(%rbx), %rsi
	REPORT	8
	/* 9: exec fault: put `ret` on a RW page and call it -> FAULT X present */
	movb	$0xc3, 0x2000(%rbx)
	lea	0x2000(%rbx), %rax
	call	*%rax
	mov	$1, %esi
	REPORT	9
	/* 10: as_unmap(HEAP) then read -> FAULT R not-present, fresh zero page */
	mov	%rbx, %rdi
	DSYS	T_UNMAP
	mov	(%rbx), %rsi
	REPORT	10
	/* 22: xmm1 survived (precise mode runs a signal handler in between) */
	movq	%xmm1, %rsi
	REPORT	22

	/* 11: raw Linux getpid via `syscall` (rax=39): must come to the driver */
	mov	$39, %eax
	syscall
	mov	%rax, %rsi
	REPORT	11
	/* 12: raw Linux exit_group(42): if it reached Linux, the stub would die here */
	mov	$231, %eax
	mov	$42, %edi
	syscall
	mov	%rax, %rsi
	REPORT	12
	/* 13: int $0x80 with eax=1 (ia32 exit) */
	mov	$1, %eax
	mov	$43, %ebx
	int	$0x80
	mov	%rax, %rsi
	REPORT	13
	/* 14: int $0x81 (Darwin Mach legacy gate) */
	int	$0x81
	mov	%rax, %rsi
	REPORT	14
	/* 15: vsyscall page gettimeofday(NULL,NULL): emulated by Linux, bypasses ptrace -> seccomp SIGSYS */
	mov	$0xffffffffff600000, %rax
	xor	%edi, %edi
	xor	%esi, %esi
	call	*%rax
	mov	%rax, %rsi
	REPORT	15
	/* 16: jump into the stub's exit gadget: stays a trapped syscall */
	call	*%r15
	mov	%rax, %rsi
	REPORT	16
	/* 17: commpage readable at Darwin's address */
	mov	$COMMPAGE, %rax
	mov	(%rax), %rsi
	REPORT	17
	/* 21: xmm0 preserved across a syscall */
	mov	$0x0badc0de, %eax
	movq	%rax, %xmm0
	DSYS	T_NOP
	movq	%xmm0, %rsi
	REPORT	21

	/* 18: second Darwin thread; both increment a shared counter */
	lea	thread2(%rip), %rdi
	mov	$0x77, %esi
	mov	$STACK2_TOP, %rdx
	DSYS	T_TCREATE
	mov	$NCOUNT, %ecx
1:	lock incq (%r14)
	dec	%ecx
	jnz	1b
2:	cmpq	$2*NCOUNT, (%r14)
	je	3f
	DSYS	T_NOP
	jmp	2b
3:	mov	(%r14), %rsi
	REPORT	18

	/* 19: spin until preempted via uthread_kick (driver sets r9 on INTERRUPT) */
	mov	$1, %edi
	DSYS	T_SPIN
	xor	%r9d, %r9d
	xor	%ecx, %ecx
4:	inc	%rcx
	test	%r9, %r9
	jz	4b
	mov	%rcx, %rsi
	REPORT	19
	/* 20: same with um_skas_kick_cpu */
	mov	$2, %edi
	DSYS	T_SPIN
	xor	%r9d, %r9d
	xor	%ecx, %ecx
5:	inc	%rcx
	test	%r9, %r9
	jz	5b
	mov	%rcx, %rsi
	REPORT	20

	DSYS	T_MAPS

	/* benchmarks */
	mov	$1, %edi
	DSYS	T_BENCH_BEGIN
	mov	$NBENCH_SYS, %ebx
6:	DSYS	T_NOP
	dec	%ebx
	jnz	6b
	mov	$1, %edi
	mov	$NBENCH_SYS, %esi
	DSYS	T_BENCH_END

	mov	$2, %edi
	DSYS	T_BENCH_BEGIN
	mov	$BENCHW_VA, %rbx
	mov	$NBENCH_PF, %r12d
7:	movq	$1, (%rbx)
	add	$0x1000, %rbx
	dec	%r12d
	jnz	7b
	mov	$2, %edi
	mov	$NBENCH_PF, %esi
	DSYS	T_BENCH_END

	mov	$3, %edi
	DSYS	T_BENCH_BEGIN
	mov	$BENCHR_VA, %rbx
	mov	$NBENCH_PF, %r12d
8:	mov	(%rbx), %rax
	add	$0x1000, %rbx
	dec	%r12d
	jnz	8b
	mov	$3, %edi
	mov	$NBENCH_PF, %esi
	DSYS	T_BENCH_END

	xor	%edi, %edi
	DSYS	SYS_exit
	ud2

thread2:
	mov	%rdi, %rsi
	REPORT	30
	mov	%gs:0, %rsi
	REPORT	31
	mov	$NCOUNT, %ecx
1:	lock incq (%r14)
	dec	%ecx
	jnz	1b
	DSYS	T_TEXIT
	ud2

msg:	.ascii	"hello from Darwin x86_64 user code\n"
msg_end:
	.section .note.GNU-stack,"",@progbits
