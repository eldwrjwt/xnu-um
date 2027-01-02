/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * x86_64, what goes another way on each system: the gs base, entering the trampolines of irq.S, and the register dump. */
#define _GNU_SOURCE
#include "os.h"
#include "runtime_int.h"
#include <asm/prctl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

/* XNU_UM_GSBASE_INSN=1 and FSGSBASE (AT_HWCAP2 bit 1): wrgsbase instead of arch_prctl (557 ns -> 6 ns here) */
static int gsb_mode = -1;   /* -1 = not decided yet, 0 = arch_prctl, 1 = wrgsbase */
int64_t um_arch_set_cpu_base(uint64_t base)
{
	int m = __atomic_load_n(&gsb_mode, __ATOMIC_RELAXED);
	if (__builtin_expect(m < 0, 0)) {
		const char *e = getenv("XNU_UM_GSBASE_INSN");
		m = e && e[0] == '1' && ((getauxval(AT_HWCAP2) >> 1) & 1) ? 1 : 0;
		__atomic_store_n(&gsb_mode, m, __ATOMIC_RELAXED);
	}
	if (m) {
		__asm__ volatile("wrgsbase %0" :: "r"(base) : "memory");
		return 0;
	}
	return syscall(SYS_arch_prctl, ARCH_SET_GS, base) ? -UM_DARWIN_EINVAL : 0;
}

extern void um_irq_tramp(void);
extern void um_kfault_tramp(void);
extern void um_ktrap_tramp(void);

void um_arch_redirect_irq(void *uc)
{
	struct os_regs r;
	os_context_get(uc, &r);
	/* emulate "call um_irq_tramp" below the 128-byte red zone; the trampoline returns with ret $128 */
	r.rsp -= 128 + 8;
	*(uint64_t *)r.rsp = r.rip;
	r.rip = (uintptr_t)um_irq_tramp;
	os_context_set(uc, &r);
}

/* emulate "call tramp" 128 bytes below the interrupted rsp, with three values above the return slot: [sp] =
   interrupted rip, [sp+8] to [sp+24] a, b, c. The trampoline returns with "ret $152", i.e. to the interrupted rip (or
   the one that was put there) with rsp as interrupted. */
static int redirect(os_context *uc, void (*tramp)(void), uint64_t a, uint64_t b, uint64_t c)
{
	struct os_regs r;
	os_context_get(uc, &r);
	const uint64_t fr[4] = { r.rip, a, b, c };
	r.rsp -= 128 + sizeof(fr);
	if (um_safe_write(r.rsp, fr, sizeof(fr))) /* unmapped kernel stack: no upcall possible */
		return -1;
	r.rip = (uintptr_t)tramp;
	os_context_set(uc, &r);
	return 0;
}
int um_arch_redirect_kfault(void *uc, uint64_t addr, uint32_t access, uint64_t pc)
{
	return redirect(uc, um_kfault_tramp, addr, access, pc);
}
int um_arch_redirect_ktrap(void *uc, uint32_t trapno) { return redirect(uc, um_ktrap_tramp, trapno, 0, 0); }

void um_arch_dump(void *vuc)
{
	ucontext_t *uc = vuc;
	greg_t *g = uc->uc_mcontext.gregs;
	static const struct { const char *n; int i; } r[] = {
		{"rax", REG_RAX}, {"rbx", REG_RBX}, {"rcx", REG_RCX}, {"rdx", REG_RDX}, {"rsi", REG_RSI},
		{"rdi", REG_RDI}, {"rbp", REG_RBP}, {"rsp", REG_RSP}, {"r8", REG_R8}, {"r9", REG_R9},
		{"r10", REG_R10}, {"r11", REG_R11}, {"r12", REG_R12}, {"r13", REG_R13}, {"r14", REG_R14},
		{"r15", REG_R15}, {"rip", REG_RIP}, {"efl", REG_EFL}, {"err", REG_ERR}, {"trapno", REG_TRAPNO},
	};
	char buf[1024];
	int n = 0;
	for (unsigned i = 0; i < sizeof(r) / sizeof(r[0]); i++)
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%6s %016llx%s", r[i].n, (unsigned long long)g[r[i].i],
		              (i % 4 == 3) ? "\n" : "  ");
	uint64_t gs = 0;
	syscall(SYS_arch_prctl, ARCH_GET_GS, &gs);
	n += snprintf(buf + n, sizeof(buf) - (size_t)n, "    gs_base %016llx  cr2 %016llx\n", (unsigned long long)gs,
	              (unsigned long long)g[REG_CR2]);
	write(2, buf, (size_t)n);
}
