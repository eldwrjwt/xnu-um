/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * x86_64 on Windows, in place of arch/x86_64/linux.c: this CPU's pointer, entering the trampolines of irq.S, and the
 * register dump. */
#include "win.h"
#include "runtime_int.h"
#include "teb.h"
#include <stdio.h>

_Static_assert(TEB_SLOT(SLOT_THIS_CPU) == UM_THIS_CPU_SLOT, "the kernel looks there");

static void slot(unsigned n, uint64_t v) { __writegsqword(TEB_SLOT(n), v); }

int64_t um_arch_set_cpu_base(uint64_t base)
{
	slot(SLOT_THIS_CPU, base);
	return 0;
}

void um_win_irq(void);
void um_win_kfault(void);
void um_win_ktrap(void);
/* The thread goes on in fn (entry.S), which finds where it was, and a, b, c. */
static int redirect(os_context *c, void (*fn)(void), uint64_t v1, uint64_t v2, uint64_t v3)
{
	struct os_regs r;
	os_context_get(c, &r);
	slot(SLOT_V0, r.rip);
	slot(SLOT_V1, v1);
	slot(SLOT_V2, v2);
	slot(SLOT_V3, v3);
	r.rsp -= 128;
	r.rip = (uintptr_t)fn;
	os_context_set(c, &r);
	return 0;
}
void um_arch_redirect_irq(void *uc) { redirect(uc, um_win_irq, 0, 0, 0); }
int um_arch_redirect_kfault(void *uc, uint64_t addr, uint32_t access, uint64_t pc)
{
	return redirect(uc, um_win_kfault, addr, access, pc);
}
int um_arch_redirect_ktrap(void *uc, uint32_t trapno) { return redirect(uc, um_win_ktrap, trapno, 0, 0); }

void um_arch_dump(void *uc)
{
	static const char *const n[] = { "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "rdi", "rsi", "rbp", "rbx",
	                                 "rdx", "rax", "rcx", "rsp", "rip", "efl" };
	union { struct os_regs r; uint64_t v[sizeof(struct os_regs) / 8]; } u;
	char b[1024];
	int k = 0;
	os_context_get(uc, &u.r);
	for (unsigned i = 0; i < sizeof(n) / sizeof(*n); i++)
		k += snprintf(b + k, sizeof(b) - (size_t)k, "%6s %016llx%s", n[i], (unsigned long long)u.v[i],
		              i % 4 == 3 ? "\n" : "  ");
	k += snprintf(b + k, sizeof(b) - (size_t)k, "\n   cpu %016llx\n", __readgsqword(TEB_SLOT(SLOT_THIS_CPU)));
	os_say(b, (uint64_t)k);
}
