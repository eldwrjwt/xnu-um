/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * As dlib.c, TAG 1 and 2, for a file with many links: the first function goes through 10,000 pairs of small blocks, in several units, before it comes back, and
 * calls _leaf after every tenth. The last one calls _leaf 500 times; it is not called when the files are made, so no file has it. */
#if TAG == 1
#define AGAIN(l) "\tb " l "\n"
#else
#define AGAIN(l) "\tnop\n"
#endif
#define S2(x) #x
#define S(x) S2(x)
__asm__(".text\n.globl _dlib\n.p2align 4\n_dlib:\n"
	"\tb _tag\n\tb _spin1\n\tb _spin1\n\tb _many\n"
	"_spin1:\n1:\tadd x1, x1, #1\n" AGAIN("1b") "\tret\n"
	"_leaf:\n\tadd x3, x3, #1\n\tret\n"
	"_tag:\n\tstp x29, x30, [sp, #-16]!\n\tmov x1, #0\n.rept 1000\n.rept 10\n\tadd x1, x1, #1\n\ttbz x1, #0, 1f\n\tadd x2, x2, #1\n1:\n.endr\n\tbl _leaf\n.endr\n"
	"\tmov x0, #" S(TAG) "\n\tldp x29, x30, [sp], #16\n\tret\n"
	"_many:\n\tstp x29, x30, [sp, #-16]!\n.rept 500\n\tbl _leaf\n.endr\n\tmov x0, #7\n\tldp x29, x30, [sp], #16\n\tret\n");
