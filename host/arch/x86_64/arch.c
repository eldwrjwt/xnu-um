/*
 * xnu-um host runtime, x86_64 arch layer: IRQ context redirection, traps and faults.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "os.h"
#include "runtime_int.h"
#include <cpuid.h>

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

uint64_t um_arch_uc_pc(void *uc)
{
	struct os_regs r;
	os_context_get(uc, &r);
	return r.rip;
}
uint64_t um_arch_uc_sp(void *uc)
{
	struct os_regs r;
	os_context_get(uc, &r);
	return r.rsp;
}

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

int um_arch_iret(void *uc) { (void)uc; return -1; } /* not used on x86_64 */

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
