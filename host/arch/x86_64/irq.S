/*
 * xnu-um x86_64 IRQ trampoline. Entered (via a rewritten signal context) on the interrupted kernel
 * thread's stack as if "call um_irq_tramp" had been executed 128 bytes below the interrupted rsp.
 * Saves every GPR, rflags and the full XSAVE state (or FXSAVE), calls um_irq_dispatch(), restores
 * everything and returns with "ret $128" so rsp/rip are exactly the interrupted values.
 * Preemption (um_irq_dispatch returned 1): the interrupted rip is stored at interrupted_rsp - 8 and
 * the return slot is replaced by um_preempt_fn; "ret $120" then enters fn with rsp = interrupted
 * rsp - 8, i.e. exactly as if the interrupted instruction had been "call fn". (This writes the top
 * quad of the interrupted code's red zone: only kernel code built without a red zone, i.e. -mkernel,
 * may be preempted this way.)
 * Frame, relative to rbp after the pushes: 0..112 r15..rax, 120 rflags, 128 return slot,
 * 264 = interrupted rsp.
 * um_kfault_tramp uses the same save/restore around um_kfault_dispatch(addr, access, pc, frame); its three
 * arguments sit above the return slot (136/144/152 relative to rbp) and it returns with "ret $152". The frame
 * (rbp) is the register file: GPRs, rflags and rip written there are what POP_GPRS / ret restore.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.macro SAVE_ALL
	pushfq
	pushq %rax
	pushq %rcx
	pushq %rdx
	pushq %rbx
	pushq %rbp
	pushq %rsi
	pushq %rdi
	pushq %r8
	pushq %r9
	pushq %r10
	pushq %r11
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	movq %rsp, %rbp
	subq um_xsave_size(%rip), %rsp
	andq $-64, %rsp
	cmpl $0, um_use_xsave(%rip)
	je 101f
	xorl %eax, %eax
	movq %rax, 512(%rsp)
	movq %rax, 520(%rsp)
	movq %rax, 528(%rsp)
	movq %rax, 536(%rsp)
	movq %rax, 544(%rsp)
	movq %rax, 552(%rsp)
	movq %rax, 560(%rsp)
	movq %rax, 568(%rsp)
	movl um_xsave_mask_lo(%rip), %eax
	movl um_xsave_mask_hi(%rip), %edx
	xsave64 (%rsp)
	jmp 102f
101:	fxsave64 (%rsp)
102:	cld
	.endm

	.macro RESTORE_FP
	cmpl $0, um_use_xsave(%rip)
	je 103f
	movl um_xsave_mask_lo(%rip), %eax
	movl um_xsave_mask_hi(%rip), %edx
	xrstor64 (%rsp)
	jmp 104f
103:	fxrstor64 (%rsp)
104:	movq %rbp, %rsp
	.endm

	.macro POP_GPRS
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %r11
	popq %r10
	popq %r9
	popq %r8
	popq %rdi
	popq %rsi
	popq %rbp
	popq %rbx
	popq %rdx
	popq %rcx
	popq %rax
	popfq
	.endm

	.text
	.globl um_irq_tramp
	.type um_irq_tramp, @function
um_irq_tramp:
	SAVE_ALL
	call um_irq_dispatch
	movl %eax, %ebx             /* preempt flag; rbx itself is restored from the frame */
	RESTORE_FP
	testl %ebx, %ebx
	jnz 5f
	POP_GPRS
	ret $128
5:	movq 128(%rbp), %rax        /* interrupted rip -> [interrupted rsp - 8] */
	movq %rax, 256(%rbp)
	movq um_preempt_fn(%rip), %rax
	movq %rax, 128(%rbp)
	POP_GPRS
	ret $120
	.size um_irq_tramp, .-um_irq_tramp

	.globl um_kfault_tramp
	.type um_kfault_tramp, @function
um_kfault_tramp:
	SAVE_ALL
	movq 136(%rbp), %rdi        /* addr */
	movl 144(%rbp), %esi        /* access */
	movq 152(%rbp), %rdx        /* faulting pc */
	movq %rbp, %rcx             /* SAVE_ALL frame (the register file) */
	call um_kfault_dispatch
	RESTORE_FP
	POP_GPRS
	ret $152
	.size um_kfault_tramp, .-um_kfault_tramp

	/* P-M9: um_ktrap_dispatch(trapno, frame); the frame is written back (rip may advance) */
	.globl um_ktrap_tramp
	.type um_ktrap_tramp, @function
um_ktrap_tramp:
	SAVE_ALL
	movl 136(%rbp), %edi        /* trapno */
	movq %rbp, %rsi             /* SAVE_ALL frame */
	call um_ktrap_dispatch
	RESTORE_FP
	POP_GPRS
	ret $152
	.size um_ktrap_tramp, .-um_ktrap_tramp
	.section .note.GNU-stack,"",@progbits
