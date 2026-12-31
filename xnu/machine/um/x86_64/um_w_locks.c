/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B1 stage 1a PROTOTYPE; DESIGN-B.md 5.1, regression test LHP1):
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
#include "../um_slot.h"
#undef lock_get_timebase
#define lock_get_timebase() um_lock_spin_timebase()
/* the progress check runs every LOCK_SNOOP_SPINS pauses: 1000 (stock, ~50 us on the host) unless level >= 2 sets
   um_lock_snoop_spins lower (100, ~5 us) so a 5 us spin bound can be seen at all */
#undef LOCK_SNOOP_SPINS
#undef LOCK_SNOOP_SPINS_MCS
#define LOCK_SNOOP_SPINS um_lock_snoop_spins
#define LOCK_SNOOP_SPINS_MCS um_lock_snoop_spins
#include "../../../src/osfmk/kern/locks.c"
#undef lock_get_timebase
