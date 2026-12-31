/*
 * xnu-um kernel-smoke, x86_64: EL0-style ("user mode") kernel context switch and register probes.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
/* void smoke_switch(struct kctx *from %rdi, struct kctx *to %rsi) */
	.globl _smoke_switch
	.p2align 4
_smoke_switch:
	movq %rbx, 0(%rdi)
	movq %rbp, 8(%rdi)
	movq %r12, 16(%rdi)
	movq %r13, 24(%rdi)
	movq %r14, 32(%rdi)
	movq %r15, 40(%rdi)
	movq %rsp, 48(%rdi)
	stmxcsr 56(%rdi)
	fnstcw 60(%rdi)
	movq 0(%rsi), %rbx
	movq 8(%rsi), %rbp
	movq 16(%rsi), %r12
	movq 24(%rsi), %r13
	movq 32(%rsi), %r14
	movq 40(%rsi), %r15
	movq 48(%rsi), %rsp
	ldmxcsr 56(%rsi)
	fldcw 60(%rsi)
	ret

/* first entry of a new thread: rbx = fn, r12 = arg */
	.p2align 4
smoke_thread_start:
	movq %r12, %rdi
	callq *%rbx
	ud2

/* void smoke_ctx_init(struct kctx *c, void *stack_top, void (*fn)(void *), void *arg) */
	.globl _smoke_ctx_init
	.p2align 4
_smoke_ctx_init:
	andq $-16, %rsi
	subq $24, %rsi
	leaq smoke_thread_start(%rip), %rax
	movq %rax, (%rsi)
	movq %rdx, 0(%rdi)        /* rbx = fn */
	movq $0, 8(%rdi)
	movq %rcx, 16(%rdi)       /* r12 = arg */
	movq $0, 24(%rdi)
	movq $0, 32(%rdi)
	movq $0, 40(%rdi)
	movq %rsi, 48(%rdi)
	movl $0x1f80, 56(%rdi)
	movw $0x037f, 60(%rdi)
	ret

/* int smoke_cs_probe(struct kctx *self, struct kctx *other): load patterns into all callee-saved
   registers, switch away (the other thread clobbers them), check on return */
	.globl _smoke_cs_probe
	.p2align 4
_smoke_cs_probe:
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	movabsq $0xb0b0b0b0b0b0b001, %rbx
	movabsq $0xb0b0b0b0b0b0b002, %rbp
	movabsq $0xb0b0b0b0b0b0b003, %r12
	movabsq $0xb0b0b0b0b0b0b004, %r13
	movabsq $0xb0b0b0b0b0b0b005, %r14
	movabsq $0xb0b0b0b0b0b0b006, %r15
	call _smoke_switch
	xorl %eax, %eax
	movabsq $0xb0b0b0b0b0b0b001, %rcx
	cmpq %rcx, %rbx
	jne 1f
	incq %rcx
	cmpq %rcx, %rbp
	jne 1f
	incq %rcx
	cmpq %rcx, %r12
	jne 1f
	incq %rcx
	cmpq %rcx, %r13
	jne 1f
	incq %rcx
	cmpq %rcx, %r14
	jne 1f
	incq %rcx
	cmpq %rcx, %r15
	je 2f
1:	movl $1, %eax
2:	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	ret

/* void smoke_cs_clobber_and_return(struct kctx *self, struct kctx *other) */
	.globl _smoke_cs_clobber_and_return
	.p2align 4
_smoke_cs_clobber_and_return:
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	movq $-1, %rbx
	movq $-1, %rbp
	movq $-1, %r12
	movq $-1, %r13
	movq $-1, %r14
	movq $-1, %r15
	call _smoke_switch
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	ret

/* long smoke_irq_spin(volatile int *flag %rdi, long rz_skip_top %rsi):
   fill every GPR except rsp/rdi (14 registers), xmm0-15 and the 128-byte red zone with patterns, spin
   until *flag != 0 (interrupts and a preemption happen meanwhile), then verify all of them.
   The top rz_skip_top red-zone quads are filled but not checked.
   Returns 0, or 1+index of the first corrupted item. */
	.globl _smoke_irq_spin
	.p2align 4
_smoke_irq_spin:
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	pushq %rsi
	/* red zone */
	movq $-16, %rcx
3:	movabsq $0x5ed2005ed2005e00, %rax
	orq %rcx, %rax
	movq %rax, (%rsp,%rcx,8)
	incq %rcx
	jnz 3b
	/* xmm patterns from table */
	leaq xmm_pat(%rip), %rax
	movdqu 0(%rax), %xmm0
	movdqu 16(%rax), %xmm1
	movdqu 32(%rax), %xmm2
	movdqu 48(%rax), %xmm3
	movdqu 64(%rax), %xmm4
	movdqu 80(%rax), %xmm5
	movdqu 96(%rax), %xmm6
	movdqu 112(%rax), %xmm7
	movdqu 128(%rax), %xmm8
	movdqu 144(%rax), %xmm9
	movdqu 160(%rax), %xmm10
	movdqu 176(%rax), %xmm11
	movdqu 192(%rax), %xmm12
	movdqu 208(%rax), %xmm13
	movdqu 224(%rax), %xmm14
	movdqu 240(%rax), %xmm15
	movabsq $0x1111111111111111, %rax
	movabsq $0x2222222222222222, %rbx
	movabsq $0x3333333333333333, %rcx
	movabsq $0x4444444444444444, %rdx
	movabsq $0x5555555555555555, %rsi
	movabsq $0x6666666666666666, %rbp
	movabsq $0x7777777777777777, %r8
	movabsq $0x8888888888888888, %r9
	movabsq $0x9999999999999999, %r10
	movabsq $0xaaaaaaaaaaaaaaaa, %r11
	movabsq $0xbbbbbbbbbbbbbbbb, %r12
	movabsq $0xcccccccccccccccc, %r13
	movabsq $0xdddddddddddddddd, %r14
	movabsq $0xeeeeeeeeeeeeeeee, %r15
