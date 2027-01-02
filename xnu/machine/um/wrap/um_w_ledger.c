/*
 * xnu-um wrapper TU (shape B PROTOTYPE): unmodified osfmk/kern/ledger.c, except that a slot (a
 * borrowed XNU CPU in [um_ncpus, um_nslots) whose processor is never started) never keeps a ledger tab open.
 *
 * Why: per-CPU ledger tabs batch charges for the ledger that was activated on that CPU (ledger_tab_open, from
 * PMAP_ACTIVATE_MAP / pmap_switch). ledger_tab_settle(ledger) - task_ledgers_footprint, task_info, exec, task
 * terminate - sends a maintenance IPI to every CPU whose tab is open on that ledger and spins until each one acks.
 * IPIs to slots are dropped (never cpu_running), and a slot runs kernel code only while a half holds it, so a tab left
 * open on a slot (a user half that exec'd: pmap_switch on the slot) is never acked and the settler spins forever
 * with preemption enabled (seen as halves and a vCPU in ledger_tab_settle from
 * um_fault_around -> vm_map_page_range_info_internal -> task_ledgers_footprint, with no guest output).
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
#if defined(__x86_64__)
#define ledger_ast                      um_ledger_ast_stock
#define ledger_get_balance              um_st_ledger_get_balance
#define ledger_get_lifetime_max         um_st_ledger_get_lifetime_max
#define ledger_get_interval_max         um_st_ledger_get_interval_max
#define ledger_get_task_entry_info_multiple um_st_ledger_get_task_entry_info_multiple
#endif
#include <kern/ledger.c>
#undef ledger_tab_open
#if defined(__x86_64__)
#undef ledger_ast
#undef ledger_get_balance
#undef ledger_get_lifetime_max
#undef ledger_get_interval_max
#undef ledger_get_task_entry_info_multiple
#endif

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

#if defined(__x86_64__)
#include "um_shm.h"
#include "um_hosted.h"

/*
 * um_shm=1: what a task has of memory that Linux owns is charged by a pass every second (um_shm.c); a read gives the
 * last charge and never waits. Host-owned private memory (um_hosted=1)
 * is in the footprint with its whole size and not at all in resident and internal memory: every reader outside this file gets the
 * true figure here; the checks inside it see the bound. With both off stock's functions and two compares each.
 */
static inline bool
um_ledger_task_mem(ledger_t l, ledger_entry_id_t entry)
{
	return __improbable(um_hosted_on) && l != LEDGER_NULL && l->l_template == &task_ledger_template &&
	       (entry == task_ledgers.phys_footprint || entry == task_ledgers.phys_mem || entry == task_ledgers.internal);
}

kern_return_t ledger_get_balance(ledger_t ledger, ledger_entry_id_t entry, ledger_get_options_t options, ledger_amount_t *balance);
kern_return_t
ledger_get_balance(ledger_t ledger, ledger_entry_id_t entry, ledger_get_options_t options, ledger_amount_t *balance)
{
	if (__probable(!um_ledger_task_mem(ledger, entry))) {
		return um_st_ledger_get_balance(ledger, entry, options, balance);
	}
	return um_hosted_balance(ledger, entry, (options & LEO_SETTLE) != 0, balance);
}

kern_return_t ledger_get_lifetime_max(ledger_t ledger, ledger_entry_id_t entry, ledger_get_options_t options, ledger_amount_t *max);
kern_return_t
ledger_get_lifetime_max(ledger_t ledger, ledger_entry_id_t entry, ledger_get_options_t options, ledger_amount_t *max)
{
	if (um_ledger_task_mem(ledger, entry)) {
		um_hosted_peak(ledger, false);
	}
	return um_st_ledger_get_lifetime_max(ledger, entry, options, max);
}

kern_return_t ledger_get_interval_max(ledger_t ledger, ledger_entry_id_t entry, ledger_get_options_t options, ledger_amount_t *max);
kern_return_t
ledger_get_interval_max(ledger_t ledger, ledger_entry_id_t entry, ledger_get_options_t options, ledger_amount_t *max)
{
	if (um_ledger_task_mem(ledger, entry)) {
		um_hosted_peak(ledger, (options & LEO_RESET_INTERVAL_MAX) != 0);
	}
	return um_st_ledger_get_interval_max(ledger, entry, options, max);
}

