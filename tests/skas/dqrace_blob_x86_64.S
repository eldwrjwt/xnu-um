/*
 * Guest ("Darwin") code for dqrace_test, loaded at TEXT_VA. No syscalls: the thread really is in user mode.
 * rdi = the victim page, r8 = this thread's report area (words 0, 1, 2).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.code64
	.globl dqrace_blob
dqrace_blob:
/* 0x000 reader: copy the victim's first word to (r8), count in 8(r8), forever */
1:	mov	(%rdi), %rax
	mov	%rax, (%r8)
	incq	8(%r8)
	jmp	1b

/* 0x040 writer: store the word at 16(r8) into the victim's first word, count in 8(r8), forever */
	.org	0x040
1:	mov	16(%r8), %rax
	mov	%rax, (%rdi)
	incq	8(%r8)
	jmp	1b
	.org	0x080
