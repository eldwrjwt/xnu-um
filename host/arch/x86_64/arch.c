/*
 * xnu-um host runtime, x86_64 arch layer: IRQ context redirection, gs base, register dumps.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <sys/auxv.h>
#include "runtime_int.h"
#include <asm/prctl.h>
#include <cpuid.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern void um_irq_tramp(void);
extern void um_kfault_tramp(void);
extern void um_ktrap_tramp(void);
/* read by irq.S */
uint64_t um_xsave_size = 512;
uint64_t um_xsave_mask_lo = 0, um_xsave_mask_hi = 0;
int um_use_xsave = 0;

void um_arch_init(void)
{
	unsigned a, b, c, d;
	if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 27))) /* OSXSAVE */
		return;
	uint32_t lo, hi;
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	uint64_t xcr0 = ((uint64_t)hi << 32) | lo;
	xcr0 &= ~((1ull << 17) | (1ull << 18)); /* never save AMX tile state on kernel stacks */
	uint64_t size = 576;                     /* legacy area + xsave header */
	for (unsigned i = 2; i < 63; i++) {
		if (!(xcr0 & (1ull << i)))
			continue;
		__cpuid_count(0xd, i, a, b, c, d);   /* eax = size, ebx = offset */
		if ((uint64_t)a + b > size)
			size = (uint64_t)a + b;
	}
	um_xsave_size = (size + 63) & ~63ull;
	um_xsave_mask_lo = (uint32_t)xcr0;
	um_xsave_mask_hi = (uint32_t)(xcr0 >> 32);
	um_use_xsave = 1;
}

uint64_t um_arch_uc_pc(void *uc) { return (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP]; }
uint64_t um_arch_uc_sp(void *uc) { return (uint64_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RSP]; }

void um_arch_redirect_irq(void *vuc)
{
	ucontext_t *uc = vuc;
	greg_t *g = uc->uc_mcontext.gregs;
	/* emulate "call um_irq_tramp" below the 128-byte red zone; the trampoline returns with ret $128 */
	uint64_t sp = (uint64_t)g[REG_RSP] - 128 - 8;
	*(uint64_t *)sp = (uint64_t)g[REG_RIP];
	g[REG_RSP] = (greg_t)sp;
	g[REG_RIP] = (greg_t)(uintptr_t)um_irq_tramp;
}

int um_arch_iret(void *uc) { (void)uc; return -1; } /* not used on x86_64 */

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

/* P-M6: emulate "call um_kfault_tramp" 128 bytes below the interrupted rsp, with the three arguments
   stored above the return slot: [sp] = interrupted rip, [sp+8] addr, [sp+16] access, [sp+24] pc.
   The trampoline returns with "ret $152", i.e. to the faulting instruction with rsp as interrupted. */
int um_arch_redirect_kfault(void *vuc, uint64_t addr, uint32_t access, uint64_t pc)
{
	greg_t *g = ((ucontext_t *)vuc)->uc_mcontext.gregs;
	uint64_t sp = (uint64_t)g[REG_RSP] - 128 - 32;
	uint64_t fr[4] = { (uint64_t)g[REG_RIP], addr, access, pc };
	if (um_safe_write(sp, fr, sizeof(fr))) /* unmapped kernel stack: no upcall possible */
		return -1;
	g[REG_RSP] = (greg_t)sp;
	g[REG_RIP] = (greg_t)(uintptr_t)um_kfault_tramp;
	return 0;
}

/* P-M9: same frame shape as kfault: [sp] = interrupted rip, [sp+8] = trapno; um_ktrap_tramp returns with
   "ret $152" to the (possibly updated) rip with rsp as interrupted. */
