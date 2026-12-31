/*
 * xnu-um tests/userland: entry of the test dylinker (/usr/lib/dyld, MH_DYLINKER, LC_UNIXTHREAD).
 * The kernel (bsd/kern/kern_exec.c) enters a dynamic executable's dylinker with
 * rsp -> mach_header of the main executable, argc, argv[], NULL, envp[], NULL, apple[].
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
	.text
	.globl __dyld_start
__dyld_start:
	movq %rsp, %rdi
	andq $-16, %rsp
	callq _umdyld_main
	ud2
