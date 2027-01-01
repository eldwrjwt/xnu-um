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
#include <vm/vm_kern_xnu.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include "um_private.h"
#include "um_slot.h"
#include "um_kb.h"
#include <um/hostops_b.h>
#include "um_heapf.h"

bool um_pmap_discard_mark(ppnum_t pn);
bool um_pmap_discarded(ppnum_t pn);

struct um_hf_range um_hf_r[UM_HF_N];
uint64_t um_hf_size, um_hf_pa;
uint64_t um_hf_ro, um_hf_ro_size, um_hf_ro_alias;
/* pages in, pages out, frames whose host copy had to be dropped, calls for that, host short of memory, waits for it */
uint64_t um_hf_st[6];
/* vm_pages[i] has page number i + a constant, per run of the array: enough to give a page its number back */
#define HF_NSEG 32
static struct { uint32_t idx; ppnum_t pn; } hf_seg[HF_NSEG];
static uint32_t hf_nseg, hf_seen;

void
um_hf_bad(const char *what, uint64_t va, uint64_t pa)
{
	panic("xnu-um heap file: %s: va 0x%llx pa 0x%llx (ranges 0x%llx + 0x%llx, 0x%llx + 0x%llx; window 0x%llx + 0x%llx)",
	    what, va, pa, um_hf_r[0].base, um_hf_r[0].size, um_hf_r[1].base, um_hf_r[1].size, um_hf_pa, um_hf_size);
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

/* the callers run one after the other: the zones' start in early boot (the first zone page after the submaps exist), the
   compressor's in vm_compressor_init */
bool
um_hf_start(uint64_t base, uint64_t size, uint64_t ro, uint64_t ro_size, uint64_t moved)
{
	struct um_heap_region hr = { .va = base, .size = size, .ro = ro, .ro_size = ro_size, .moved = moved };
	unsigned k = um_hf_r[0].size == 0 ? 0 : um_hf_r[1].size == 0 ? 1 : UM_HF_N;

	if (k == UM_HF_N || (k != 0 && (ro_size != 0 || moved != 0)) || um_hf_va(base) || um_hf_va(base + size - 1) ||
	    (base < um_hf_r[0].base && base + size > um_hf_r[0].base)) {
		printf("xnu-um heap file: 0x%llx + 0x%llx refused: no room or overlap\n", base, size);
		return false;
	}
	const char *no = um_ip_refusal();
	if (no != NULL) {
		printf("xnu-um heap file: off, no in-process mode: %s\n", no);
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
	if (k != 0 && hr.pa != um_hf_pa + um_hf_size) {
		um_hf_bad("the host put the next range elsewhere in the window", base, hr.pa);  /* it uses the range already */
	}
	hf_scan();
	um_hf_r[k].base = base;
	um_hf_r[k].pa = hr.pa;
	os_atomic_store(&um_hf_r[k].size, size, release);
	if (k == 0) {
		um_hf_pa = hr.pa;
		um_hf_ro = ro;
		um_hf_ro_alias = hr.ro_alias;
		um_hf_ro_size = ro_size;
	}
	os_atomic_store(&um_hf_size, hr.pa + size - um_hf_pa, release);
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

/*
 * The compressor's region in the heap file (boot-arg um_cfile, default 0; in-process mode only), a range of its own
 * beside the zones' (um_heapf). Without it every compressed segment page is a host mapping of its own wherever its
 * frame lies in guest RAM: with guest RAM full the 16-page chunks find no free run, and the kernel process can reach
 * Linux's limit of mappings (vm.max_map_count). In the file the whole region is one mapping per process, the frames XNU
 * takes for compressed data stay accounted and hold no host memory (the compressor's own limits bound it as before), and
 * a freed segment page is punched out of the file. Swap I/O maps segment pages elsewhere by their window number
 * (vm_swapfile_io makes a UPL of the buffer): the host maps the file there too (mem.c op_kmem_map_phys), and
 * um_phystokv gives the region. Started from vm_compressor_init (um_w_vm_pageout.c): after vm_pages[] is final, before
 * the first segment page exists; other threads may already look at the ranges, which um_hf_start publishes last.
 */
TUNABLE(uint32_t, um_cfile, "um_cfile", 0);
unsigned um_hf_cf;
extern vm_map_t compressor_map;                         /* vm_compressor.c */
#if CONFIG_CSEG_MPROTECT
extern bool write_protect_c_segs;
#endif

#if XNU_UM_TESTS
/*
 * Test builds (sysctl machdep.um.test_contig): one physically contiguous allocation of pages pages, in the lower half
 * of guest RAM when low, written and freed again. vm_page_find_contiguous must leave the heap file's pages alone and go
 * past them (xnu/patches/um/vm-heapf-contig.patch), also with a limit: a search that ended at the first such page would
 * be refused. A guest full of compressed memory gives it many. Guest RAM starts high (the host's phys_base, 32 GiB by
 * default), so a limit such as 4 GiB would refuse every request. 0 or a kern_return_t.
 */
extern pmap_paddr_t avail_start, avail_end;
int
um_hf_test_contig(uint32_t pages, bool low)
{
	vm_offset_t a = 0;
	const ppnum_t max = low ? (ppnum_t)atop_64(avail_start + (avail_end - avail_start) / 2) : 0;
	kern_return_t kr = kmem_alloc_contig(kernel_map, &a, ptoa(pages), 0, max, 0, KMA_KOBJECT, VM_KERN_MEMORY_DIAG);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	memset((void *)a, 0x5a, ptoa(pages));
	kmem_free(kernel_map, a, ptoa(pages));
	return 0;
}
#endif /* XNU_UM_TESTS */

void
um_cf_start(void)
{
	if (um_cfile == 0) {
		return;
	}
#if CONFIG_CSEG_MPROTECT
	if (write_protect_c_segs) {
		printf("xnu-um compressor file: off, c_segment_mprotect=1 (the file range takes no protection change)\n");
		return;
	}
#endif
	if (compressor_map == VM_MAP_NULL) {
		return;
	}
	uint64_t lo = vm_map_min(compressor_map), hi = vm_map_max(compressor_map);
	if (um_hf_start(lo, hi - lo, 0, 0, 0)) {
		os_atomic_store(&um_hf_cf, um_hf_at(lo), release);
		printf("xnu-um compressor file: on for 0x%llx + %llu MiB\n", lo, (hi - lo) >> 20);
	}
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
	unsigned at = um_hf_at(va);

	for (uint64_t o = 0; o < size; o += PAGE_SIZE, m = m->vmp_snext) {
		if (m == NULL || at == 0 || um_hf_at(va + o) != at) {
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
		VM_PAGE_INIT_PHYS_PAGE(m, (ppnum_t)atop_64(um_hf_va_pa(at, va + o)));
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
