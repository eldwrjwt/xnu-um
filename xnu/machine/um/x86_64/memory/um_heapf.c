/*
 * xnu-um: heap file, see um_heapf.h.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/debug.h>
#include <kern/backtrace.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/zalloc_internal.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_object_internal.h>
#include <pexpert/pexpert.h>
#include "um_private.h"
#include "um_slot.h"
#include <um/hostops_b.h>
#include "um_heapf.h"

bool um_pmap_discard_mark(ppnum_t pn);
bool um_pmap_discarded(ppnum_t pn);

uint64_t um_hf_base, um_hf_size, um_hf_pa;
uint64_t um_hf_ro, um_hf_ro_size, um_hf_ro_alias;
/* pages in, pages out, frames whose host copy had to be dropped, calls for that */
uint64_t um_hf_st[4];
/* vm_pages[i] has page number i + a constant, per run of the array: enough to give a page its number back */
#define HF_NSEG 32
static struct { uint32_t idx; ppnum_t pn; } hf_seg[HF_NSEG];
static uint32_t hf_nseg, hf_seen;

void
um_hf_bad(const char *what, uint64_t va, uint64_t pa)
{
	panic("xnu-um heap file: %s: va 0x%llx pa 0x%llx (range 0x%llx + 0x%llx, window 0x%llx)", what, va, pa,
	    um_hf_base, um_hf_size, um_hf_pa);
}

static void
hf_scan(void)
{
	/* pages are only appended to the array. Nothing of it can be in the zone range before the first scan */
	for (uint32_t i = hf_seen; i < vm_pages_count; i++) {
		ppnum_t pn = VM_PAGE_GET_PHYS_PAGE(vm_page_get(i));

		if (hf_nseg == 0 || pn != hf_seg[hf_nseg - 1].pn + (i - hf_seg[hf_nseg - 1].idx)) {
			if (hf_nseg == HF_NSEG) {
				um_hf_bad("page array has too many runs", i, ptoa_64(pn));
			}
			hf_seg[hf_nseg].idx = i;
			hf_seg[hf_nseg].pn = pn;
			hf_nseg++;
		}
	}
	os_atomic_store(&hf_seen, vm_pages_count, release);
}

static ppnum_t
hf_own_pn(struct vm_page *m)
{
	uint32_t i = (uint32_t)(m - vm_page_get(0)), s = 0;

	if (m < vm_page_get(0) || i >= hf_seen) {
		um_hf_bad("page added to the array later", (uint64_t)(uintptr_t)m, i);
	}
	while (s + 1 < hf_nseg && hf_seg[s + 1].idx <= i) {
		s++;
	}
	return hf_seg[s].pn + (i - hf_seg[s].idx);
}

/* one run of frames that hold host memory of an earlier use */
static void
hf_drop(ppnum_t pn, uint32_t n)
{
	int64_t r = um_ops->phys_discard(ptoa_64(pn), ptoa_64(n));

	if (r < 0) {
		um_hf_bad("phys_discard failed", (uint64_t)r, ptoa_64(pn));
	}
	for (uint32_t i = 0; i < n; i++) {
		(void)um_pmap_discard_mark(pn + i);
	}
	os_atomic_add(&um_hf_st[2], n, relaxed);
	os_atomic_inc(&um_hf_st[3], relaxed);
}

TUNABLE(uint32_t, um_hf_want, "um_heapf", 0);

