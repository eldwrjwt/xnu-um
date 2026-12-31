/*
 * xnu-um loader: arm64e pointer authentication for auth fixups.
 *
 * Policy (see host/README.md "PAC"):
 *  - main() first tries prctl(PR_PAC_SET_ENABLED_KEYS, IA|IB|DA|DB, 0). On a real arm64 Linux kernel this
 *    works (host-verified in the VM) and every PAC/AUT instruction in this process becomes an identity
 *    operation, so auth fixups are written as raw pointers.
 *  - qemu-aarch64 (user mode) rejects that prctl with EINVAL and keeps the keys enabled (host-verified).
 *    Then auth fixups are signed here with the process keys (pacia/pacib/pacda/pacdb, address
 *    diversity blended exactly like __builtin_ptrauth_blend_discriminator). Kernel code that runs
 *    autia/braa/ldraa on them authenticates correctly because all threads of a process share keys.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "loader.h"
#include "fixups.h"

#if defined(__aarch64__)
#define PAC_ASM(insn) \
	static uint64_t do_##insn(uint64_t p, uint64_t m) \
	{ __asm__ volatile(".arch armv8.3-a\n\t" #insn " %0, %1" : "+r"(p) : "r"(m)); return p; }
PAC_ASM(pacia)
PAC_ASM(pacib)
PAC_ASM(pacda)
PAC_ASM(pacdb)

int um_pac_process_enabled(void)
{
	uint64_t p = 0x0000123456789000ull;
	return do_pacia(p, 0x1234) != p || do_pacda(p, 0x1234) != p;
}

uint64_t um_pac_sign(uint64_t value, uint64_t loc, unsigned key, int addr_div, uint16_t div,
                     enum um_pac_mode mode)
{
	if (mode == UM_PAC_RAW)
		return value;
	if (mode == UM_PAC_AUTO) {
		static int enabled = -1;
		if (enabled < 0)
			enabled = um_pac_process_enabled();
		if (!enabled)
			return value;
	}
	uint64_t m = addr_div ? um_ptrauth_blend(loc, div) : div;
	switch (key & 3) {
	case 0: return do_pacia(value, m);
	case 1: return do_pacib(value, m);
	case 2: return do_pacda(value, m);
	default: return do_pacdb(value, m);
	}
}

uint64_t um_pac_strip(uint64_t p)
{
	__asm__ volatile(".arch armv8.3-a\n\txpaci %0" : "+r"(p));
	return p;
}
#else
int um_pac_process_enabled(void) { return 0; }
uint64_t um_pac_strip(uint64_t p) { return p; }

uint64_t um_pac_sign(uint64_t value, uint64_t loc, unsigned key, int addr_div, uint16_t div,
                     enum um_pac_mode mode)
{
	(void)loc; (void)key; (void)addr_div; (void)div; (void)mode;
	return value; /* no PAC on this host: arm64e images are parsed/decoded but never executed */
}
#endif
