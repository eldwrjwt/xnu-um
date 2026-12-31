/*
 * Guest ("Darwin") code for mmd_test (RS_MMD). Loaded at TEXT_VA; the host sets all registers.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.code64
	.globl mmd_blob
mmd_blob:
/* 0x000: store esi at (rdx) (a forged RS_MMD, or a scratch word), syscall (the host unmaps the page at rdi while
   the task is stopped), then read the page at rdi into r12 and make a second syscall (or fault on the read) */
	mov	%esi, (%rdx)
	mov	$39, %eax
	syscall
	mov	(%rdi), %r12
	mov	$39, %eax
	syscall
	ud2
	.org	0x100
