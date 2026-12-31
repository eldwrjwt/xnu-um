/*
 * xnu-um wrapper TU (scratch nthreads, shape B stage B1 kernel halves step 2 PROTOTYPE): unmodified
 * osfmk/kern/mpsc_queue.c plus um_kb_mpsc_fn, the address of the static daemon-thread continuation
 * _mpsc_queue_thread_continue, so that um_w_sched_prim.c can recognize an mpsc daemon thread parked at the top of its
 * loop (thread->continuation == um_kb_mpsc_fn; um_kb bit UM_KB_MPSC).
 * Without um_kb (default): the stock code, nothing else.
 * Replaces mpsc_queue.o (auto-exclusion: same symbols).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
/* osfmk/conf/Makefile.template: mpsc_queue.o_CWARNFLAGS_ADD += -Wno-sign-conversion */
#pragma clang diagnostic ignored "-Wsign-conversion"
#include <kern/mpsc_queue.c>

const thread_continue_t um_kb_mpsc_fn = (thread_continue_t)_mpsc_queue_thread_continue;
