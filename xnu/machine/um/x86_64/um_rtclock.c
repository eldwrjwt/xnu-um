/*
 * xnu-um x86_64: timer programming on the host one-shot timer (ops->timer_arm).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * x86 XNU abstime is nanoseconds derived from the TSC (rtc_nanotime, also published in the user
 * commpage). The host timer runs on host CLOCK_MONOTONIC ns (ops->now_ns). Deadlines are converted
 * by delta: host_deadline = now_ns() + (deadline_abs - mach_absolute_time()).
 * The rtc_timer ops that replace rtclock_native.c's (deadline timer / lapic one-shot) are planned
 * here; for now this file provides the conversion the virtual TSC_DEADLINE MSR uses.
 */
#include "um_pv.h"
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <i386/cpu_number.h>
#include "../um_private.h"
#include "um_x86.h"

extern uint64_t tscFreq;        /* osfmk/i386/tsc.c */

uint64_t
um_host_now_ns(void)
{
	return um_ops->now_ns();
}

static uint32_t
um_cur_cpu(void)
{
	return um_x86_early_cpu_ready ? (uint32_t)cpu_number() : 0;
}

void
um_timer_arm_abs(uint64_t deadline_abs)
{
	uint32_t cpu = um_cur_cpu();
	uint64_t host_deadline;

	um_vcpus[cpu].timer_deadline_abs = deadline_abs;
	if (deadline_abs == UINT64_MAX || deadline_abs == 0) {
		um_ops->timer_arm(cpu, UINT64_MAX);
		return;
	}
	uint64_t now_abs = mach_absolute_time();
	uint64_t delta = deadline_abs > now_abs ? deadline_abs - now_abs : 0;
	host_deadline = um_ops->now_ns() + delta;
	um_ops->timer_arm(cpu, host_deadline);
}

/* virtual IA32_TSC_DEADLINE write: deadline in TSC ticks, 0 = disarm */
void
um_x86_tsc_deadline_arm(uint64_t tsc_deadline)
{
	uint32_t cpu = um_cur_cpu();

	if (tsc_deadline == 0 || tscFreq == 0) {
		um_ops->timer_arm(cpu, UINT64_MAX);
		return;
	}
	uint64_t now = rdtsc64();
	uint64_t dticks = tsc_deadline > now ? tsc_deadline - now : 0;
	/* ticks -> ns without overflow for deltas up to ~2^64 / 1e9 ticks */
	uint64_t dns = (uint64_t)(((__uint128_t)dticks * 1000000000ull) / tscFreq);
	um_ops->timer_arm(cpu, um_ops->now_ns() + dns);
}
