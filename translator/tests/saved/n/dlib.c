/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Two libraries of the same form for drop.c, TAG 1 and 2: every instruction at the same place. In the first, spin1 and spin2 never come back; whoever
 * is in them when the second one is mapped over the first returns from there. entry table, then the code. */
#if TAG == 1
#define AGAIN(l) "\tb " l "\n"
#else
#define AGAIN(l) "\tnop\n"
#endif
#define S2(x) #x
#define S(x) S2(x)
__asm__(".text\n.globl _dlib\n.p2align 4\n_dlib:\n"
	"\tb _tag\n\tb _spin1\n\tb _spin2\n\tb _spin3\n"
	"_tag:\n1:\tsubs x0, x0, #1\n\tb.gt 1b\n\tmov x0, #" S(TAG) "\n\tret\n"
	/* one block that leads to itself */
	"_spin1:\n1:\tadd x1, x1, #1\n" AGAIN("1b") "\tret\n"
	/* a call and a return in the loop */
	"_spin2:\n\tstp x29, x30, [sp, #-16]!\n1:\tbl _leaf\n" AGAIN("1b") "\tldp x29, x30, [sp], #16\n\tret\n"
	/* forward links, and one back */
	"_spin3:\n1:\tadd x1, x1, #1\n\ttbz x1, #0, 2f\n\tadd x2, x2, #1\n2:\ttbz x1, #1, 3f\n\tadd x2, x2, #3\n3:\n" AGAIN("1b") "\tret\n"
	"_leaf:\n\tadd x1, x1, #1\n\tret\n");
