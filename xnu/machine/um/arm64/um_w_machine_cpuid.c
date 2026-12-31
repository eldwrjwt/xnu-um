/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 osfmk/arm/machine_cpuid.c with the paravirtual prelude
 * um_pv_a64.h. Replaces machine_cpuid.o. The cache-geometry accessors spell mrs/msr as inline asm, which the
 * prelude cannot reach, so they are renamed (never called) and defined here over the soft CLIDR/CCSIDR/CSSELR
 * of um_a64_sysreg.c. MIDR_EL1 and ID_AA64DFR0_EL1 stay real reads (Linux emulates them for EL0).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include "um_pv_a64.h"
#define machine_read_clidr um_stock_machine_read_clidr
#define machine_read_ccsidr um_stock_machine_read_ccsidr
#define machine_write_csselr um_stock_machine_write_csselr
#include "../../../src/osfmk/arm/machine_cpuid.c"
#undef machine_read_clidr
#undef machine_read_ccsidr
#undef machine_write_csselr

uint32_t machine_read_clidr(void);
uint32_t machine_read_ccsidr(void);
void machine_write_csselr(csselr_cache_level level, csselr_cache_type type);

uint32_t
machine_read_clidr(void)
{
	return (uint32_t)um_a64_sr_rd("CLIDR_EL1");
}

uint32_t
machine_read_ccsidr(void)
{
	return (uint32_t)um_a64_sr_rd("CCSIDR_EL1");
}

void
machine_write_csselr(csselr_cache_level level, csselr_cache_type type)
{
	um_a64_sr_wr("CSSELR_EL1", (uint64_t)level | (uint64_t)type);
}
