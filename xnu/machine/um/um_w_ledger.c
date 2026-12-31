/*
 * xnu-um wrapper TU (scratch nthreads, shape B PROTOTYPE): unmodified osfmk/kern/ledger.c, except that a slot (a
 * borrowed XNU CPU in [um_ncpus, um_nslots) whose processor is never started) never keeps a ledger tab open.
 *
 * Why: per-CPU ledger tabs batch charges for the ledger that was activated on that CPU (ledger_tab_open, from
 * PMAP_ACTIVATE_MAP / pmap_switch). ledger_tab_settle(ledger) - task_ledgers_footprint, task_info, exec, task
 * terminate - sends a maintenance IPI to every CPU whose tab is open on that ledger and spins until each one acks.
 * IPIs to slots are dropped (never cpu_running), and a slot runs kernel code only while a half holds it, so a tab left
 * open on a slot (a B2 user half that exec'd: pmap_switch on the slot) is never acked and the settler spins forever
 * with preemption enabled (host-verified 25 Dec, d5 / d7: halves and a vCPU in ledger_tab_settle from
 * um_fault_around -> vm_map_page_range_info_internal -> task_ledgers_footprint; no guest output).
 * Here ledger_tab_open on a slot settles and closes the slot's tab (stock behaviour for LEDGER_NULL) instead of
 * opening it, so le_tab_credit / le_tab_debit take their direct path there and a settler never waits for a slot.
 * Off (no slots: every cpu_number() < um_ncpus): stock plus one compare.
 * Replaces ledger.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: ledger.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#define ledger_tab_open                 um_ledger_tab_open_stock
#include <kern/ledger.c>
#undef ledger_tab_open

#include "um_private.h"

static uint64_t um_ledger_slot_closes;   /* ledger_tab_open calls on a slot (each one closed the slot's tab) */

void ledger_tab_open(ledger_template_t lt, ledger_t ledger);

void
ledger_tab_open(ledger_template_t lt, ledger_t ledger)
{
	if (__improbable((uint32_t)cpu_number() >= um_ncpus)) {
		os_atomic_inc(&um_ledger_slot_closes, relaxed);   /* the caller holds this slot (preemption disabled) */
		ledger = LEDGER_NULL;
	}
	um_ledger_tab_open_stock(lt, ledger);
}

uint64_t um_ledger_slot_close_count(void);   /* um_slot.c census */

uint64_t
um_ledger_slot_close_count(void)
{
	return um_ledger_slot_closes;
}
