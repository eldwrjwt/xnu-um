/*
 * Guest ("Darwin") code for iso_test: hostile task behaviour against the SKAS engine. Loaded at TEXT_VA; each entry
 * sits at a fixed offset (see iso_test.c). The host sets all registers.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.code64
	.globl iso_blob
iso_blob:
/* 0x000: raw Linux exit_group(42) */
	mov	$231, %eax
	mov	$42, %edi
	syscall
	ud2

/* 0x080: write the (offset, value) table at rsi into [rdi + offset] until offset == -1, then post a ring event
   (lock incl RS_EV at rdi) without any signal, then spin */
	.org	0x080
1:	mov	(%rsi), %rax
	cmp	$-1, %rax
	je	2f
	mov	8(%rsi), %rcx
	mov	%rcx, (%rdi,%rax)
	add	$16, %rsi
	jmp	1b
2:	lock incl (%rdi)
3:	pause
	jmp	3b

/* 0x100: spin */
	.org	0x100
1:	pause
	jmp	1b

/* 0x140: raw getpid; store rax at (rbx); spin */
	.org	0x140
	mov	$39, %eax
	syscall
	mov	%rax, (%rbx)
1:	pause
	jmp	1b

/* 0x180: 32-bit code (entered through a forged sigframe with cs = __USER32_CS): int $0x80, then spin */
	.org	0x180
	.code32
	int	$0x80
1:	jmp	1b
	.code64

/* 0x1c0: syscall loop: rax = 39, syscall, r12++ */
	.org	0x1c0
1:	mov	$39, %eax
	syscall
	inc	%r12
	jmp	1b

/* 0x200: scribbler: xorshift64 in rax; store rax at rdi + (rax & rsi), forever */
	.org	0x200
1:	mov	%rax, %rcx
	shl	$13, %rcx
	xor	%rcx, %rax
	mov	%rax, %rcx
	shr	$7, %rcx
	xor	%rcx, %rax
	mov	%rax, %rcx
	shl	$17, %rcx
	xor	%rcx, %rax
	mov	%rax, %rcx
	and	%rsi, %rcx
	mov	%rax, (%rdi,%rcx)
	jmp	1b

/* 0x280: filler: store rax at rdi, rdi+8, rdi+16, rdi+24, forever */
	.org	0x280
1:	mov	%rax, (%rdi)
	mov	%rax, 8(%rdi)
	mov	%rax, 16(%rdi)
	mov	%rax, 24(%rdi)
	jmp	1b
	.org	0x300
