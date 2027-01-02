/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * void run_fault / run_trap(const struct regs *in, struct regs *out, void *page): all registers from in, one
 * instruction that faults (a store to page) or traps (brk #1), all registers to out. struct regs: x0..x30 at 0, nzcv at
 * 248, q0..q31 at 256 */
	.macro BODY name, insn:vararg
	.globl \name
	.type \name, %function
	.p2align 4
\name:
	hint #34
	stp x29, x30, [sp, #-192]!
	stp x19, x20, [sp, #16]
	stp x21, x22, [sp, #32]
	stp x23, x24, [sp, #48]
	stp x25, x26, [sp, #64]
	stp x27, x28, [sp, #80]
	stp d8, d9, [sp, #96]
	stp d10, d11, [sp, #112]
	stp d12, d13, [sp, #128]
	stp d14, d15, [sp, #144]
	str x1, [sp, #168]
	.irp n, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30
	ldr q\n, [x0, #(256 + 16 * \n)]
	.endr
	.irp n, 1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31
	ldr q\n, [x0, #(256 + 16 * \n)]
	.endr
	ldr x3, [x0, #248]
	msr nzcv, x3
	mov x30, x2
	.irp n, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29
	ldr x\n, [x0, #(8 * \n)]
	.endr
	ldr x0, [x0]
	\insn
	str x0, [sp, #160]
	ldr x0, [sp, #168]
	.irp n, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30
	str x\n, [x0, #(8 * \n)]
	.endr
	ldr x2, [sp, #160]
	str x2, [x0]
	mrs x2, nzcv
	str x2, [x0, #248]
	.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	str q\n, [x0, #(256 + 16 * \n)]
	.endr
	ldp d14, d15, [sp, #144]
	ldp d12, d13, [sp, #128]
	ldp d10, d11, [sp, #112]
	ldp d8, d9, [sp, #96]
	ldp x27, x28, [sp, #80]
	ldp x25, x26, [sp, #64]
	ldp x23, x24, [sp, #48]
	ldp x21, x22, [sp, #32]
	ldp x19, x20, [sp, #16]
	ldp x29, x30, [sp], #192
	ret
	.size \name, . - \name
	.endm
	.text
	BODY run_fault, str x7, [x30]
	BODY run_trap, brk #1
	.section .note.GNU-stack,"",%progbits
