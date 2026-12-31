/*
 * xnu-um arm64 IRQ trampoline. Entered with sp = saved frame (struct a64_frame, see arch.c) on the
 * interrupted kernel thread's stack; every register is already saved in the frame by the signal
 * handler. Calls um_irq_dispatch(), then raises UM_SIG_IRET with x19 = frame; that handler copies
 * the frame back into its signal context so sigreturn resumes the exact interrupted state.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.globl um_irq_tramp
	.type um_irq_tramp, %function
	.p2align 2
um_irq_tramp:
	hint #34            /* bti c */
	mov x19, sp
	mov x29, #0
	mov x30, #0
	bl um_irq_dispatch
	sub sp, sp, #32
	mov x0, sp
	bl um_a64_iret_args
	ldp x0, x1, [sp]
	ldr x2, [sp, #16]
	mov x8, #131        /* __NR_tgkill */
	svc #0
	brk #0x55           /* not reached */
	.size um_irq_tramp, .-um_irq_tramp

	/* entered like um_irq_tramp, with x0..x2 = (addr, access, pc) set by the signal handler; x3 = the frame
	   (the register file, copied back by UM_SIG_IRET) */
	.globl um_kfault_tramp
	.type um_kfault_tramp, %function
	.p2align 2
um_kfault_tramp:
	hint #34            /* bti c */
	mov x19, sp
	mov x3, x19
	mov x29, #0
	mov x30, #0
	bl um_kfault_dispatch
	sub sp, sp, #32
	mov x0, sp
	bl um_a64_iret_args
	ldp x0, x1, [sp]
	ldr x2, [sp, #16]
	mov x8, #131        /* __NR_tgkill */
	svc #0
	brk #0x56           /* not reached */
	.size um_kfault_tramp, .-um_kfault_tramp
	.section .note.GNU-stack,"",%progbits
