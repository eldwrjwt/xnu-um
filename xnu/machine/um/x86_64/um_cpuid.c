/*
 * xnu-um x86_64: kernel cpuid entry points (virtual view from um_cpuid_core.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdint.h>
#include <stdbool.h>
#include <i386/cpu_number.h>
#include "../um_private.h"
#include "../um_slot.h"
#include "um_x86.h"
#include "um_cpuid_core.h"

static struct um_cpuid_cfg um_cpuid_cfg_g;
static bool um_cpuid_ready;

static void
um_cpuid_host(uint32_t leaf, uint32_t subleaf, uint32_t r[4])
{
	__asm__ volatile ("cpuid" : "=a" (r[0]), "=b" (r[1]), "=c" (r[2]), "=d" (r[3])
	                  : "a" (leaf), "c" (subleaf));
}

void
um_x86_cpuid_init(uint32_t ncpus, uint32_t tsc_khz, uint32_t bus_khz)
{
	um_cpuid_cfg_from_host(&um_cpuid_cfg_g, um_cpuid_host);
	um_cpuid_cfg_g.ncpus = ncpus;
	um_cpuid_cfg_g.tsc_khz = tsc_khz;
	um_cpuid_cfg_g.bus_khz = bus_khz;
	um_cpuid_ready = true;
}

void
um_x86_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4])
{
	struct um_cpuid_cfg c;

	if (__builtin_expect(!um_cpuid_ready, 0)) {
		um_x86_cpuid_init(um_slot_topo_cpus() ? um_slot_topo_cpus() : 1, 0, 0);
	}
	c = um_cpuid_cfg_g;
	c.cpu = um_x86_early_cpu_ready ? (uint32_t)cpu_number() : 0;
	um_cpuid_filter(&c, um_cpuid_host, leaf, subleaf, r);
}

/* cpuid.h's cpuid(data): eax/ecx in, all four out */
void
um_x86_cpuid_regs(uint32_t *data)
{
	um_x86_cpuid(data[0], data[2], data);
}

/* cpuid.h's do_cpuid(selector, data): subleaf 0 */
void
um_x86_do_cpuid(uint32_t selector, uint32_t *data)
{
	um_x86_cpuid(selector, 0, data);
}
