/*
 * B5: the common body of the syscall-site trampolines, #included at the end of stub.S (same code page, so its
 * addresses are the stub's). It posts through the signal handler's own code (sysrw_post .. sysrw_cont), so the seccomp
 * filter sees the same futex instructions as before. No stack, no FP or vector register, no user memory touched.
 *
 * A patched site has its 5-byte `mov $nr,%eax` replaced by `jmp rel32` to its 32-byte trampoline:
 *     mov %rcx,%r10 (Unix form; the Mach form ran it already: nop) ; lea rec(%rip),%rcx ; jmp *body(%rip) ; rec: .quad VA of the site's syscall insn, number
 * The site's `mov %rcx,%r10` and `syscall` stay in place: a thread that is already past the first instruction, or a
 * restart that moves the PC back to the syscall, takes the ordinary trap.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define UC_RBX 128
	.balign 64
	.globl um_sysrw_entry
um_sysrw_entry:
	lahf					/* flags -> ah, OF -> al; rax is free (the number is in rec) */
	seto	%al
	rdfsbase %r11				/* r11 is free too: syscall clobbers it */
	sub	sysrw_ring(%rip), %r11
	test	$(RING_SLOT_SIZE - 1), %r11d
	jnz	sysrw_miss
	cmp	$(RING_NSLOTS * RING_SLOT_SIZE), %r11
	jae	sysrw_miss
	add	sysrw_ring(%rip), %r11
	mov	%rax, TB_FL(%r11)
	mov	%rcx, TB_REC(%r11)
	mov	%rdi, TB_RDI(%r11)
	mov	%rsi, TB_RSI(%r11)
	mov	%rdx, TB_RDX(%r11)
	mov	%r10, TB_R10(%r11)
	mov	%r8, TB_R8(%r11)
	mov	%r9, TB_R9(%r11)
	mov	%rsp, TB_RSP(%r11)
	mov	%rbx, TB_RBX(%r11)
	mov	%rbp, TB_RBP(%r11)
	mov	%r12, TB_R12(%r11)
	mov	%r13, TB_R13(%r11)
	mov	%r14, TB_R14(%r11)
	mov	%r15, TB_R15(%r11)
	rdgsbase %rax
	mov	%rax, RS_GSB(%r11)
	mov	%r11, %rbx
	movl	$1, RS_KIND(%rbx)
	jmp	sysrw_post
sysrw_miss:					/* fs base is not a slot: take the site's own syscall instruction */
	mov	(%rcx), %r11
	add	$0x7f, %al
	sahf
	mov	8(%rcx), %eax
	mov	%r10, %rcx
	jmp	*%r11
sysrw_done:					/* the host has answered: every TB_ word holds the thread's next state */
	cmpl	$0, RS_SLOW(%rbx)
	je	1f
	cmpl	$2, RS_SLOW(%rbx)
	jne	um_sysrw_slow
	mov	RS_XMASK(%rbx), %eax
	mov	RS_XMASK+4(%rbx), %edx
	xsave64	RS_ALT(%rbx)
	movl	$3, RS_SLOW(%rbx)
	jmp	sysrw_post			/* parked again, nothing else changed */
	.globl um_sysrw_slow
um_sysrw_slow:
	ud2					/* the host wants a signal frame (kick, new state, FP) */
1:	cmpl	$0, RS_FULL(%rbx)
	je	2f
	testl	$2, RS_FULL(%rbx)
	jz	1f
	mov	RS_XMASK(%rbx), %eax
	mov	RS_XMASK+4(%rbx), %edx
	xrstor64 RS_ALT(%rbx)
1:	mov	RS_GSB(%rbx), %rax
	wrgsbase %rax
	lea	RS_IRET(%rbx), %rsp
	push	$2				/* iretq faults with NT set, which user code may have left on */
	popfq
2:	cmpl	$0, RS_KPEND(%rbx)
sysrw_final:					/* from here on a kick is delivered at the next user instruction */
	jne	sysrw_kick
	cmpl	$0, RS_FULL(%rbx)
	jne	sysrw_full
	mov	TB_FL(%rbx), %rax
	add	$0x7f, %al
	sahf					/* no instruction below changes flags */
	mov	TB_RDI(%rbx), %rdi
	mov	TB_RSI(%rbx), %rsi
	mov	TB_RDX(%rbx), %rdx
	mov	TB_R10(%rbx), %r10
	mov	TB_R8(%rbx), %r8
	mov	TB_R9(%rbx), %r9
	mov	TB_R12(%rbx), %r12
	mov	TB_RAX(%rbx), %rax
	mov	TB_RET(%rbx), %rcx
	mov	%rbx, %r11
	mov	TB_RBX(%r11), %rbx
	mov	TB_R11(%r11), %r11
	jmp	*%rcx
sysrw_full:
	mov	TB_R8(%rbx), %r8
	mov	TB_R9(%rbx), %r9
	mov	TB_R10(%rbx), %r10
	mov	TB_R11(%rbx), %r11
	mov	TB_R12(%rbx), %r12
	mov	TB_R13(%rbx), %r13
	mov	TB_R14(%rbx), %r14
	mov	TB_R15(%rbx), %r15
	mov	TB_RDI(%rbx), %rdi
	mov	TB_RSI(%rbx), %rsi
	mov	TB_RBP(%rbx), %rbp
	mov	TB_RDX(%rbx), %rdx
	mov	TB_RAX(%rbx), %rax
	mov	TB_RCX(%rbx), %rcx
	mov	TB_RBX(%rbx), %rbx
	iretq
	.globl um_sysrw_kick
