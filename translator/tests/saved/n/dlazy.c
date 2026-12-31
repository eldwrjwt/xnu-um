/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Two libraries of the same form for lazy.c, TAG 1 and 2. In one 16 KiB page: a table, 200 functions of one block each that nothing leads to but a call, and a chain of
 * 200 blocks that lead to each other and leave for _far, in another page, after every fortieth. FILL: a page of ret and nothing else, at offset 0x4000 of the file. */
#ifdef FILL
__asm__(".text\n.globl _dlib\n.p2align 14\n_dlib:\n.rept 4096\n\tret\n.endr\n");
#else
#define S2(x) #x
#define S(x) S2(x)
__asm__(".text\n.globl _dlib\n.p2align 14\n_dlib:\n"
	".set i, 0\n.rept 200\n\tmovz x0, #((" S(TAG) " << 12) + i)\n\tret\n.set i, i + 1\n.endr\n"
	"_chain:\n\tstp x29, x30, [sp, #-16]!\n.rept 5\n.rept 40\n\tadd x0, x0, #1\n\ttbnz x0, #63, 1f\n1:\n.endr\n\tbl _far\n.endr\n\tldp x29, x30, [sp], #16\n\tret\n"
	".p2align 14\n_far:\n\tadd x0, x0, #(" S(TAG) " << 8)\n\tret\n.p2align 14\n\tnop\n");
#endif
