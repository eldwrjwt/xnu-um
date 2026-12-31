/*
 * xnu-um x86_64: x2APIC register model (pure logic, kernel + host tests).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The stock osfmk/i386/lapic_native.c runs in x2APIC mode (APIC_BASE reports EXTENDED, base 0) and
 * accesses the local APIC through MSRs 0x800 + (MMIO offset >> 4). um_cpuregs.c routes those MSRs
 * here. Effects are returned as actions for the caller to apply with host ops:
 *   timer: one-shot deadline in bus ticks (initial count * divisor) -> ops->timer_arm,
 *   ICR:   IPI/NMI to a set of vCPUs -> ops->cpu_kick(cpu, UM_IRQ_IPI).
 * APIC id = vCPU index. Unknown registers read 0 and ignore writes.
 */
#ifndef _UM_X2APIC_CORE_H_
#define _UM_X2APIC_CORE_H_

#include <stdint.h>
#include <stdbool.h>

#define UM_X2APIC_MSR_BASE   0x800u
#define UM_X2APIC_MSR_END    0x8ffu
/* register index = MSR - 0x800 (= MMIO offset >> 4) */
#define UM_X2_ID        0x02u
#define UM_X2_VERSION   0x03u
#define UM_X2_TPR       0x08u
#define UM_X2_PPR       0x0Au
#define UM_X2_EOI       0x0Bu
#define UM_X2_LDR       0x0Du
#define UM_X2_SVR       0x0Fu
#define UM_X2_ISR0      0x10u
#define UM_X2_TMR0      0x18u
#define UM_X2_IRR0      0x20u
#define UM_X2_ESR       0x28u
#define UM_X2_LVT_CMCI  0x2Fu
#define UM_X2_ICR       0x30u
#define UM_X2_LVT_TIMER 0x32u
#define UM_X2_LVT_THERM 0x33u
#define UM_X2_LVT_PERF  0x34u
#define UM_X2_LVT_LINT0 0x35u
#define UM_X2_LVT_LINT1 0x36u
#define UM_X2_LVT_ERROR 0x37u
#define UM_X2_TIMER_ICR 0x38u
#define UM_X2_TIMER_CCR 0x39u
#define UM_X2_TIMER_DCR 0x3Eu
#define UM_X2_SELF_IPI  0x3Fu

#define UM_X2_VERSION_VALUE  0x00050014u   /* version 0x14, 6 LVT entries (max LVT index 5) */
#define UM_X2_LVT_MASKED     (1u << 16)
#define UM_X2_LVT_PERIODIC   (1u << 17)

struct um_x2apic {
	uint32_t id;
	uint32_t tpr, svr, esr;
	uint32_t lvt[8];            /* CMCI(0) TIMER(1) THERM(2) PERF(3) LINT0(4) LINT1(5) ERROR(6) */
	uint32_t timer_icr, timer_dcr;
	uint64_t timer_start_ticks; /* bus ticks (caller's clock) at arming */
	uint64_t icr;               /* last ICR value (delivery status always idle) */
};

enum um_x2_action_kind { UM_X2_NONE = 0, UM_X2_TIMER_ARM, UM_X2_TIMER_CANCEL, UM_X2_IPI };

struct um_x2_action {
	uint32_t kind;
	uint64_t timer_ticks;       /* UM_X2_TIMER_ARM: bus ticks from now */
	/* UM_X2_IPI: targets */
	uint32_t shorthand;         /* 0 dest field, 1 self, 2 all incl self, 3 all excl self */
	uint32_t dest;              /* x2APIC id when shorthand == 0 (0xffffffff = broadcast) */
	uint32_t vector;
	uint32_t delivery;          /* 0 fixed, 4 NMI, 5 INIT, 6 SIPI ... */
};

static inline int
um_x2_lvt_slot(uint32_t reg)
{
	if (reg == UM_X2_LVT_CMCI) {
		return 0;
	}
	if (reg >= UM_X2_LVT_TIMER && reg <= UM_X2_LVT_ERROR) {
		return 1 + (int)(reg - UM_X2_LVT_TIMER);
	}
	return -1;
}

/* divide configuration register -> divisor (Intel SDM 10.5.4: bits 0,1,3) */
static inline uint32_t
um_x2_divisor(uint32_t dcr)
{
	uint32_t v = (dcr & 3u) | ((dcr >> 1) & 4u);
	return v == 7u ? 1u : (2u << v);
}