um_sysrw_kick:
sysrw_kick:
	ud2
	.globl um_sysrw_end
um_sysrw_end:

/* Signal handler side, only when the host turned the rewrite on (RS_SRW). rbx = slot, edi = signal, rdx = ucontext. */
sysrw_hook:
	cmp	$SYSRW_KICK_SIG, %edi		/* a kick may be held back only if this code is sure to post on, or wait at, this */
	jne	4f				/* thread's own slot. Otherwise (user fs base, a forged jump): an ordinary event */
	rdfsbase %rax
	cmp	%rbx, %rax
	jne	sysrw_hook_back
4:
	mov	UC_RIP(%rdx), %rax
	mov	RS_SRWLO(%rbx), %rcx		/* a site's own trampoline: nothing is posted yet */
	cmp	%rcx, %rax
	jb	1f
	cmp	RS_SRWHI(%rbx), %rax
	jae	1f
	cmp	$SYSRW_KICK_SIG, %edi
	jne	sysrw_hook_back
	ret					/* the event follows at once: XNU acts on it */
1:	lea	um_sysrw_entry(%rip), %rcx
	cmp	%rcx, %rax
	jb	3f
	lea	um_sysrw_end(%rip), %rcx
	cmp	%rcx, %rax
	jae	3f
	cmp	$4, %edi			/* SIGILL */
	je	2f
	cmp	$SYSRW_KICK_SIG, %edi
	jne	sysrw_hook_back
	lea	sysrw_done(%rip), %rcx		/* before the post (or on the miss path): as above */
	cmp	%rcx, %rax
	jb	sysrw_hook_ret
	lea	sysrw_final(%rip), %rcx
	cmp	%rcx, %rax
	jae	sysrw_rewrite
	cmp	%rbx, UC_RBX(%rdx)
	jne	sysrw_hook_back
	movl	$1, RS_KPEND(%rbx)
	ret
2:	lea	um_sysrw_kick(%rip), %rcx
	cmp	%rcx, %rax
	jne	sysrw_hook_back			/* um_sysrw_slow: the host expects this event */
	mov	$SYSRW_KICK_SIG, %edi
	jmp	sysrw_rewrite
3:	cmp	$SYSRW_KICK_SIG, %edi		/* the shared post / wait code runs with the kick open only for a trampoline */
	jne	sysrw_hook_back
	lea	sysrw_post(%rip), %rcx
	cmp	%rcx, %rax
	jb	sysrw_hook_back
	lea	sysrw_cont_end(%rip), %rcx
	cmp	%rcx, %rax
	jae	sysrw_hook_back
	cmp	%rbx, UC_RBX(%rdx)
	jne	sysrw_hook_back
	lea	sysrw_posted(%rip), %rcx
	cmp	%rcx, %rax
	jb	sysrw_hook_ret
	movl	$1, RS_KPEND(%rbx)
sysrw_hook_ret:
	ret
sysrw_rewrite:					/* answered: put the frame at the user's next instruction */
	movl	$0, RS_KPEND(%rbx)
	mov	TB_RDI(%rbx), %rax
	mov	%rax, 104(%rdx)
	mov	TB_RSI(%rbx), %rax
	mov	%rax, 112(%rdx)
	mov	TB_RDX(%rbx), %rax
	mov	%rax, 136(%rdx)
	mov	TB_R10(%rbx), %rax
	mov	%rax, 56(%rdx)
	mov	TB_R8(%rbx), %rax
	mov	%rax, 40(%rdx)
	mov	TB_R9(%rbx), %rax
	mov	%rax, 48(%rdx)
	mov	TB_R12(%rbx), %rax
	mov	%rax, 72(%rdx)
	mov	TB_R13(%rbx), %rax
	mov	%rax, 80(%rdx)
	mov	TB_R14(%rbx), %rax
	mov	%rax, 88(%rdx)
	mov	TB_R15(%rbx), %rax
	mov	%rax, 96(%rdx)
	mov	TB_RBP(%rbx), %rax
	mov	%rax, 120(%rdx)
	mov	TB_RSP(%rbx), %rax
	mov	%rax, 160(%rdx)
	mov	TB_RBX(%rbx), %rax
	mov	%rax, 128(%rdx)
	mov	TB_RAX(%rbx), %rax
	mov	%rax, 144(%rdx)
	mov	TB_R11(%rbx), %rax
	mov	%rax, 64(%rdx)
	mov	TB_EFL(%rbx), %rax
	mov	%rax, 176(%rdx)
	mov	TB_RCX(%rbx), %rax
	mov	%rax, 152(%rdx)
	mov	TB_RET(%rbx), %rax
	mov	%rax, UC_RIP(%rdx)
	jmp	sysrw_hook_back
	.balign 8
sysrw_ring:	.quad STUB_BASE + STUB_RING_OFF
