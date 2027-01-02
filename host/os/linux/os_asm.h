/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * For assembler code of every system: what the object file says of a function, here in ELF. */
	.macro FUNC name
	.type \name, @function
	.endm
	.macro END name
	.size \name, .-\name
	.endm
	.macro NO_EXEC_STACK
	.section .note.GNU-stack,"",@progbits
	.endm
