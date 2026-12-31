/*
 * xnu-um wrapper TU (scratch nthreads, shape B B0 PROTOTYPE; DESIGN-B.md §4): unmodified libkern/os/log_queue.c plus
 * um_lq_trim_cpu(): returns a never-booted slot's extra oslog queue memory (all but the LQ_MIN_ALLOCATED_LM_SLOTS
 * buffers that log_queue_init_memory gave every per-CPU queue at boot: 7 x 32 KiB by default). The queue keeps its
 * lq_cnt_mem_max, so it grows again on demand (log_queue_needs_memory -> thread call) if a slot ever logs into it
 * (B1+). Only um_slot.c calls it, with um_shape_b on, for slots >= um_ncpus. Replaces log_queue.o (auto-exclusion).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * build/um-cc.py has no C record for libkern (its libkern C entry is a C++ object): osfmk flags + libkern's define
 * UM-COMPONENT: osfmk
 * UM-CFLAGS: -DLIBKERN_KERNEL_PRIVATE
 */
/* libkern view of the headers, as XNU builds log_queue.o */
#undef MACH_KERNEL_PRIVATE
#undef MACH_KERNEL
#include "../../src/libkern/os/log_queue.c"

size_t um_lq_trim_cpu(int cpu);

/* bytes returned; call before the slot ever runs (nothing else touches its queue then) */
size_t
um_lq_trim_cpu(int cpu)
{
	log_queue_t lq = PERCPU_GET_WITH_BASE(other_percpu_base(cpu), oslog_queue);
	size_t freed = 0;
	void *m;

	if (!lq->lq_ready || lq->lq_mem_state != LQ_MEM_STATE_READY) {
		return 0;
	}
	while ((m = log_queue_mem_reclaim(lq)) != NULL) {
		log_queue_buffer_free(m, lq->lq_mem_size);
		counter_inc(&log_queue_cnt_mem_released);
		freed += lq->lq_mem_size;
	}
	return freed;
}
