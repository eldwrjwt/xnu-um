/*
 * xnu-um: shape B stage B0, claim-on-entry CPU slots (prototype, off by default).
 *
 * Off unless the boot-arg um_shape_b=N (N >= 1) AND a host that fills the um_boot_ext slot fields (XNU_UM_SHAPE_B=1).
 * Off: um_nslots == um_ncpus, um_allow_cpus == 0, every hook below returns today's value.
 *
 * On:
 *   - nslots XNU CPUs are registered (MADT, cpu_data, interrupt stacks, per-CPU allocations sized by
 *     zpercpu_count() == nslots); only the ncpus vCPUs are started (ml_set_max_cpus(ncpus): the cpus= path).
 *   - the guest's hw.ncpu family (host_info basic, commpage, hw.perflevel0.*, cpuid topology) reports the host
 *     allowance, not nslots and not ncpus.
 *   - the host timer thread enters XNU on a free slot >= ncpus every 10 ms and runs a probe callout
 *     (machdep.um.slot shows the census).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _UM_SLOT_H_
#define _UM_SLOT_H_

#include <stdint.h>
#include <stdbool.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

extern uint32_t um_nslots;      /* XNU CPUs registered: um_ncpus when off */
extern uint32_t um_allow_cpus;  /* user-visible CPU count; 0 when off */
extern int      um_shape_b;     /* boot-arg level (0 = off) */

struct um_boot_info;
/* um_hostops.c, right after um_ncpus is set; may raise um_nslots (initializes um_vcpus[] for the slots) */
void     um_slot_attach(const struct um_boot_info *bi);
struct um_slot_ops_b1;
extern const struct um_slot_ops_b1 *um_slot_ops;        /* the host's slot table (um/hostops_b.h), NULL: none */
/* um_ml_cpus_registered (all cpu_data exist): creates the callout thread, registers the host entry */
void     um_slot_cpus_registered(void);
/* the user-visible CPU count: um_allow_cpus when on, else dflt */
static inline uint32_t
um_slot_user_cpus(uint32_t dflt)
{
	return um_allow_cpus != 0 ? um_allow_cpus : dflt;
}
/* cpuid / MSR_CORE_THREAD_COUNT topology: one package of um_nslots threads, so that x86_validate_topology()'s
   packages x threads == real_ncpus (every registered slot) holds; off: um_ncpus */
static inline uint32_t
um_slot_topo_cpus(void)
{
	return um_nslots;
}
/* B1 (um_shape_b >= UM_SHAPE_B1): never-started slots get processor_init + smr_cpu_init right after
   cpu_topology_sort (B1 entry criterion 1); machine_info.max_cpus becomes um_nslots once every vCPU is started, so
   per-CPU tables sized by ml_wait_max_cpus() cover every slot (criterion 2) */
#define UM_SHAPE_B1 2
void     um_slot_topology_init(void);
/* ml_wait_max_cpus() for user-visible consumers (hw.cacheconfig[0], the workqueue constrained limit): the allowance */
uint32_t um_slot_wait_user_cpus(void);
/* a user-visible CPU count capped at the allowance (level >= 2; else x) */
uint64_t um_slot_cap_user(uint64_t x);
/* i386_timer.c wrapper: a timer was put on cpu 0's queue from this slot (level >= 2) */
void     um_slot_timer_note(uint64_t deadline);
/* Mach host_processor_info / host_processors / HOST_CPU_LOAD_INFO: the started processors only (level >= 2) */
uint32_t um_slot_host_processor_count(void);
/* locks.c wrapper (lock_get_timebase in hw_spin_should_keep_spinning): the timebase, and after 5 us of spinning on
   this CPU a host yield (level >= 2, host_yield present, boot-arg um_lock_yield != 0) */
uint64_t um_lock_spin_timebase(void);
int      um_lock_pv_snapshot(char *buf, int len);   /* x86_64/um_lock_pv.c (stage 1b) */
extern uint32_t um_lock_snoop_spins;   /* pauses between spin progress checks (stock LOCK_SNOOP_SPINS 1000) */
/* sysctl machdep.um.slot text */
int      um_slot_snapshot(char *buf, int len);
void     um_slot_selftest(void);

__END_DECLS

#endif
