/* xnu-um machine-layer test: a tiny custom dylinker (MH_DYLINKER, LC_UNIXTHREAD entry __dyld_start).
 * The kernel enters with rsp -> [main mach_header], argc, argv[], 0, envp[], 0, apple[], 0.
 * SPDX-License-Identifier: BSD-2-Clause-Patent */
	.text
	.globl __dyld_start
__dyld_start:
	movq %rsp, %rdi
	andq $-16, %rsp
	callq _mt_dyld_c
	ud2
