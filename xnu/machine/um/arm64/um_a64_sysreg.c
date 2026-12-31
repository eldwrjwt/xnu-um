/*
 * xnu-um arm64: system registers of the EL0 kernel (the back end of um_pv_a64.h) and the soft interrupt mask.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * DAIF is um_cpu_shared.irq_enabled of the calling vCPU (the word the host checks before it delivers an
 * interrupt; unmasking drains what arrived meanwhile through ops->irq_poll). The vCPU is the current thread's
 * cpu_number, read with the thread's preemption count raised so the thread cannot migrate between reading the
 * vCPU and writing its mask (before the first machine_set_current_thread there is no thread: vCPU 0).
 * The virtual timer is the host's per-vCPU one-shot (ops->timer_arm): CNTV_TVAL_EL0 = ticks from now,
 * armed while CNTV_CTL_EL0 is ENABLE and not IMASKED.
 */
#include "um_a64.h"
#include <mach/mach_types.h>
#include <kern/thread.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm64/proc_reg.h>
#include "../um_private.h"

static struct {
	uint64_t cntv_ctl, cntv_cval;    /* cval: absolute CNTVCT deadline of the last TVAL write */
} um_a64_vtimer[UM_MAX_CPUS];

static uint64_t um_a64_pan = 1, um_a64_cntkctl, um_a64_csselr, um_a64_cpacr = CPACR_FPEN_ENABLE;
static uint64_t um_a64_cntfrq_hz;

__attribute__((noreturn)) static void
um_a64_sr_fatal(const char *what, const char *reg)
{
	um_early_puts("xnu-um: arm64: ");
	um_early_puts(what);
	um_early_puts(" of system register ");
	um_early_puts(reg);
	um_early_puts(" (EL1-only, no um emulation)\n");
	um_fatal("xnu-um: unemulated system register access");
}

/* ---- soft interrupt mask ---- */

/* vCPU of the caller, with the thread pinned (preemption count raised) until um_a64_cpu_unpin */
static inline uint32_t
um_a64_cpu_pin(thread_t *tp)
{
	thread_t t = current_thread();

	*tp = t;
	if (t == THREAD_NULL) {
		return 0;
	}
	t->machine.preemption_count++;
	__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
	return t->machine.cpu_number;
}

static inline void
um_a64_cpu_unpin(thread_t t)
{
	if (t != THREAD_NULL) {
		__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
		t->machine.preemption_count--;
	}
}

uintptr_t
um_a64_exception_stack_pointer(void)
{
	thread_t t = current_thread();
	return t == THREAD_NULL || t->machine.CpuDatap == NULL ? 0 : t->machine.CpuDatap->excepstack_top;
}

uint32_t
um_a64_cpu(void)
{
	thread_t t = current_thread();
	return t == THREAD_NULL ? 0 : t->machine.cpu_number;
}

bool
um_irq_enabled(void)
{
	thread_t t;
	uint32_t cpu = um_a64_cpu_pin(&t);
	struct um_cpu_shared *sh = um_vcpus[cpu].sh;
	bool on = sh != NULL && sh->irq_enabled != 0;

	um_a64_cpu_unpin(t);
	return on;
}

bool
um_irq_set_enabled(bool enable)
{
	thread_t t;
	uint32_t cpu = um_a64_cpu_pin(&t);
	struct um_cpu_shared *sh = um_vcpus[cpu].sh;
	bool old = false;

	if (sh != NULL) {
		old = sh->irq_enabled != 0;
		if (enable) {
			__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
			sh->irq_enabled = 1;
			__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
			/* lines that arrived while masked: the host only set pending bits */
			if (sh->pending != 0 && um_a64_irq_ready) {
				um_ops->irq_poll(cpu);
			}
		} else {
			sh->irq_enabled = 0;
			__c11_atomic_signal_fence(__ATOMIC_SEQ_CST);
		}
	}
	um_a64_cpu_unpin(t);
	return old;
}

uint64_t
um_a64_daif_rd(void)
{
	return DAIF_DEBUGF | (um_irq_enabled() ? 0 : DAIF_STANDARD_DISABLE);
}

void
um_a64_daif_set(uint64_t daifsc)
{
	if (daifsc & DAIFSC_IRQF) {
		(void)um_irq_set_enabled(false);
	}
}

