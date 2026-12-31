/*
 * xnu-um x86_64 wrapper TU (heap file, um_heapf.h): unmodified osfmk/kern/zalloc.c. zone_expand zeroes each frame it takes
 * and then populates them: for the heap file's range the frame is not touched (a new file page is zero) and the pages
 * get their window numbers first. Off: one compare each. Replaces zalloc.o.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/assert.h>
#include <vm/pmap.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_kern_internal.h>
#include <vm/vm_page_internal.h>
#include "um_kb.h"
#include "um_heapf.h"
static bool um_hf_zone_on(uint64_t addr);
static inline bool
um_hf_zone(uint64_t addr)
{
	return __improbable(um_hf_want != 0) && um_hf_zone_on(addr);    /* off: this one test */
}
extern vm_page_t vm_um_grab_kernel(vm_grab_options_t options, ppnum_t *next);     /* vm_resident.c */
/* both calls are in zone_expand_locked, where addr is the chunk */
#define pmap_zero_page(pn)             do { if (!um_hf_zone(addr)) { (pmap_zero_page)(pn); } } while (0)
#define kernel_memory_populate_object_and_unlock(o, a, off, sz, l, ...) \
	((void)(um_hf_zone(a) && (um_hf_take(l, a, sz, false), 1)), \
	(kernel_memory_populate_object_and_unlock)(o, a, off, sz, l, __VA_ARGS__))
/* a frame that holds no host memory already saves a call to drop it */
#define UM_KB_PROBE_vm_grab_options_t  ~, 1,           /* zalloc.c declares it too: um_kb.h, UM_KB_PICK */
#define um_hf_grab_1                   vm_um_grab_kernel
#define vm_um_grab_kernel(a, b)        UM_KB_PICK(um_hf_grab_, UM_KB_PROBE_ ## a)(a, b)
#define um_hf_grab_0(opt, next)        ((void)(um_hf_zone(addr) && (*(next) = um_hf_clean(*(next)), 1)), (vm_um_grab_kernel)(opt, next))
#include <kern/zalloc.c>

static bool
um_hf_zone_on(uint64_t addr)
{
	static bool tried;

	if (__improbable(!tried) && zone_info.zi_ranges[Z_SUBMAP_IDX_GENERAL_3].min_address != 0) {
		tried = true;           /* the first zone page after the submaps exist: nobody uses these ranges yet */
		uint32_t w = um_hf_want;
		uint64_t lo = zone_info.zi_ranges[w >= 2 ? Z_SUBMAP_IDX_GENERAL_0 : Z_SUBMAP_IDX_GENERAL_1].min_address;
		uint64_t hi = zone_info.zi_ranges[w >= 2 ? Z_SUBMAP_IDX_GENERAL_3 : Z_SUBMAP_IDX_GENERAL_1].max_address;
		static_assert(Z_SUBMAP_IDX_GENERAL_3 == Z_SUBMAP_IDX_GENERAL_0 + 3);
		if (w != 0) {
			struct mach_vm_range ro = { };
			uint64_t moved = 0;
			if (w >= 3) {
				lo = zone_info.zi_map_range.min_address;
				hi = zone_info.zi_map_range.max_address;
				ro = zone_info.zi_ranges[Z_SUBMAP_IDX_READ_ONLY];
				moved = 64ull << 20;    /* the VM zones are in use since zone_init */
			}
			(void)um_hf_start(lo, hi - lo, ro.min_address, ro.max_address - ro.min_address, moved);
		}
	}
	return um_hf_va(addr);
}