static inline uint32_t
um_x2_ldr(uint32_t id)
{
	return ((id >> 4) << 16) | (1u << (id & 15u));
}

static inline void
um_x2apic_reset(struct um_x2apic *a, uint32_t id)
{
	*a = (struct um_x2apic){ .id = id, .svr = 0xffu };
	for (int i = 0; i < 8; i++) {
		a->lvt[i] = UM_X2_LVT_MASKED;
	}
}

static inline uint64_t
um_x2apic_read(const struct um_x2apic *a, uint32_t reg, uint64_t now_ticks)
{
	int s;
	switch (reg) {
	case UM_X2_ID: return a->id;
	case UM_X2_VERSION: return UM_X2_VERSION_VALUE;
	case UM_X2_TPR: return a->tpr;
	case UM_X2_PPR: return a->tpr & 0xf0u;
	case UM_X2_LDR: return um_x2_ldr(a->id);
	case UM_X2_SVR: return a->svr;
	case UM_X2_ESR: return a->esr;
	case UM_X2_ICR: return a->icr & ~(1ull << 12);   /* delivery status: idle */
	case UM_X2_TIMER_ICR: return a->timer_icr;
	case UM_X2_TIMER_DCR: return a->timer_dcr;
	case UM_X2_TIMER_CCR: {
		if (a->timer_icr == 0) {
			return 0;
		}
		uint64_t div = um_x2_divisor(a->timer_dcr);
		uint64_t el = (now_ticks - a->timer_start_ticks) / div;
		return el >= a->timer_icr ? 0 : a->timer_icr - el;
	}
	default:
		s = um_x2_lvt_slot(reg);
		return s >= 0 ? a->lvt[s] : 0;
	}
}

static inline struct um_x2_action
um_x2apic_write(struct um_x2apic *a, uint32_t reg, uint64_t val, uint64_t now_ticks)
{
	struct um_x2_action act = { .kind = UM_X2_NONE };
	int s;

	switch (reg) {
	case UM_X2_TPR: a->tpr = (uint32_t)val & 0xffu; break;
	case UM_X2_SVR: a->svr = (uint32_t)val; break;
	case UM_X2_ESR: a->esr = 0; break;
	case UM_X2_EOI: break;
	case UM_X2_TIMER_DCR: a->timer_dcr = (uint32_t)val & 0xbu; break;
	case UM_X2_TIMER_ICR:
		a->timer_icr = (uint32_t)val;
		a->timer_start_ticks = now_ticks;
		if (a->timer_icr == 0 || (a->lvt[1] & UM_X2_LVT_MASKED)) {
			act.kind = UM_X2_TIMER_CANCEL;
		} else {
			act.kind = UM_X2_TIMER_ARM;
			act.timer_ticks = (uint64_t)a->timer_icr * um_x2_divisor(a->timer_dcr);
		}
		break;
	case UM_X2_ICR:
		a->icr = val;
		act.kind = UM_X2_IPI;
		act.vector = (uint32_t)val & 0xffu;
		act.delivery = ((uint32_t)val >> 8) & 7u;
		act.shorthand = ((uint32_t)val >> 18) & 3u;
		act.dest = (uint32_t)(val >> 32);
		break;
	case UM_X2_SELF_IPI:
		act.kind = UM_X2_IPI;
		act.vector = (uint32_t)val & 0xffu;
		act.shorthand = 1;
		break;
	default:
		s = um_x2_lvt_slot(reg);
		if (s >= 0) {
			a->lvt[s] = (uint32_t)val;
			if (s == 1 && (val & UM_X2_LVT_MASKED)) {
				act.kind = UM_X2_TIMER_CANCEL;
			}
		}
		break;
	}
	return act;
}

/* does an IPI action target vCPU 'cpu' (sender 'self')? */
static inline bool
um_x2_ipi_targets(const struct um_x2_action *act, uint32_t self, uint32_t cpu)
{
	switch (act->shorthand) {
	case 1: return cpu == self;
	case 2: return true;
	case 3: return cpu != self;
	default: return act->dest == 0xffffffffu || act->dest == cpu;
	}
}

#endif /* _UM_X2APIC_CORE_H_ */
