/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B1 PROTOTYPE; DESIGN-B.md §11 B1 entry criterion 3): unmodified
 * osfmk/i386/i386_timer.c with timer_queue_assign renamed to the stock helper. A timer armed on a never-started slot
 * goes to the boot CPU's queue (stock: !cpu_running) without reprogramming the boot CPU; the new timer_queue_assign
 * notes that on the slot when the deadline is earlier than cpu 0's, and the slot's exit (um_slot.c) asks cpu 0 to
 * rescan its queue. vCPUs and level < 2: the stock function plus one test.
 * Replaces i386_timer.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: i386_timer.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#include "um_pv.h"
#define timer_queue_assign um_timer_queue_assign_stock
#include "../../../src/osfmk/i386/i386_timer.c"
#undef timer_queue_assign
#include "../um_slot.h"

mpqueue_head_t *timer_queue_assign(uint64_t deadline);

mpqueue_head_t *
timer_queue_assign(uint64_t deadline)
{
	if (__improbable(um_shape_b >= UM_SHAPE_B1) && !current_cpu_datap()->cpu_running) {
		um_slot_timer_note(deadline);
	}
	return um_timer_queue_assign_stock(deadline);
}
