/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * A library for drop.c with 8,000 small blocks in a row: x0 comes back larger by 8,000. No file of saved translations is ever made for it. */
__asm__(".text\n.globl _dlib\n.p2align 4\n_dlib:\n"
	"\tb 7f\n\tnop\n\tnop\n\tnop\n7:\n"
	".rept 4000\n\tadd x0, x0, #1\n\ttbnz x0, #63, 1f\n\tadd x0, x0, #1\n1:\n.endr\n"
	"\tret\n");