void
um_a64_daif_clr(uint64_t daifsc)
{
	if (daifsc & DAIFSC_IRQF) {
		(void)um_irq_set_enabled(true);
	}
}

void
um_a64_daif_wr(uint64_t daif)
{
	(void)um_irq_set_enabled((daif & DAIF_IRQF) == 0);
}

/* ---- virtual timer -> host timer ---- */

uint64_t
um_a64_cntfrq(void)
{
	if (um_a64_cntfrq_hz == 0) {
		uint64_t f;
		__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r" (f));
		um_a64_cntfrq_hz = f != 0 ? f : 24000000;
	}
	return um_a64_cntfrq_hz;
}

static void
um_a64_vtimer_program(uint32_t cpu)
{
	uint64_t ctl = um_a64_vtimer[cpu].cntv_ctl;

	if (!(ctl & CNTV_CTL_EL0_ENABLE) || (ctl & CNTV_CTL_EL0_IMASKED)) {
		um_ops->timer_arm(cpu, UINT64_MAX);
		return;
	}
	uint64_t now = um_a64_cntvct(), cval = um_a64_vtimer[cpu].cntv_cval;
	uint64_t ticks = cval > now ? cval - now : 0, f = um_a64_cntfrq();
	/* ticks -> ns without overflow for any 32-bit TVAL and any frequency up to 4 GHz */
	uint64_t ns = (ticks / f) * 1000000000ull + ((ticks % f) * 1000000000ull) / f;
	um_ops->timer_arm(cpu, um_ops->now_ns() + ns);
}

/* ---- the generic paths ---- */

#define EQ(a) (__builtin_strcmp(reg, (a)) == 0)
#define MRS_REAL(name) do { uint64_t v_; __asm__ volatile ("mrs %0, " name : "=r" (v_)); return v_; } while (0)

