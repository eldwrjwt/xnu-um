/*
 * xnu-um kernel-smoke, arm64/arm64e bits: per-cpu data, FPCR control state, generated code.
 *
 * Per-cpu: under xnu-um the host's glibc owns TPIDR_EL0 (TLS), and TPIDR_EL1/TPIDRRO_EL0 are not
 * writable at EL0, so an arm64 UM kernel finds its per-cpu data through hostops->cpu_self() (or
 * by keeping it in a callee-saved/thread register of its own).  This file models that.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <um/hostops.h>
#include "smoke.h"

extern const struct um_hostops *ops;
static struct percpu *volatile g_pcpu[UM_MAX_CPUS];

void arch_percpu_setup(struct percpu *pc, uint32_t cpu)
{
	pc->self = pc;
	pc->cpu = cpu;
	g_pcpu[cpu] = pc;
	if (cpu == 0)
		check(ops->cpu_set_base((uint64_t)(uintptr_t)pc) == -78, "cpu_set_base is ENOSYS on arm64");
}

int arch_percpu_ok(struct percpu *pc)
{
	uint32_t c = ops->cpu_self();
	return c < UM_MAX_CPUS && g_pcpu[c] == pc && pc->self == pc && pc->cpu == c;
}

/* FPCR: FZ (bit 24) and RMode (bits 23:22); compared through mask 0x07c00000 */
uint32_t arch_fpctl_value(int sel)
{
	return sel ? 0x01400000u /* FZ, round towards +inf */ : 0x00800000u /* round towards -inf */;
}

void arch_set_fpctl(int sel)
{
	uint64_t v = arch_fpctl_value(sel);
	__asm__ volatile("msr fpcr, %0" :: "r"(v));
}

uint32_t arch_get_fpctl(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, fpcr" : "=r"(v));
	return (uint32_t)v & 0x07c00000u;
}

void arch_emit_ret42(uint8_t *c)
{
	static const uint32_t code[] = { 0x52800540u /* mov w0, #42 */, 0xd65f03c0u /* ret */ };
	const uint8_t *s = (const uint8_t *)code;
	for (unsigned i = 0; i < sizeof(code); i++)
		c[i] = s[i];
}