int ledger_get_task_entry_info_multiple(task_t task, void **buf, int *len, bool v2);
int
ledger_get_task_entry_info_multiple(task_t task, void **buf, int *len, bool v2)
{
	const ledger_t l = task->ledger;

	if (um_ledger_task_mem(l, task_ledgers.phys_footprint)) {
		um_hosted_peak(l, false);
	}
	const int r = um_st_ledger_get_task_entry_info_multiple(task, buf, len, v2);
	for (int i = 0; __improbable(um_hosted_on) && r == 0 && l != LEDGER_NULL && i < *len; i++) {
		const ledger_entry_id_t id = l->l_template->lt_entries[i].et_id;
		if (um_ledger_task_mem(l, id)) {
			struct ledger_entry_info *e = (void *)((uintptr_t)*buf +
			    (size_t)i * (v2 ? sizeof(struct ledger_entry_info_v2) : sizeof(struct ledger_entry_info)));
			ledger_amount_t v = 0;
			if (um_hosted_balance(l, id, true, &v) == KERN_SUCCESS) {     /* read again: the balance above is older */
				e->lei_credit += v - e->lei_balance;
				e->lei_balance = v;
			}
		}
	}
	return r;
}

/* before the limits are looked at: host-owned memory that came back to XNU is settled, and XNU's goes to the host
   again */
void ledger_ast(thread_t thread);
void
ledger_ast(thread_t thread)
{
	if (__improbable(um_hosted_on)) {
		um_hosted_ast();
	}
	um_ledger_ast_stock(thread);
}

/*
 * For host-owned private memory (um_hosted.c): the figures of a ledger as stock keeps them, without what the readers above
 * add. Nothing else calls these.
 */
kern_return_t um_ledger_balance_raw(ledger_t l, ledger_entry_id_t entry, bool settle, ledger_amount_t *v);
ledger_amount_t um_ledger_max_raw(ledger_t l, ledger_entry_id_t entry, bool interval);
void um_ledger_max_set(ledger_t l, ledger_entry_id_t entry, bool interval, ledger_amount_t v);
void um_ledger_callback_again(ledger_t l);
bool um_ledger_callback_owed(ledger_t l);

kern_return_t
um_ledger_balance_raw(ledger_t l, ledger_entry_id_t entry, bool settle, ledger_amount_t *v)
{
	return um_st_ledger_get_balance(l, entry, settle ? LEO_SETTLE : LEO_NO_SETTLE, v);
}

ledger_amount_t
um_ledger_max_raw(ledger_t l, ledger_entry_id_t entry, bool interval)
{
	const struct ledger_entry *le = le_get(l, entry);

	return interval ? le->le_interval_max : le->le_lifetime_max;
}

/* as le_update_maximum, no lock: a credit at the same moment may win, and its figure is put right by the next count */
void
um_ledger_max_set(ledger_t l, ledger_entry_id_t entry, bool interval, ledger_amount_t v)
{
	struct ledger_entry *le = le_get(l, entry);

	if (interval) {
		le->le_interval_max = v;
	} else {
		le->le_lifetime_max = v;
	}
}

/* the footprint callback was refused (um_hosted_exceeded): stock has marked it as made. Not made, then: the next check calls again when it is true */
void
um_ledger_callback_again(ledger_t l)
{
	flag_clear(&le_get(l, task_ledgers.phys_footprint)->le_flags, LF_CALLED_BACK | LF_WARNED);
}

/*
 * A footprint callback of l is owed: ledger_ast would make it now (the test of ledger_check_needblock). A charge sets
 * the AST of the thread that makes it (le_check_callback), so one made from outside the task leaves the task untold.
 * A charge that falls clears the flags there as in stock.
 */
bool
um_ledger_callback_owed(ledger_t l)
{
	const ledger_entry_t le = le_get(l, task_ledgers.phys_footprint);
	const uint32_t f = os_atomic_load(&le->le_flags, relaxed);

	if (!(f & LEDGER_ACTION_CALLBACK)) {
		return false;
	}
	const ledger_amount_t bal = le_balance(le);
	if (bal > le->le_limit) {
		return !(f & LF_CALLED_BACK);
	}
	return bal > le_warn_limit(le) && !(f & (LF_CALLED_BACK | LF_WARNED));
}
#endif /* __x86_64__ */