uint64_t
um_a64_sr_rd(const char *reg)
{
	/* EL0-readable on Linux: CNTFRQ, and the ID registers the kernel emulates for EL0 (HWCAP_CPUID) */
	if (EQ("CNTFRQ_EL0")) {
		return um_a64_cntfrq();
	}
	if (EQ("MIDR_EL1")) {
		MRS_REAL("MIDR_EL1");
	}
	if (EQ("ID_AA64PFR0_EL1")) {
		MRS_REAL("ID_AA64PFR0_EL1");
	}
	if (EQ("ID_AA64PFR1_EL1")) {
		MRS_REAL("ID_AA64PFR1_EL1");
	}
	if (EQ("ID_AA64ISAR0_EL1")) {
		MRS_REAL("ID_AA64ISAR0_EL1");
	}
	if (EQ("ID_AA64ISAR1_EL1")) {
		MRS_REAL("ID_AA64ISAR1_EL1");
	}
	if (EQ("ID_AA64ISAR2_EL1")) {
		MRS_REAL("ID_AA64ISAR2_EL1");
	}
	if (EQ("ID_AA64MMFR0_EL1")) {
		MRS_REAL("ID_AA64MMFR0_EL1");
	}
	if (EQ("ID_AA64MMFR1_EL1")) {
		MRS_REAL("ID_AA64MMFR1_EL1");
	}
	if (EQ("ID_AA64MMFR2_EL1")) {
		MRS_REAL("ID_AA64MMFR2_EL1");
	}
	if (EQ("ID_AA64DFR0_EL1")) {
		MRS_REAL("ID_AA64DFR0_EL1");
	}
	/* identity of the vCPU: Aff0 = vCPU index (the device tree's /cpus/cpuN reg), one cluster */
	if (EQ("MPIDR_EL1")) {
		return (1ull << 31) | um_a64_cpu();
	}
	if (EQ("TPIDR_EL0") || EQ("TPIDRRO_EL0") || EQ("CONTEXTIDR_EL1")) {
		return 0;
	}
	if (EQ("TPIDR_EL1")) {
		return (uint64_t)(uintptr_t)current_thread();
	}
	if (EQ("ISR_EL1")) {
		struct um_cpu_shared *sh = um_vcpus[um_a64_cpu()].sh;
		return sh != NULL && sh->pending != 0 ? (1u << 7) : 0;   /* ISR_EL1.I */
	}
	if (EQ("CNTV_CTL_EL0") || EQ("S3_1_C15_C0_5")) {
		uint32_t cpu = um_a64_cpu();
		uint64_t ctl = um_a64_vtimer[cpu].cntv_ctl & (CNTV_CTL_EL0_ENABLE | CNTV_CTL_EL0_IMASKED);
		if ((ctl & CNTV_CTL_EL0_ENABLE) && um_a64_cntvct() >= um_a64_vtimer[cpu].cntv_cval) {
			ctl |= CNTV_CTL_EL0_ISTATUS;
		}
		return ctl;
	}
	if (EQ("CNTV_TVAL_EL0") || EQ("S3_1_C15_C15_4")) {
		return (uint64_t)(int64_t)(int32_t)(um_a64_vtimer[um_a64_cpu()].cntv_cval - um_a64_cntvct());
	}
	if (EQ("CNTKCTL_EL1") || EQ("S3_4_C15_C9_6")) {
		return um_a64_cntkctl;
	}
	if (EQ("PAN") || EQ("pan")) {
		return um_a64_pan ? (1ull << 22) : 0;
	}
	if (EQ("CPACR_EL1")) {
		return um_a64_cpacr;
	}
	/* caches as the device tree describes them: L1 I+D, L2 unified, 64-byte lines */
	if (EQ("CLIDR_EL1")) {
		return (2ull << 24) | (4ull << 3) | 3ull;                  /* LoC 2, L2 unified, L1 separate */
	}
	if (EQ("CCSIDR_EL1")) {
		uint64_t l2 = (um_a64_csselr >> 1) & 7;
		/* LineSize 2 (64 B), L1 4-way x 256 sets (64 KiB), L2 8-way x 2048 sets (1 MiB) */
		return l2 ? ((2047ull << 13) | (7ull << 3) | 2) : ((255ull << 13) | (3ull << 3) | 2);
	}
	/* MMU / control registers: the host owns translation; no stock code that reads these may depend on them */
	if (EQ("SCTLR_EL1") || EQ("TCR_EL1") || EQ("TTBR0_EL1") || EQ("TTBR1_EL1") || EQ("MAIR_EL1") ||
	    EQ("ACTLR_EL1") || EQ("AIDR_EL1") || EQ("VBAR_EL1")) {
		return 0;
	}
	um_a64_sr_fatal("read", reg);
}

void
um_a64_sr_wr(const char *reg, uint64_t val)
{
	/* the host TLS pointer and the EL0-read-only TSD register: the user values are user thread state */
	if (EQ("TPIDR_EL0") || EQ("TPIDRRO_EL0") || EQ("CONTEXTIDR_EL1")) {
		return;
	}
	if (EQ("CNTV_CTL_EL0") || EQ("S3_1_C15_C0_5")) {
		uint32_t cpu = um_a64_cpu();
		um_a64_vtimer[cpu].cntv_ctl = val & (CNTV_CTL_EL0_ENABLE | CNTV_CTL_EL0_IMASKED);
		um_a64_vtimer_program(cpu);
		return;
	}
	if (EQ("CNTV_TVAL_EL0") || EQ("S3_1_C15_C15_4")) {
		uint32_t cpu = um_a64_cpu();
		um_a64_vtimer[cpu].cntv_cval = um_a64_cntvct() + (uint64_t)(int64_t)(int32_t)val;
		um_a64_vtimer_program(cpu);
		return;
	}
	if (EQ("CNTKCTL_EL1") || EQ("S3_4_C15_C9_6")) {
		um_a64_cntkctl = val;
		return;
	}
	/* the physical timers stay off (masked is the only value stock code writes) */
	if (EQ("CNTP_CTL_EL0") || EQ("S3_1_C15_C13_4")) {
		return;
	}
	if (EQ("PAN") || EQ("pan")) {
		um_a64_pan = val != 0;
		return;
	}
	if (EQ("CPACR_EL1")) {
		um_a64_cpacr = val;
		return;
	}
	if (EQ("CSSELR_EL1")) {
		um_a64_csselr = val;
		return;
	}
	um_a64_sr_fatal("write", reg);
}
