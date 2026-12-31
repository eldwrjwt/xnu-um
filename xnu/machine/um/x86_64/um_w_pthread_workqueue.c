/*
 * xnu-um x86_64 wrapper TU (scratch nthreads, shape B B1 PROTOTYPE; DESIGN-B.md §11 B1 entry criterion 2): unmodified
 * bsd/pthread/pthread_workqueue.c whose constrained-pool limit (WORKQUEUE_CONSTRAINED_FACTOR x CPUs) reads the host
 * allowance instead of ml_wait_max_cpus() (the slot count K at level >= 2). Off and level 1: ml_wait_max_cpus().
 * Replaces pthread_workqueue.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <machine/machine_routines.h>   /* declares ml_wait_max_cpus before the macro below exists */
#include "../um_slot.h"
#define ml_wait_max_cpus() um_slot_wait_user_cpus()
#include "../../../src/bsd/pthread/pthread_workqueue.c"
#undef ml_wait_max_cpus
