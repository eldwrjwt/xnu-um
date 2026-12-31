/*
 * xnu-um x86_64: fault-around for user read/execute faults.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * Every user fault that reaches vm_fault costs a host round trip (uthread_run returns, the kernel resolves
 * it, the queued as_* op goes out with the next run): about 50 us, against a few us for the vm_fault
 * itself. After a read or execute fault has been resolved, the neighbouring pages of the same aligned
 * block (boot-arg um_fault_around=<pages>, a power of two <= 64; default 0 = off) that are already resident in the VM object chain
 * but not yet in the pmap are entered too, by running vm_fault() on each with VM_PROT_READ. Their
 * pmap_enter()s queue host ops that leave in the same as_batch as the faulting page's.
 *
 * Resident pages only (vm_map_page_range_info_internal, VM_PAGE_QUERY_PAGE_PRESENT; flavor VM_PAGE_INFO_UM_RESIDENT,
 * xnu/patches/um/vm-page-range-info-resident.patch, skips the DIRTY / REF query): no I/O, no zero-fill.
 * A read mapping never adds a round trip: a prefaulted page that is written later takes the one (COW or
 * ref/mod) fault it would have taken anyway. vm_fault() does the protection checks (a PROT_NONE neighbour
 * just fails), code-signing validation and ref/mod bookkeeping exactly as for a real fault; holes and other
 * map entries in the block are handled by the range query and vm_fault() themselves.
 *
 * Off by default (host-verified A/B, tests/mt proc.fork_cow_cost, 1 vCPU): with 16 pages a fork+exit+wait4
 * took 6 instead of 7 vm faults and a dyld exec 10 instead of 12, but the time difference stayed inside the
 * noise (933-1005 vs 1005-1015 us). And it changes code-signing behaviour: an executable neighbour is entered
 * (so validated) before the process touches it, so a tampered page loses CS_VALID early (cs.exec_signing
 * fails); a Mac does not prefault like this. Revisit with real macOS binaries, which have more text.
 *
 * P-S4 DAX exception (boot-arg um_dax_fault_around=<pages>, default 16, 0 = off): when the faulting page is a DAX
 * window page (um_dax.c), the block is entered even with um_fault_around off. The DAX pager has already populated
 * and code-signature-validated the same aligned cluster in its data_request, so this adds no validation or I/O;
 * what it buys is that the stub maps contiguous file pages, which Linux merges into one VMA, instead of one VMA
 * per touched page (vm.max_map_count cannot be raised without root).
 *
 * P-PERF14 (2b), one pass (boot-arg um_fa_onepass, default 1): the part of the block inside the faulting page's map
 * entry is entered by vm_fault_um_around() (xnu/patches/um/vm-fault-around-onepass.patch: one map lookup and one
 * object lock for the block, vm_fault_enter() per resident page); only the rest of the block (other entries, or the
 * pages after one that needed a retry) goes through the range query and one vm_fault() per page as before.
 *
 * In-process mode (um_ip_on) takes a neighbour only when mapping it needs no signature check and can have no consequence
 * for the process: a page's first check and what follows from it belong to the process's own touch. So only
 * vm_fault_um_around() is used there; what it leaves out faults on its own. Never vm_fault() for a neighbour then: it runs
 * whatever check is due.
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <mach/vm_statistics.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_fault.h>
#include <vm/vm_fault_xnu.h>

#include "um_private.h"

#define UM_FA_MAX 64

static TUNABLE(uint32_t, um_fault_around_pages, "um_fault_around", 0);
static TUNABLE(uint32_t, um_dax_fault_around_pages, "um_dax_fault_around", 64);   /* P-S9 step 2: = um_dax_cluster */
extern bool um_pa_is_dax(uint64_t pa);       /* um_dax.c */
extern bool um_pa_is_slide(uint64_t pa);     /* um_slide.c: populated slide-window pages, same treatment */

uint64_t um_stat_fault_around;      /* pages entered by fault-around (machdep.um.stats) */
uint64_t um_fa_st[3];               /* [0] one-pass calls [1] pages entered in one pass [2] fallback ranges */
static TUNABLE(bool, um_fa_onepass, "um_fa_onepass", true);

#include "um_fs.h"
extern uint32_t vm_fault_um_around(vm_map_t map, vm_map_offset_t vaddr, vm_map_offset_t start, vm_map_offset_t end,
    vm_map_offset_t *lo, vm_map_offset_t *hi);       /* vm_fault.c */

static void um_fault_around_range(vm_map_t map, pmap_t pmap, vm_map_offset_t va, vm_map_offset_t start,
    vm_map_offset_t end);

uint32_t um_fault_around(vm_map_t map, pmap_t pmap, uint64_t va, uint32_t write);

