/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Libraries of one form for unmap.c: TAG 2 to 9, REP groups of ten pairs of small blocks. Every instruction is at the same place in all of them; only the number that
 * comes back differs. */
#define S2(x) #x
#define S(x) S2(x)
__asm__(".text\n.globl _dfile\n.p2align 4\n_dfile:\n"
	"\tstp x29, x30, [sp, #-16]!\n\tmov x1, #0\n.rept " S(REP) "\n.rept 10\n\tadd x1, x1, #1\n\ttbz x1, #0, 1f\n\tadd x2, x2, #1\n1:\n.endr\n\tbl _leaf\n.endr\n"
	"\tmov x0, #" S(TAG) "\n\tldp x29, x30, [sp], #16\n\tret\n"
	"_leaf:\n\tadd x3, x3, #1\n\tret\n");
