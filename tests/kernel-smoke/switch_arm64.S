/*
 * xnu-um kernel-smoke, arm64/arm64e: EL0-style kernel context switch and register probes.
 * Saved context (struct kctx): x19-x28, fp, lr, sp, d8-d15, fpcr.  x18 is never touched (the
 * Darwin ABI reserves it; under xnu-um the host's Linux ABI leaves it alone as well).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text

/* void smoke_switch(struct kctx *from x0, struct kctx *to x1) */
	.globl _smoke_switch
	.p2align 2
_smoke_switch:
	stp x19, x20, [x0, #0]
	stp x21, x22, [x0, #16]
	stp x23, x24, [x0, #32]
	stp x25, x26, [x0, #48]
	stp x27, x28, [x0, #64]
	stp x29, x30, [x0, #80]
	mov x9, sp
	str x9, [x0, #96]
	stp d8, d9, [x0, #104]
	stp d10, d11, [x0, #120]
	stp d12, d13, [x0, #136]
	stp d14, d15, [x0, #152]
	mrs x9, fpcr
	str x9, [x0, #168]
	ldp x19, x20, [x1, #0]
	ldp x21, x22, [x1, #16]
	ldp x23, x24, [x1, #32]
	ldp x25, x26, [x1, #48]
	ldp x27, x28, [x1, #64]
	ldp x29, x30, [x1, #80]
	ldr x9, [x1, #96]
	mov sp, x9
	ldp d8, d9, [x1, #104]
	ldp d10, d11, [x1, #120]
	ldp d12, d13, [x1, #136]
	ldp d14, d15, [x1, #152]
	ldr x9, [x1, #168]
	msr fpcr, x9
	ret

/* first entry of a new thread: x19 = fn (a C function pointer: IA-signed on arm64e), x20 = arg */
	.p2align 2
smoke_thread_start:
	mov x0, x20
#if defined(__arm64e__)
	blraaz x19
#else
	blr x19
#endif
	brk #1

/* void smoke_ctx_init(struct kctx *c x0, void *stack_top x1, void (*fn)(void *) x2, void *arg x3) */
	.globl _smoke_ctx_init
	.p2align 2
_smoke_ctx_init:
	and x1, x1, #0xfffffffffffffff0
	stp x2, x3, [x0, #0]
	stp xzr, xzr, [x0, #16]
	stp xzr, xzr, [x0, #32]
	stp xzr, xzr, [x0, #48]
	stp xzr, xzr, [x0, #64]
	adr x9, smoke_thread_start
	stp xzr, x9, [x0, #80]
	str x1, [x0, #96]
	stp xzr, xzr, [x0, #104]
	stp xzr, xzr, [x0, #120]
	stp xzr, xzr, [x0, #136]
	stp xzr, xzr, [x0, #152]
	str xzr, [x0, #168]
	ret

	.macro SAVE_CS
	stp x29, x30, [sp, #-16]!
	mov x29, sp
	sub sp, sp, #144
	stp x19, x20, [sp, #0]
	stp x21, x22, [sp, #16]
	stp x23, x24, [sp, #32]
	stp x25, x26, [sp, #48]
	stp x27, x28, [sp, #64]
	stp d8, d9, [sp, #80]
	stp d10, d11, [sp, #96]
	stp d12, d13, [sp, #112]
	stp d14, d15, [sp, #128]
	.endm

	.macro RESTORE_CS
	ldp x19, x20, [sp, #0]
	ldp x21, x22, [sp, #16]
	ldp x23, x24, [sp, #32]
	ldp x25, x26, [sp, #48]
	ldp x27, x28, [sp, #64]
	ldp d8, d9, [sp, #80]
	ldp d10, d11, [sp, #96]
	ldp d12, d13, [sp, #112]
	ldp d14, d15, [sp, #128]
	add sp, sp, #144
	ldp x29, x30, [sp], #16
	.endm

/* int smoke_cs_probe(struct kctx *self, struct kctx *other): patterns in x19-x28 and d8-d15,
   switch away (the other thread clobbers them), verify on return.  0 = intact. */
	.globl _smoke_cs_probe
	.p2align 2
_smoke_cs_probe:
	SAVE_CS
	movz x9, #0xb000
	movk x9, #0xb0b0, lsl #16
	movk x9, #0xb0b0, lsl #32
	movk x9, #0xb0b0, lsl #48
	add x19, x9, #1
	add x20, x9, #2
	add x21, x9, #3
	add x22, x9, #4
	add x23, x9, #5
	add x24, x9, #6
	add x25, x9, #7
	add x26, x9, #8
	add x27, x9, #9
	add x28, x9, #10
	fmov d8, x19
	fmov d9, x20
	fmov d10, x21
	fmov d11, x22
	fmov d12, x23
	fmov d13, x24
	fmov d14, x25
	fmov d15, x26
	bl _smoke_switch
	movz x9, #0xb000
	movk x9, #0xb0b0, lsl #16
	movk x9, #0xb0b0, lsl #32
	movk x9, #0xb0b0, lsl #48
	mov w0, #1
	add x10, x9, #1
	cmp x19, x10
	b.ne 9f
	add x10, x9, #2
	cmp x20, x10
	b.ne 9f
	add x10, x9, #3
	cmp x21, x10
	b.ne 9f
	add x10, x9, #4
	cmp x22, x10
	b.ne 9f
	add x10, x9, #5
	cmp x23, x10
	b.ne 9f
	add x10, x9, #6
	cmp x24, x10
	b.ne 9f
	add x10, x9, #7
	cmp x25, x10
	b.ne 9f
	add x10, x9, #8
	cmp x26, x10
	b.ne 9f
	add x10, x9, #9
	cmp x27, x10
	b.ne 9f
	add x10, x9, #10
	cmp x28, x10
	b.ne 9f
	mov w0, #2
	fmov x10, d8
	cmp x10, x19
	b.ne 9f
	fmov x10, d9
	cmp x10, x20
	b.ne 9f
	fmov x10, d10
	cmp x10, x21
	b.ne 9f
	fmov x10, d11
	cmp x10, x22
	b.ne 9f
	fmov x10, d12
	cmp x10, x23
	b.ne 9f
	fmov x10, d13
	cmp x10, x24
	b.ne 9f
	fmov x10, d14
	cmp x10, x25
	b.ne 9f
	fmov x10, d15
	cmp x10, x26
	b.ne 9f
	mov w0, #0
9:	RESTORE_CS
	ret

/* void smoke_cs_clobber_and_return(struct kctx *self, struct kctx *other) */
	.globl _smoke_cs_clobber_and_return
	.p2align 2
_smoke_cs_clobber_and_return:
	SAVE_CS
	mov x19, #-1
	mov x20, #-1
	mov x21, #-1
	mov x22, #-1
	mov x23, #-1
	mov x24, #-1
	mov x25, #-1
	mov x26, #-1
	mov x27, #-1
	mov x28, #-1
	movi d8, #0xffffffffffffffff
	movi d9, #0xffffffffffffffff
	movi d10, #0xffffffffffffffff
	movi d11, #0xffffffffffffffff
	movi d12, #0xffffffffffffffff
	movi d13, #0xffffffffffffffff
	movi d14, #0xffffffffffffffff
	movi d15, #0xffffffffffffffff
	bl _smoke_switch
	RESTORE_CS
	ret

/* long smoke_irq_spin(volatile int *flag x0, long rz_skip_top x1):
   patterns in 26 GPRs (x1-x7, x9-x17, x19-x28; x0 = flag, x8 = scratch, x18 untouched,
   fp/lr/sp live), all 32 128-bit vector registers and the 128-byte red zone below sp; spin until
   *flag != 0 (interrupts and a preemption happen meanwhile), then verify everything.
   Returns 0, 1+index of the first corrupted GPR, 50+index of a corrupted vector register,
   or 100 for a corrupted red zone. */
#define SPILL 864  /* >= 128 (red zone) + 26*8 + 32*16, 16-aligned */
	.globl _smoke_irq_spin
	.p2align 2
_smoke_irq_spin:
	SAVE_CS
	str x1, [sp, #-16]!
	/* red zone: [sp-128, sp) */
	adrp x8, _smoke_rz_pat@PAGE
	add x8, x8, _smoke_rz_pat@PAGEOFF
	mov x9, #0
1:	ldr x10, [x8, x9, lsl #3]
	sub x11, sp, #128
	str x10, [x11, x9, lsl #3]
	add x9, x9, #1
	cmp x9, #16
	b.ne 1b
	/* vectors */
	adrp x8, _smoke_v_pat@PAGE
	add x8, x8, _smoke_v_pat@PAGEOFF
	ldp q0, q1, [x8, #0]
	ldp q2, q3, [x8, #32]
	ldp q4, q5, [x8, #64]
	ldp q6, q7, [x8, #96]
	ldp q8, q9, [x8, #128]
	ldp q10, q11, [x8, #160]
	ldp q12, q13, [x8, #192]
	ldp q14, q15, [x8, #224]
	ldp q16, q17, [x8, #256]
	ldp q18, q19, [x8, #288]
	ldp q20, q21, [x8, #320]
	ldp q22, q23, [x8, #352]
	ldp q24, q25, [x8, #384]
	ldp q26, q27, [x8, #416]
	ldp q28, q29, [x8, #448]
	ldp q30, q31, [x8, #480]
	/* GPRs */
	adrp x8, _smoke_gpr_pat@PAGE
	add x8, x8, _smoke_gpr_pat@PAGEOFF
	ldp x1, x2, [x8, #0]
	ldp x3, x4, [x8, #16]
	ldp x5, x6, [x8, #32]
	ldp x7, x9, [x8, #48]
	ldp x10, x11, [x8, #64]
	ldp x12, x13, [x8, #80]
	ldp x14, x15, [x8, #96]
	ldp x16, x17, [x8, #112]
	ldp x19, x20, [x8, #128]
	ldp x21, x22, [x8, #144]
	ldp x23, x24, [x8, #160]
	ldp x25, x26, [x8, #176]
	ldp x27, x28, [x8, #192]
2:	yield
	ldr w8, [x0]
	cbz w8, 2b
	/* spill below the red zone, then compare against the tables */
	sub sp, sp, #SPILL
	stp x1, x2, [sp, #0]
	stp x3, x4, [sp, #16]
	stp x5, x6, [sp, #32]
	stp x7, x9, [sp, #48]
	stp x10, x11, [sp, #64]
	stp x12, x13, [sp, #80]
	stp x14, x15, [sp, #96]
	stp x16, x17, [sp, #112]
	stp x19, x20, [sp, #128]
	stp x21, x22, [sp, #144]
	stp x23, x24, [sp, #160]
	stp x25, x26, [sp, #176]
	stp x27, x28, [sp, #192]
	add x8, sp, #208
	stp q0, q1, [x8, #0]
	stp q2, q3, [x8, #32]
	stp q4, q5, [x8, #64]
	stp q6, q7, [x8, #96]
	stp q8, q9, [x8, #128]
	stp q10, q11, [x8, #160]
	stp q12, q13, [x8, #192]
	stp q14, q15, [x8, #224]
	stp q16, q17, [x8, #256]
	stp q18, q19, [x8, #288]
	stp q20, q21, [x8, #320]
	stp q22, q23, [x8, #352]
	stp q24, q25, [x8, #384]
	stp q26, q27, [x8, #416]
	stp q28, q29, [x8, #448]
	stp q30, q31, [x8, #480]
	adrp x8, _smoke_gpr_pat@PAGE
	add x8, x8, _smoke_gpr_pat@PAGEOFF
	mov x9, #0
3:	ldr x10, [sp, x9, lsl #3]
	ldr x11, [x8, x9, lsl #3]
	cmp x10, x11
	b.ne 7f
	add x9, x9, #1
	cmp x9, #26
	b.ne 3b
	adrp x8, _smoke_v_pat@PAGE
	add x8, x8, _smoke_v_pat@PAGEOFF
	add x12, sp, #208
	mov x9, #0
4:	ldr x10, [x12, x9, lsl #3]
	ldr x11, [x8, x9, lsl #3]
	cmp x10, x11
	b.ne 8f
	add x9, x9, #1
	cmp x9, #64
	b.ne 4b
	add sp, sp, #SPILL
	adrp x8, _smoke_rz_pat@PAGE
	add x8, x8, _smoke_rz_pat@PAGEOFF
	sub x12, sp, #128
	ldr x13, [sp]
	mov x14, #16
	sub x14, x14, x13
	mov x9, #0
5:	cmp x9, x14
	b.ge 51f
	ldr x10, [x12, x9, lsl #3]
	ldr x11, [x8, x9, lsl #3]
	cmp x10, x11
	b.ne 6f
	add x9, x9, #1
	b 5b
51:	mov x0, #0
	b 10f
6:	mov x0, #100
	b 10f
7:	add sp, sp, #SPILL
	add x0, x9, #1
	b 10f
8:	add sp, sp, #SPILL
	lsr x9, x9, #1
	add x0, x9, #50
10:	add sp, sp, #16
	RESTORE_CS
	ret

/* preempt trampoline (hostops v2): on arm64 the host calls it as a plain function from its IRQ
   return path (interrupted state saved/restored by the host) */
	.globl _smoke_preempt_tramp
	.p2align 2
_smoke_preempt_tramp:
	b _smoke_preempt_handler

	.globl _smoke_cpu_relax
	.p2align 2
_smoke_cpu_relax:
	mov w9, #4000
1:	yield
	subs w9, w9, #1
	b.ne 1b
	ret

/* int smoke_call_code(void *code): generated code is raw (never signed) */
	.globl _smoke_call_code
	.p2align 2
_smoke_call_code:
	br x0

	.section __TEXT,__const
	.p2align 4
_smoke_gpr_pat:
	.quad 0x1111111111111101, 0x1111111111111102, 0x1111111111111103, 0x1111111111111104
	.quad 0x1111111111111105, 0x1111111111111106, 0x1111111111111107, 0x1111111111111109
	.quad 0x111111111111110a, 0x111111111111110b, 0x111111111111110c, 0x111111111111110d
	.quad 0x111111111111110e, 0x111111111111110f, 0x1111111111111110, 0x1111111111111111
	.quad 0x2222222222222219, 0x222222222222221a, 0x222222222222221b, 0x222222222222221c
	.quad 0x222222222222221d, 0x222222222222221e, 0x222222222222221f, 0x2222222222222220
	.quad 0x2222222222222221, 0x2222222222222222
_smoke_rz_pat:
	.quad 0x5ed2005ed2005e00, 0x5ed2005ed2005e01, 0x5ed2005ed2005e02, 0x5ed2005ed2005e03
	.quad 0x5ed2005ed2005e04, 0x5ed2005ed2005e05, 0x5ed2005ed2005e06, 0x5ed2005ed2005e07
	.quad 0x5ed2005ed2005e08, 0x5ed2005ed2005e09, 0x5ed2005ed2005e0a, 0x5ed2005ed2005e0b
	.quad 0x5ed2005ed2005e0c, 0x5ed2005ed2005e0d, 0x5ed2005ed2005e0e, 0x5ed2005ed2005e0f
	.p2align 4
_smoke_v_pat:
	.quad 0x0f0e0d0c0b0a0900, 0xa0a1a2a3a4a5a6a7, 0x1f1e1d1c1b1a1910, 0xb0b1b2b3b4b5b6b7
	.quad 0x2f2e2d2c2b2a2920, 0xc0c1c2c3c4c5c6c7, 0x3f3e3d3c3b3a3930, 0xd0d1d2d3d4d5d6d7
	.quad 0x4f4e4d4c4b4a4940, 0xe0e1e2e3e4e5e6e7, 0x5f5e5d5c5b5a5950, 0xf0f1f2f3f4f5f6f7
	.quad 0x6f6e6d6c6b6a6960, 0x0001020304050607, 0x7f7e7d7c7b7a7970, 0x1011121314151617
	.quad 0x8f8e8d8c8b8a8980, 0x2021222324252627, 0x9f9e9d9c9b9a9990, 0x3031323334353637
	.quad 0xafaeadacabaaa9a0, 0x4041424344454647, 0xbfbebdbcbbbab9b0, 0x5051525354555657
	.quad 0xcfcecdcccbcac9c0, 0x6061626364656667, 0xdfdedddcdbdad9d0, 0x7071727374757677
	.quad 0xefeeedecebeae9e0, 0x8081828384858687, 0xfffefdfcfbfaf9f0, 0x9091929394959697
	.quad 0x0f0e0d0c0b0a0901, 0xa0a1a2a3a4a5a6a8, 0x1f1e1d1c1b1a1911, 0xb0b1b2b3b4b5b6b8
	.quad 0x2f2e2d2c2b2a2921, 0xc0c1c2c3c4c5c6c8, 0x3f3e3d3c3b3a3931, 0xd0d1d2d3d4d5d6d8
	.quad 0x4f4e4d4c4b4a4941, 0xe0e1e2e3e4e5e6e8, 0x5f5e5d5c5b5a5951, 0xf0f1f2f3f4f5f6f8
	.quad 0x6f6e6d6c6b6a6961, 0x0001020304050608, 0x7f7e7d7c7b7a7971, 0x1011121314151618
	.quad 0x8f8e8d8c8b8a8981, 0x2021222324252628, 0x9f9e9d9c9b9a9991, 0x3031323334353638
	.quad 0xafaeadacabaaa9a1, 0x4041424344454648, 0xbfbebdbcbbbab9b1, 0x5051525354555658
	.quad 0xcfcecdcccbcac9c1, 0x6061626364656668, 0xdfdedddcdbdad9d1, 0x7071727374757678
	.quad 0xefeeedecebeae9e1, 0x8081828384858688, 0xfffefdfcfbfaf9f1, 0x9091929394959698