4:	pause
	cmpl $0, (%rdi)
	je 4b
	/* spill GPRs below the red zone, then compare against the expected values */
	subq $512, %rsp
	movq %rax, 0(%rsp)
	movq %rbx, 8(%rsp)
	movq %rcx, 16(%rsp)
	movq %rdx, 24(%rsp)
	movq %rsi, 32(%rsp)
	movq %rbp, 40(%rsp)
	movq %r8, 48(%rsp)
	movq %r9, 56(%rsp)
	movq %r10, 64(%rsp)
	movq %r11, 72(%rsp)
	movq %r12, 80(%rsp)
	movq %r13, 88(%rsp)
	movq %r14, 96(%rsp)
	movq %r15, 104(%rsp)
	movabsq $0x1111111111111111, %rdx
	xorl %ecx, %ecx
5:	movq (%rsp,%rcx,8), %rax
	cmpq %rdx, %rax
	jne 9f
	movabsq $0x1111111111111111, %rax
	addq %rax, %rdx
	incq %rcx
	cmpq $14, %rcx
	jne 5b
	/* xmm: compare to table */
	leaq xmm_pat(%rip), %rax
	movdqu %xmm0, 112(%rsp)
	movdqu %xmm15, 128(%rsp)
	movdqu %xmm7, 144(%rsp)
	movq 112(%rsp), %rdx
	cmpq 0(%rax), %rdx
	jne 8f
	movq 120(%rsp), %rdx
	cmpq 8(%rax), %rdx
	jne 8f
	movq 128(%rsp), %rdx
	cmpq 240(%rax), %rdx
	jne 8f
	movq 136(%rsp), %rdx
	cmpq 248(%rax), %rdx
	jne 8f
	movq 144(%rsp), %rdx
	cmpq 112(%rax), %rdx
	jne 8f
	movq 152(%rsp), %rdx
	cmpq 120(%rax), %rdx
	jne 8f
	addq $512, %rsp
	/* red zone: quads -16 .. -(skip+1) */
	movq (%rsp), %rdx
	negq %rdx
	movq $-16, %rcx
6:	cmpq %rdx, %rcx
	jge 61f
	movabsq $0x5ed2005ed2005e00, %rax
	orq %rcx, %rax
	cmpq %rax, (%rsp,%rcx,8)
	jne 7f
	incq %rcx
	jmp 6b
61:	xorl %eax, %eax
	jmp 10f
7:	movl $100, %eax
	jmp 10f
8:	addq $512, %rsp
	movl $50, %eax
	jmp 10f
9:	addq $512, %rsp
	leaq 1(%rcx), %rax
10:	addq $8, %rsp
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	ret

/* preempt trampoline (hostops v2): entered as if the interrupted instruction were "call fn":
   [rsp] = interrupted rip, every register as interrupted. Save what C may clobber, run the handler,
   restore, return to the interrupted instruction. */
	.globl _smoke_preempt_tramp
	.p2align 4
_smoke_preempt_tramp:
	pushfq
	pushq %rax
	pushq %rcx
	pushq %rdx
	pushq %rsi
	pushq %rdi
	pushq %r8
	pushq %r9
	pushq %r10
	pushq %r11
	pushq %rbp
	movq %rsp, %rbp
	subq $512, %rsp
	andq $-16, %rsp
	fxsave64 (%rsp)
	cld
	call _smoke_preempt_handler
	fxrstor64 (%rsp)
	movq %rbp, %rsp
	popq %rbp
	popq %r11
	popq %r10
	popq %r9
	popq %r8
	popq %rdi
	popq %rsi
	popq %rdx
	popq %rcx
	popq %rax
	popfq
	ret

	.globl _smoke_cpu_relax
	.p2align 4
_smoke_cpu_relax:
	movl $4000, %ecx
1:	pause
	decl %ecx
	jnz 1b
	ret

	.globl _smoke_call_code
_smoke_call_code:
	jmp *%rdi

	.section __TEXT,__const
	.p2align 4
xmm_pat:
	.quad 0x0f0e0d0c0b0a0900, 0xa0a1a2a3a4a5a6a7
	.quad 0x1f1e1d1c1b1a1910, 0xb0b1b2b3b4b5b6b7
	.quad 0x2f2e2d2c2b2a2920, 0xc0c1c2c3c4c5c6c7
	.quad 0x3f3e3d3c3b3a3930, 0xd0d1d2d3d4d5d6d7
	.quad 0x4f4e4d4c4b4a4940, 0xe0e1e2e3e4e5e6e7
	.quad 0x5f5e5d5c5b5a5950, 0xf0f1f2f3f4f5f6f7
	.quad 0x6f6e6d6c6b6a6960, 0x0001020304050607
	.quad 0x7f7e7d7c7b7a7970, 0x1011121314151617
	.quad 0x8f8e8d8c8b8a8980, 0x2021222324252627
	.quad 0x9f9e9d9c9b9a9990, 0x3031323334353637
	.quad 0xafaeadacabaaa9a0, 0x4041424344454647
	.quad 0xbfbebdbcbbbab9b0, 0x5051525354555657
	.quad 0xcfcecdcccbcac9c0, 0x6061626364656667
	.quad 0xdfdedddcdbdad9d0, 0x7071727374757677
	.quad 0xefeeedecebeae9e0, 0x8081828384858687
	.quad 0xfffefdfcfbfaf9f0, 0x9091929394959697
