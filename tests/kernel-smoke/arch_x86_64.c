/*
 * xnu-um kernel-smoke, x86_64 bits: per-cpu data through the %gs base (set with wrgsbase, as the
 * XNU machine layer will), MXCSR/x87 control words, generated code.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <um/hostops.h>
#include "smoke.h"

extern const struct um_hostops *ops;

void arch_percpu_setup(struct percpu *pc, uint32_t cpu)
{
	pc->self = pc;
	pc->cpu = cpu;
	if (cpu & 1) /* odd vCPUs: the v3 hostop (arch_prctl ARCH_SET_GS in the host); even: wrgsbase */
		check(ops->cpu_set_base((uint64_t)(uintptr_t)pc) == 0, "cpu_set_base");
	else
		__asm__ volatile("wrgsbase %0" :: "r"(pc) : "memory");
}

int arch_percpu_ok(struct percpu *pc)
{
	struct percpu *self;
	uint64_t cpu, base;
	__asm__ volatile("movq %%gs:0, %0; movq %%gs:8, %1; rdgsbase %2" : "=r"(self), "=r"(cpu), "=r"(base));
	return self == pc && cpu == pc->cpu && base == (uint64_t)(uintptr_t)pc;
}

uint32_t arch_fpctl_value(int sel)
{
	return sel ? ((0x077fu << 16) | 0x3f80u) : ((0x037fu << 16) | 0x1f80u);
}

void arch_set_fpctl(int sel)
{
	uint32_t v = arch_fpctl_value(sel), mx = v & 0xffff;
	uint16_t cw = (uint16_t)(v >> 16);
	__asm__ volatile("ldmxcsr %0; fldcw %1" :: "m"(mx), "m"(cw));
}

uint32_t arch_get_fpctl(void)
{
	uint32_t mx;
	uint16_t cw;
	__asm__ volatile("stmxcsr %0; fnstcw %1" : "=m"(mx), "=m"(cw));
	return ((uint32_t)cw << 16) | (mx & 0xffc0u);
}

void arch_emit_ret42(uint8_t *c)
{
	static const uint8_t code[] = { 0xb8, 42, 0, 0, 0, 0xc3 }; /* mov $42, %eax; ret */
	for (unsigned i = 0; i < sizeof(code); i++)
		c[i] = code[i];
}