bool
um_hf_start(uint64_t base, uint64_t size, uint64_t ro, uint64_t ro_size, uint64_t moved)
{
	struct um_heap_region hr = { .va = base, .size = size, .ro = ro, .ro_size = ro_size, .moved = moved };

	uint32_t ip = 0;
	if (!PE_parse_boot_argn("um_inproc", &ip, sizeof(ip)) || ip == 0) {
		printf("xnu-um heap file: off, it needs um_inproc=1\n");
		return false;
	}
	if (um_slot_ops == NULL || !UM_SLOT_OPS_HAS(um_slot_ops, ip_heap_region)) {
		printf("xnu-um heap file: off, the host has no ip_heap_region\n");
		return false;
	}
	int64_t r = um_slot_ops->ip_heap_region(&hr);
	if (r < 0) {
		printf("xnu-um heap file: off, the host refused 0x%llx + 0x%llx: %lld\n", base, size, r);
		return false;
	}
	hf_scan();
	um_hf_base = base;
	um_hf_pa = hr.pa;
	um_hf_ro = ro;
	um_hf_ro_alias = hr.ro_alias;
	um_hf_ro_size = ro_size;
	os_atomic_store(&um_hf_size, size, release);
	/* pages in use before: the host has copied their content into the file; now their numbers follow */
	uint32_t n = 0;
	for (uint64_t o = 0; o < moved; o += PAGE_SIZE) {
		uint64_t old = um_pmap_hf_switch(base + o, hr.pa + o);
		if (old == 0) {
			continue;
		}
		vm_object_lock(kernel_object_default);
		vm_page_t m = vm_page_lookup(kernel_object_default, base + o);
		if (m != VM_PAGE_NULL) {
			if (ptoa_64(VM_PAGE_GET_PHYS_PAGE(m)) != old) {
				um_hf_bad("moved page has another number", base + o, old);
			}
			VM_PAGE_INIT_PHYS_PAGE(m, (ppnum_t)atop_64(hr.pa + o));
			hf_drop((ppnum_t)atop_64(old), 1);
			um_hf_st[0]++;
		} else {
			printf("xnu-um heap file: page 0x%llx has no vm_page\n", base + o);
		}
		vm_object_unlock(kernel_object_default);
		n++;
	}
	printf("xnu-um heap file: on for 0x%llx + 0x%llx, window 0x%llx, %u page runs, %u pages moved\n", base, size, hr.pa,
	    hf_nseg, n);
	return true;
}

/* without the free page lock: vm_um_grab_kernel looks again under it, and um_hf_take tests the mark of what it gets */
static bool
hf_is_clean(uint32_t i, ppnum_t pn)
{
	vm_page_t m = vm_page_get(i);

	return m->vmp_q_state == VM_PAGE_ON_FREE_Q && VM_PAGE_GET_PHYS_PAGE(m) == pn && um_pmap_discarded(pn);
}

ppnum_t
um_hf_clean(ppnum_t next)
{
	static uint32_t cursor;
	ppnum_t p0 = VM_PAGE_GET_PHYS_PAGE(vm_page_get(0));
	uint32_t n = vm_pages_count, i = next - p0;

	if (next >= p0 && i != 0 && i < n && hf_is_clean(i, next)) {
		return next;
	}
	i = os_atomic_load(&cursor, relaxed);
	for (uint32_t k = 0; k < 1024; k++, i++) {
		if (i == 0 || i >= n) {
			i = 1;
		}
		if (hf_is_clean(i, p0 + i)) {
			os_atomic_store(&cursor, i + 1, relaxed);
			return p0 + i;
		}
	}
	os_atomic_store(&cursor, i, relaxed);
	return 0;
}

void
um_hf_take(struct vm_page *m, uint64_t va, uint64_t size, bool dirty)
{
	ppnum_t run = 0;
	uint32_t n = 0;

	for (uint64_t o = 0; o < size; o += PAGE_SIZE, m = m->vmp_snext) {
		if (m == NULL || !um_hf_va(va + o)) {
			um_hf_bad("take", va + o, size);
		}
		ppnum_t pn = VM_PAGE_GET_PHYS_PAGE(m);
		if (pn != hf_own_pn(m)) {
			um_hf_bad("page number is not the page's own", va + o, ptoa_64(pn));
		}
		if (m == vm_page_get(0)) {
			um_hf_bad("first page of the array", va + o, ptoa_64(pn));     /* others count from its number */
		}
		if (dirty || !um_pmap_discarded(pn)) {
			if (n != 0 && pn == run + n) {
				n++;
			} else {
				if (n != 0) {
					hf_drop(run, n);
				}
				run = pn;
				n = 1;
			}
		}
		VM_PAGE_INIT_PHYS_PAGE(m, (ppnum_t)atop_64(um_hf_pa + (va + o - um_hf_base)));
	}
	if (n != 0) {
		hf_drop(run, n);
	}
	os_atomic_add(&um_hf_st[0], atop_64(size), relaxed);
}

void
um_hf_give_on(struct vm_page *m)
{
	if (um_hf_is_pa(ptoa_64(VM_PAGE_GET_PHYS_PAGE(m)))) {
		VM_PAGE_INIT_PHYS_PAGE(m, hf_own_pn(m));
		os_atomic_inc(&um_hf_st[1], relaxed);
	}
}
