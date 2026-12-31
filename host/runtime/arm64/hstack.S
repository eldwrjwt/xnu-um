/*
 * xnu-um arm64 hostops thunks (see runtime/hstack.c). Thunk i: x16 = i, branch to the common part, which
 * switches to this thread's host stack unless already on it (um_hst_depth != 0) or there is none.
 * Host-stack frame (top = um_hst_top): top-16 frame record {x29, x30} (x29 points here, so frame-pointer
 * backtraces continue into the kernel), top-32 kernel sp. All hostops take <= 8 arguments (registers).
 * Clobbers only x9-x12, x16, x17 (caller-saved temporaries / IP0 IP1).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.p2align 4
	.globl um_hst_thunk0
	.type um_hst_thunk0, %function
um_hst_thunk0:
	.set i, 0
	.rept 128
	.p2align 4
	hint #34            /* bti c */
	mov x16, #i
	b um_hst_common
	.set i, i + 1
	.endr
	.size um_hst_thunk0, . - um_hst_thunk0

	.p2align 4
	.type um_hst_common, %function
um_hst_common:
	adrp x17, um_hst_real
	add x17, x17, :lo12:um_hst_real
	ldr x16, [x17, x16, lsl #3]
	mrs x9, tpidr_el0
	adrp x17, :gottprel:um_hst_depth
	ldr x17, [x17, #:gottprel_lo12:um_hst_depth]
	add x17, x9, x17
	ldr w10, [x17]
	cbnz w10, 1f
	adrp x11, :gottprel:um_hst_top
	ldr x11, [x11, #:gottprel_lo12:um_hst_top]
	ldr x11, [x9, x11]
	cbz x11, 1f
	add w10, w10, #1
	str w10, [x17]
	mov x12, sp
	stp x29, x30, [x11, #-16]
	str x12, [x11, #-32]
	sub x29, x11, #16
	sub sp, x11, #32
	blr x16
	ldr x12, [x29, #-16]
	ldp x29, x30, [x29]
	mov sp, x12
	mrs x9, tpidr_el0
	adrp x17, :gottprel:um_hst_depth
	ldr x17, [x17, #:gottprel_lo12:um_hst_depth]
	add x17, x9, x17
	ldr w10, [x17]
	sub w10, w10, #1
	str w10, [x17]
	ret
1:	br x16
	.size um_hst_common, . - um_hst_common
	.section .note.GNU-stack,"",@progbits