/* returns the pages entered in one pass (for machdep.um.fwstat) */
uint32_t
um_fault_around(vm_map_t map, pmap_t pmap, uint64_t va, uint32_t write)
{
	uint32_t npages = um_fault_around_pages;
	vm_map_offset_t start, end;

	if (write || map == VM_MAP_NULL || pmap == PMAP_NULL || pmap == kernel_pmap) {
		return 0;
	}
	if (npages <= 1 && um_dax_fault_around_pages > 1) {
		ppnum_t pn = pmap_find_phys(pmap, trunc_page_64(va));
		if (pn != 0 && (um_pa_is_dax(ptoa_64(pn)) || um_pa_is_slide(ptoa_64(pn)))) {
			npages = um_dax_fault_around_pages;
		}
	}
	if (npages <= 1) {
		return 0;
	}
	if (npages > UM_FA_MAX) {
		npages = UM_FA_MAX;
	}
	npages = 1u << (31 - __builtin_clz(npages));            /* power of two */
	va = trunc_page_64(va);
	start = va & ~((vm_map_offset_t)npages * PAGE_SIZE - 1);
	end = start + (vm_map_offset_t)npages * PAGE_SIZE;
	if (start < vm_map_min(map)) {
		start = vm_map_min(map);
	}
	if (end > vm_map_max(map)) {
		end = vm_map_max(map);
	}
	if (end <= start + PAGE_SIZE) {
		return 0;
	}
	if (um_fa_onepass || __improbable(um_ip_on != 0)) {
		vm_map_offset_t lo, hi;
		const bool fs = __improbable(um_fs_on);
		if (fs && !um_fs_around_begin(map, pmap, va)) {
			return 0;
		}
		uint32_t n = vm_fault_um_around(map, va, start, end, &lo, &hi);
		if (fs) {
			um_fs_around_end(pmap);
		}

		__c11_atomic_fetch_add((_Atomic uint64_t *)&um_fa_st[0], 1, __ATOMIC_RELAXED);
		if (n != 0) {
			__c11_atomic_fetch_add((_Atomic uint64_t *)&um_fa_st[1], n, __ATOMIC_RELAXED);
			__c11_atomic_fetch_add((_Atomic uint64_t *)&um_stat_fault_around, n, __ATOMIC_RELAXED);
		}
		if (__improbable(um_ip_on != 0)) {
			return n;
		}
		if (lo < hi) {
			if (start < lo) {
				um_fault_around_range(map, pmap, va, start, lo);
			}
			if (hi < end) {
				um_fault_around_range(map, pmap, va, hi, end);
			}
			return n;
		}
	}
	um_fault_around_range(map, pmap, va, start, end);
	return 0;
}

/* the range query and one vm_fault() per resident neighbour in [start, end) */
static void
um_fault_around_range(vm_map_t map, pmap_t pmap, vm_map_offset_t va, vm_map_offset_t start, vm_map_offset_t end)
{
	vm_page_info_basic_data_t info[UM_FA_MAX];
	mach_msg_type_number_t count = VM_PAGE_INFO_BASIC_COUNT;

	if (end <= start || (end - start == PAGE_SIZE && start == va)) {
		return;
	}
	if (um_fa_onepass) {
		__c11_atomic_fetch_add((_Atomic uint64_t *)&um_fa_st[2], 1, __ATOMIC_RELAXED);
	}
	/* P-PERF10: residency + CS state only (no per-page pmap_is_modified / pmap_is_referenced under the pmap lock) */
	if (vm_map_page_range_info_internal(map, start, end, PAGE_SHIFT, VM_PAGE_INFO_UM_RESIDENT,
	    (vm_page_info_t)info, &count) != KERN_SUCCESS) {
		return;
	}
	for (vm_map_offset_t a = start; a < end; a += PAGE_SIZE) {
		unsigned i = (unsigned)((a - start) >> PAGE_SHIFT);

		if (a == va || !(info[i].disposition & VM_PAGE_QUERY_PAGE_PRESENT) || pmap_find_phys(pmap, a) != 0) {
			continue;
		}
		/*
		 * A page that failed its code-signature check (the DAX pager validates the whole cluster up front)
		 * is left for the task to touch: entering it here would clear CS_VALID before the task ever uses the
		 * page, which a Mac does not do (tests/mt cs.exec_signing, tampered binary).
		 */
		if (info[i].disposition & VM_PAGE_QUERY_PAGE_CS_TAINTED) {
			continue;
		}
		if (vm_fault(map, a, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, PMAP_NULL, 0) ==
		    KERN_SUCCESS) {
			__c11_atomic_fetch_add((_Atomic uint64_t *)&um_stat_fault_around, 1, __ATOMIC_RELAXED);
		}
	}
}
