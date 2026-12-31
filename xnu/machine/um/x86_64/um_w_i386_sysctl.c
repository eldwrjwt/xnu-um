/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B0 PROTOTYPE; DESIGN-B.md §4): unmodified bsd/dev/i386/sysctl.c
 * (machdep.cpu.*) reading a copy of cpuid_info() whose CPU counts (core_count, thread_count, cores_per_package,
 * logical_per_package) are the host allowance when um_shape_b is on, like hw.ncpu. The kernel's own cpuid_info()
 * keeps the 64-slot topology x86_validate_topology needs. Off (um_allow_cpus == 0): cpuid_info() itself.
 * Replaces the bsd/dev/i386 sysctl.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#define cpuid_info um_sysctl_cpuid_info
#include "../../../src/bsd/dev/i386/sysctl.c"
#undef cpuid_info
#include "../um_slot.h"
extern i386_cpu_info_t *cpuid_info(void);

i386_cpu_info_t *
um_sysctl_cpuid_info(void)
{
	static i386_cpu_info_t um_view;
	i386_cpu_info_t *ci = cpuid_info();

	if (__probable(um_allow_cpus == 0)) {
		return ci;
	}
	um_view = *ci;          /* every field constant after boot: concurrent readers copy the same bytes */
	um_view.core_count = um_allow_cpus;
	um_view.thread_count = um_allow_cpus;
	um_view.cpuid_cores_per_package = um_allow_cpus;
	um_view.cpuid_logical_per_package = um_allow_cpus;
	return &um_view;
}