int um_arch_redirect_ktrap(void *vuc, uint32_t trapno)
{
	greg_t *g = ((ucontext_t *)vuc)->uc_mcontext.gregs;
	uint64_t sp = (uint64_t)g[REG_RSP] - 128 - 32;
	uint64_t fr[4] = { (uint64_t)g[REG_RIP], trapno, 0, 0 };
	if (um_safe_write(sp, fr, sizeof(fr)))
		return -1;
	g[REG_RSP] = (greg_t)sp;
	g[REG_RIP] = (greg_t)(uintptr_t)um_ktrap_tramp;
	return 0;
}

/* SAVE_ALL frame (irq.S): 0 r15, 1 r14, 2 r13, 3 r12, 4 r11, 5 r10, 6 r9, 7 r8, 8 rdi, 9 rsi, 10 rbp, 11 rbx,
   12 rdx, 13 rcx, 14 rax, 15 rflags, 16 return rip; interrupted rsp = &save[16] + 160 */
void um_arch_ktrap_to_uregs(const uint64_t *save, struct um_uregs *r)
{
	r->r15 = save[0]; r->r14 = save[1]; r->r13 = save[2]; r->r12 = save[3];
	r->r11 = save[4]; r->r10 = save[5]; r->r9 = save[6]; r->r8 = save[7];
	r->rdi = save[8]; r->rsi = save[9]; r->rbp = save[10]; r->rbx = save[11];
	r->rdx = save[12]; r->rcx = save[13]; r->rax = save[14]; r->rflags = save[15];
	r->rip = save[16];
	r->rsp = (uint64_t)(uintptr_t)&save[16] + 160;
	r->cs = 0x08;            /* kernel mode (RPL 0) */
	r->xsave_size = 0;       /* FP state stays live in the trampoline's XSAVE area, not passed */
}

/* rsp cannot move (the trampoline returns on the interrupted stack); everything else is taken back */
void um_arch_ktrap_from_uregs(uint64_t *save, const struct um_uregs *r)
{
	save[0] = r->r15; save[1] = r->r14; save[2] = r->r13; save[3] = r->r12;
	save[4] = r->r11; save[5] = r->r10; save[6] = r->r9; save[7] = r->r8;
	save[8] = r->rdi; save[9] = r->rsi; save[10] = r->rbp; save[11] = r->rbx;
	save[12] = r->rdx; save[13] = r->rcx; save[14] = r->rax;
	save[15] = (save[15] & ~0xcd5ull) | (r->rflags & 0xcd5ull); /* arithmetic flags + DF only */
	save[16] = r->rip;
}

/* um_kfault_tramp has the same frame shape as um_ktrap_tramp ("ret $152") */
void um_arch_kfault_to_uregs(const uint64_t *save, struct um_uregs *r)
{
	um_arch_ktrap_to_uregs(save, r);
}

/* GPRs, rip and the arithmetic flags + DF go back; rsp cannot move (the trampoline returns with ret on the
   interrupted stack), so a changed rsp is refused before anything is written */
int um_arch_kfault_from_uregs(uint64_t *save, const struct um_uregs *r)
{
	if (r->rsp != (uint64_t)(uintptr_t)&save[16] + 160)
		return -1;
	um_arch_ktrap_from_uregs(save, r);
	return 0;
}

uint64_t um_arch_ktrap_pc(const uint64_t *save, uint32_t trapno)
{
	(void)trapno;
	return save[16];         /* the pc the signal reported (int3: the byte after it) */
}

void um_arch_ktrap_refault(uint64_t *save, uint32_t trapno)
{
	if (trapno == 3)
		save[16] -= 1;       /* back onto the int3 so it traps again */
}

/* #PF error code: bit 1 = write, bit 4 = instruction fetch */
uint32_t um_arch_fault_access(void *vuc, void *si)
{
	(void)si;
	uint64_t err = (uint64_t)((ucontext_t *)vuc)->uc_mcontext.gregs[REG_ERR];
	if (err & 0x10)
		return UM_PROT_EXEC;
	return (err & 0x2) ? UM_PROT_WRITE : UM_PROT_READ;
}
