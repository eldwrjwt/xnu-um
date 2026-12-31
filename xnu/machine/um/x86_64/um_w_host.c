/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B0 PROTOTYPE; DESIGN-B.md §4): unmodified osfmk/kern/host.c
 * with host_info renamed to the stock helper, and a host_info that, with um_shape_b on (um_slot.c), reports the host
 * allowance in HOST_BASIC_INFO (max_cpus, avail_cpus, logical/physical_cpu[_max]): what sysctl hw.ncpu /
 * hw.activecpu / hw.logicalcpu / hw.physicalcpu (bsd/kern/kern_mib.c) and Mach host_info callers see. The scheduler's
 * own counts (processor_avail_count, machine_info) are untouched. Off (um_allow_cpus == 0): the stock function plus
 * one test. Replaces host.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: host.o_CWARNFLAGS_ADD += -Wno-cast-align -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wcast-align"
#pragma clang diagnostic ignored "-Wsign-conversion"
#include "um_pv.h"
#include <kern/processor.h>     /* declares processor_count before the macro below exists */
#include "../um_slot.h"
/* B1 (level >= 2): host_processors / host_processor_info / HOST_CPU_LOAD_INFO cover the started processors only;
   the slots' processor_t exist (criterion 1) but userland's per-CPU views match hw.ncpu's world */
#define processor_count um_slot_host_processor_count()
#define host_info um_host_info_stock
#include "../../../src/osfmk/kern/host.c"
#undef processor_count
#undef host_info
#include "../um_slot.h"

kern_return_t host_info(host_t host, host_flavor_t flavor, host_info_t info, mach_msg_type_number_t *count);

kern_return_t
host_info(host_t host, host_flavor_t flavor, host_info_t info, mach_msg_type_number_t *count)
{
	kern_return_t kr = um_host_info_stock(host, flavor, info, count);

	if (__improbable(um_allow_cpus != 0) && kr == KERN_SUCCESS && flavor == HOST_BASIC_INFO) {
		host_basic_info_t bi = (host_basic_info_t)info;
		const integer_t a = (integer_t)um_allow_cpus;

		bi->max_cpus = a;
		bi->avail_cpus = a;
		if (*count >= HOST_BASIC_INFO_COUNT) {
			bi->physical_cpu = a;
			bi->physical_cpu_max = a;
			bi->logical_cpu = a;
			bi->logical_cpu_max = a;
		}
	}
	return kr;
}
