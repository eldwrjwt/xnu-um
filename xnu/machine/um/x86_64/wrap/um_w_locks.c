/*
 * xnu-um x86_64 wrapper TU (part of the um_shape_b prototype):
 * unmodified osfmk/kern/locks.c whose hw_spin_should_keep_spinning() reads the timebase through
 * um_lock_spin_timebase() (um_slot.c): after 5 us of spinning on one CPU the host thread yields its host CPU, so a
 * lock holder that Linux preempted runs sooner. Every XNU spin loop calls hw_spin_should_keep_spinning (hw_lock /
 * lck_spin / simple_lock, lck_ticket, bit locks, hw_wait_while_equals). Off and level < 2: ml_get_timebase() plus
 * one test. Replaces locks.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: locks.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wsign-compare"
#include "um_pv.h"
#include <kern/locks_internal.h>   /* its inlines keep the stock lock_get_timebase (mutex spin contexts) */
#include <kern/locks.h>
#include "um_slot.h"
#undef lock_get_timebase
#define lock_get_timebase() um_lock_spin_timebase()
/* the progress check runs every LOCK_SNOOP_SPINS pauses: 1000 (stock, ~50 us on the host) unless level >= 2 sets
   um_lock_snoop_spins lower (100, ~5 us) so a 5 us spin bound can be seen at all */
#undef LOCK_SNOOP_SPINS
#undef LOCK_SNOOP_SPINS_MCS
#define LOCK_SNOOP_SPINS um_lock_snoop_spins
#define LOCK_SNOOP_SPINS_MCS um_lock_snoop_spins
/* the stock function, for every use but the one below */
#define lck_mcs_enqueue um_lck_mcs_enqueue_stock
lck_mcs_node_t lck_mcs_enqueue(lck_mcs_id_t *, lck_mcs_mode_t, void *, hw_spin_policy_t);
#include "src/osfmk/kern/locks.c"
#undef lck_mcs_enqueue

/*
 * The writers that wait for a read/write lock stand in a strict queue and spin there without a time limit;
 * only the first one has a limit and then blocks. That needs every one of them to keep its CPU. With native threads
 * Linux takes CPUs away: the first in the queue may not run, and all behind it spin for it. um_lock_one=1: only one
 * thread at a time spins to write to a read/write lock. Whoever finds another one there gets NULL,
 * which the callers know as a wait that was given up: they block at once, and a blocked thread gives its slot back.
 * Readers of a read/write lock never stand in this queue; they spin side by side up to their limit, as in stock. The
 * queues that can not be left (spin locks) stay as they are. Mutexes do not come here on x86_64, see um_w_locks_i386.c.
 */
static TUNABLE(uint32_t, um_lock_one, "um_lock_one", 0);

lck_mcs_node_t
lck_mcs_enqueue(lck_mcs_id_t *link, lck_mcs_mode_t mode, void *lock, hw_spin_policy_t pol)
{
	if (__probable(um_lock_one == 0) || (mode & LCK_MCS_ABORTABLE) == 0) {
		return um_lck_mcs_enqueue_stock(link, mode, lock, pol);
	}

	lck_mcs_node_t node = lck_mcs_node(cpu_number(), LCK_MCS_SLOT_SLEEPABLE);

	node->lmn_link = link;
	node->lmn_mode = mode;
	if (os_atomic_cmpxchg(link, LCK_MCS_ID_NULL, lck_mcs_node_id(node), acq_rel)) {
		return node;
	}
	lck_mcs_node_free(node, mode);
	return NULL;
}
#undef lock_get_timebase
