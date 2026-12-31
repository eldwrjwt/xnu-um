/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * inproc on arm64: host -> Darwin user code -> host inside one guest process. struct ipthr sits at the base of the thread's 64 KiB
 * aligned alternate signal stack: 0 host thread pointer, 8 saved sp, 16 in_user, 32 the user's thread pointer (Darwin: TPIDR_EL0).
 * The way in is rt_sigreturn, which loads every register, the mask and the pc at once; um_ip_enter (inproc_arch.c) makes the frame. */
#define H_FS  0
#define H_KSP 8
#define H_INU 16
#define H_UFS 32
	.text
/* every signal of a guest process: x0 sig, x1 siginfo, x2 ucontext, x30 um_ip_sigrestore. Signals that no instruction raises are blocked */
	.globl um_ip_sigentry
	.type um_ip_sigentry, %function
	.p2align 4
um_ip_sigentry:
	hint #34                       /* bti c */
	mov x3, sp
	and x3, x3, #~0xffff           /* struct ipthr */
	ldr w4, [x3, #H_INU]
	cbz w4, 1f
	str wzr, [x3, #H_INU]
	mrs x5, tpidr_el0
	str x5, [x3, #H_UFS]
	ldr x5, [x3, #H_FS]
	msr tpidr_el0, x5
1:	b um_ip_sigc                   /* returns to um_ip_sigrestore */
	.size um_ip_sigentry, . - um_ip_sigentry

	.globl um_ip_sigrestore
	.type um_ip_sigrestore, %function
	.p2align 4
	nop                            /* unwinders look one instruction back */
um_ip_sigrestore:
	mov x8, #139
	svc #0
	brk #0x58
	.size um_ip_sigrestore, . - um_ip_sigrestore

/* int um_ip_go(struct ipthr *h, void *frame, uint64_t user_tp). Returns through um_ip_leave. Between the msr and um_ip_sigentry the
   thread has the user's thread pointer; nothing can run there. */
	.globl um_ip_go
	.type um_ip_go, %function
	.p2align 4
um_ip_go:
	stp x29, x30, [sp, #-176]!
	stp x19, x20, [sp, #16]
	stp x21, x22, [sp, #32]
	stp x23, x24, [sp, #48]
	stp x25, x26, [sp, #64]
	stp x27, x28, [sp, #80]
	stp d8, d9, [sp, #96]
	stp d10, d11, [sp, #112]
	stp d12, d13, [sp, #128]
	stp d14, d15, [sp, #144]
	mrs x9, fpcr
	str x9, [sp, #160]
	mov x9, sp
	str x9, [x0, #H_KSP]
	mov w10, #1
	str w10, [x0, #H_INU]
	mov sp, x1
	msr tpidr_el0, x2
	mov x8, #139                   /* rt_sigreturn */
	svc #0
	brk #0x58
	.size um_ip_go, . - um_ip_go

/* x86_64 loads the user registers one by one and has a range for that; here it is empty */
	.globl um_ip_exit_lo
	.globl um_ip_exit_hi
um_ip_exit_lo:
um_ip_exit_hi:

/* void um_ip_leave(struct ipthr *h, int rc): from the signal handler, back to um_ip_go's caller; the signal frame is dropped */
	.globl um_ip_leave
	.type um_ip_leave, %function
	.p2align 4
um_ip_leave:
	hint #34
	ldr x9, [x0, #H_KSP]
	mov sp, x9
	mov w0, w1
	ldr x9, [sp, #160]
	msr fpcr, x9
	ldp d14, d15, [sp, #144]
	ldp d12, d13, [sp, #128]
	ldp d10, d11, [sp, #112]
	ldp d8, d9, [sp, #96]
	ldp x27, x28, [sp, #80]
	ldp x25, x26, [sp, #64]
	ldp x23, x24, [sp, #48]
	ldp x21, x22, [sp, #32]
	ldp x19, x20, [sp, #16]
	ldp x29, x30, [sp], #176
	ret
	.size um_ip_leave, . - um_ip_leave

/* long um_ip_clone(long flags, void *sp, void (*fn)(void *), void *arg, void *tls, int *ctid, int *pfd) */
	.globl um_ip_clone
	.type um_ip_clone, %function
	.p2align 4
um_ip_clone:
	hint #34
	mov x10, x2
	mov x11, x3
	and x1, x1, #~15
	mov x2, x6
	mov x3, x4
	mov x4, x5
	mov x8, #220
	svc #0
	cbz x0, 1f
	ret
1:	mov x29, #0
	mov x30, #0
	mov x0, x11
	blr x10
	brk #0x58
	.size um_ip_clone, . - um_ip_clone
	.section .note.GNU-stack,"",%progbits
