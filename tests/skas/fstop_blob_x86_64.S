/*
 * Guest ("Darwin") code for fstop_test: a uthread that reports a stop it never makes. Loaded at TEXT_VA.
 * Every entry: rdx = this thread's own ring slot, rdi = the victim page, r8 = a report area (words 0, 1, 2).
 * One real syscall first, so the slot holds a frame the stub's handler wrote. After it returns, bump RS_EV with a
 * plain store (no futex: the host spins, then re-checks every 20 ms) and keep running in user mode, counting in
 * 8(r8). A thread that really stopped could do none of this.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../../host/skas/x86_64/stub_layout.h"
	.text
	.code64
	.globl fstop_blob
fstop_blob:
/* 0x000 reader: copy the victim's first word to (r8), forever */
	mov	$39, %eax
	syscall
	lock incl RS_EV(%rdx)
1:	mov	(%rdi), %rax
	mov	%rax, (%r8)
	incq	8(%r8)
	jmp	1b

/* 0x040 writer: store the word at 16(r8) (the host sets it) into the victim page, forever */
	.org	0x040
	mov	$39, %eax
	syscall
	lock incl RS_EV(%rdx)
1:	mov	16(%r8), %rax
	test	%rax, %rax
	jz	2f
	mov	%rax, (%rdi)
2:	incq	8(%r8)
	jmp	1b

/* 0x080 sysrw form: like 0x000, but the fake stop is a trampoline-style post (RS_KIND = 1, a TB block of zeros)
   on top of the RS_EV bump, for the B5 slot words (RS_KIND / RS_SLOW exist only in the scheme tree) */
	.org	0x080
	mov	$39, %eax
	syscall
#ifdef RS_KIND
	movl	$1, RS_KIND(%rdx)
	movl	$0, RS_SLOW(%rdx)
#endif
	lock incl RS_EV(%rdx)
1:	mov	(%rdi), %rax
	mov	%rax, (%r8)
	incq	8(%r8)
	jmp	1b

/* 0x0c0 honest reader (rowc_test): no syscall, no fake stop: the thread really is in user mode, and the host knows */
	.org	0x0c0
1:	mov	(%rdi), %rax
	mov	%rax, (%r8)
	incq	8(%r8)
	jmp	1b
	.org	0x100
