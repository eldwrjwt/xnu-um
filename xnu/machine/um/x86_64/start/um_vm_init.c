/*
 * xnu-um x86_64: replacement of osfmk/i386/i386_vm_init.c (i386_vm_init.o).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The page-allocator routines (pmap_next_page*, pmap_hi_pages_done, pmap_valid_page) and the
 * segment bookkeeping follow Apple's i386_vm_init.c:
 *   Copyright (c) 2003-2019 Apple Inc. All rights reserved.
 *   @APPLE_OSREFERENCE_LICENSE_HEADER_START@ ... (APSL 2.0, see the stock file) @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * Physical memory comes from the host (struct um_boot_info, hostops v3), not from an EFI memory map:
 *   [phys_base, phys_free)          host-loaded images (kernel at kernel_pa, kexts): not managed
 *   [phys_free, phys_avail_end)     one pmap_memory_region, the VM free list
 *   [phys_avail_end, base+size)     host-reserved (device rings): not managed
 * All of RAM is mapped RW at um_bi.physmap; phystokv(pa) = physmap_base + pa with
 * physmap_base = physmap - phys_base (i386/pmap.h PHYSMAP_PTOV), physmap_max = physmap + phys_size.
 * physmap_base/physmap_max are defined by i386_init.c (kept, wrapped in um_start.c); we assign them.
 */
#include <string.h>
#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <mach/machine.h>
#include <kern/assert.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <vm/vm_page.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <i386/pmap.h>
#include <i386/misc_protos.h>
#include <pexpert/i386/efi.h>
#include <pexpert/pexpert.h>
#include <vm/vm_page_internal.h>
#include <mach-o/loader.h>
#include <libkern/kernel_mach_header.h>

#include "um_private.h"

#define P2ROUNDUP(x, align)             (-(-(x) & -(align)))

vm_size_t       mem_size = 0;
pmap_paddr_t    first_avail = 0;
uint64_t        max_mem;
uint64_t        max_mem_actual;
uint64_t        mem_actual;
uint64_t        sane_size = 0;

ppnum_t         vm_kernel_base_page;
vm_offset_t     vm_kernel_base;
vm_offset_t     vm_kernel_top;
vm_offset_t     vm_kernel_stext;
vm_offset_t     vm_kernel_etext;
vm_offset_t     vm_kernel_slide;
vm_offset_t     vm_kernel_slid_base;
vm_offset_t     vm_kernel_slid_top;
vm_offset_t     vm_hib_base;
vm_offset_t     vm_kext_base = VM_MIN_KERNEL_AND_KEXT_ADDRESS;
vm_offset_t     vm_kext_top = VM_MIN_KERNEL_ADDRESS;

vm_offset_t vm_prelink_stext;
vm_offset_t vm_prelink_etext;
vm_offset_t vm_prelink_sinfo;
vm_offset_t vm_prelink_einfo;
vm_offset_t vm_slinkedit;
vm_offset_t vm_elinkedit;

vm_offset_t vm_kernel_builtinkmod_text;
vm_offset_t vm_kernel_builtinkmod_text_end;

ppnum_t         max_ppnum = 0;

ppnum_t pmap_high_used_top = 0;
ppnum_t pmap_high_used_bottom = 0;
ppnum_t pmap_middle_used_top = 0;
ppnum_t pmap_middle_used_bottom = 0;

enum {PMAP_MAX_RESERVED_RANGES = 32};
uint32_t pmap_reserved_pages_allocated = 0;
uint32_t pmap_reserved_range_indices[PMAP_MAX_RESERVED_RANGES];
uint32_t pmap_last_reserved_range_index = 0;
uint32_t pmap_reserved_ranges = 0;

pmap_paddr_t    avail_start, avail_end;
vm_offset_t     virtual_avail, virtual_end;
static pmap_paddr_t     avail_remaining;
vm_offset_t     static_memory_end = 0;

vm_offset_t     sHIB, eHIB, stext, etext, sdata, edata, end, sconst, econst;

vm_offset_t segTEXTB; unsigned long segSizeTEXT;
vm_offset_t segDATAB; unsigned long segSizeDATA;
vm_offset_t segLINKB; unsigned long segSizeLINK;
vm_offset_t segPRELINKTEXTB; unsigned long segSizePRELINKTEXT;
vm_offset_t segPRELINKINFOB; unsigned long segSizePRELINKINFO;
vm_offset_t segHIBB; unsigned long segSizeHIB;
unsigned long segSizeConst;

uint64_t firmware_MMIO_bytes;
boolean_t       memmap = FALSE;

extern void     *last_kernel_symbol;
extern uint64_t physmap_base, physmap_max;   /* i386_init.c */

#define LG_PPNUM_PAGES (I386_LPGBYTES >> PAGE_SHIFT)
#define LG_PPNUM_MASK (I386_LPGMASK >> PAGE_SHIFT)
#define RESET_FRAG(r) (((r)->alloc_frag_up = 1), ((r)->alloc_frag_down = 0))

boolean_t pmap_next_page_reserved(ppnum_t *);

static void
um_vm_segments(void)
{
	kernel_segment_command_t *segTEXT, *segCONST;
	kernel_section_t *cursectTEXT, *lastsectTEXT;
	kc_format_t kc_format = KCFormatUnknown;

	segTEXTB = (vm_offset_t) getsegdatafromheader(&_mh_execute_header, "__TEXT", &segSizeTEXT);
	segDATAB = (vm_offset_t) getsegdatafromheader(&_mh_execute_header, "__DATA", &segSizeDATA);
	segLINKB = (vm_offset_t) getsegdatafromheader(&_mh_execute_header, "__LINKEDIT", &segSizeLINK);
	segHIBB  = (vm_offset_t) getsegdatafromheader(&_mh_execute_header, "__HIB", &segSizeHIB);
	segPRELINKTEXTB = (vm_offset_t) getsegdatafromheader(&_mh_execute_header, "__PRELINK_TEXT", &segSizePRELINKTEXT);
	segPRELINKINFOB = (vm_offset_t) getsegdatafromheader(&_mh_execute_header, "__PRELINK_INFO", &segSizePRELINKINFO);
	segTEXT = getsegbynamefromheader(&_mh_execute_header, "__TEXT");
	segCONST = getsegbynamefromheader(&_mh_execute_header, "__DATA_CONST");
	if (segTEXT == NULL) {
		um_fatal("um_vm_init: kernel image has no __TEXT segment");
	}

	cursectTEXT = lastsectTEXT = firstsect(segTEXT);
	while ((cursectTEXT = nextsect(segTEXT, cursectTEXT)) != NULL) {
		lastsectTEXT = cursectTEXT;
	}

	/* the um image has no __HIB segment: the image starts with __TEXT (mach header) */
	if (segHIBB == 0) {
		segHIBB = segTEXTB;
		segSizeHIB = 0;
	}
	sHIB  = segHIBB;
	eHIB  = segHIBB + segSizeHIB;
	vm_hib_base = sHIB;
	stext = segTEXTB;
	etext = (vm_offset_t) round_page_64(lastsectTEXT->addr + lastsectTEXT->size);
	sdata = segDATAB;
	edata = segDATAB + segSizeDATA;
	if (segCONST != NULL) {
		sconst = segCONST->vmaddr;
		segSizeConst = segCONST->vmsize;
	} else {
		sconst = edata;
		segSizeConst = 0;
	}
	econst = sconst + segSizeConst;
	(void)PE_get_primary_kc_format(&kc_format);
	econst = P2ROUNDUP(econst, PAGE_SIZE);
	edata = P2ROUNDUP(edata, PAGE_SIZE);

	vm_kernel_base  = MIN(sHIB, stext);
	vm_kernel_top   = (vm_offset_t) &last_kernel_symbol;
	if (vm_kernel_top < um_bi.kernel_va + um_bi.kernel_size) {
		vm_kernel_top = (vm_offset_t)(um_bi.kernel_va + um_bi.kernel_size);
	}
	vm_kernel_stext = stext;
	vm_kernel_etext = etext;
	vm_prelink_stext = segPRELINKTEXTB;
	vm_prelink_etext = segPRELINKTEXTB + segSizePRELINKTEXT;
	vm_prelink_sinfo = segPRELINKINFOB;
	vm_prelink_einfo = segPRELINKINFOB + segSizePRELINKINFO;
	vm_slinkedit = segLINKB;
	vm_elinkedit = segLINKB + segSizeLINK;

	/* xnu-um: the image is never slid (pointer packing assumes its link address, P-B1) */
	vm_kernel_slide = 0;
	vm_kernel_base_page = (ppnum_t)i386_btop(um_bi.kernel_pa);
	vm_kernel_slid_base = vm_kext_base + vm_kernel_slide;
	vm_kernel_slid_top = (kc_format == KCFormatFileset) ? vm_slinkedit : vm_prelink_einfo;
	if (vm_kernel_slid_top < vm_kernel_top) {
		vm_kernel_slid_top = vm_kernel_top;
	}
	vm_page_kernelcache_count = (unsigned int) (atop_64(vm_kernel_top - vm_kernel_base));
}

/*
 * Basic VM initialization (called by i386_init() exactly like the stock one).
 */
void
i386_vm_init(uint64_t   maxmem,
    boolean_t  IA32e,
    boot_args  *args)
{
	pmap_memory_region_t *r = &pmap_memory_regions[0];
	uint64_t ram_lo, ram_hi, lo, hi;

	(void)args;      /* no EFI memory map: RAM layout comes from um_bi */
	PE_parse_boot_argn("memmap", &memmap, sizeof(memmap));

	um_vm_segments();
	vm_set_page_size();

	/* ---- physical memory ---- */
	ram_lo = um_bi.phys_base;
	ram_hi = um_bi.phys_base + um_bi.phys_size;
	lo = round_page_64(um_bi.phys_free);
	hi = trunc_page_64(um_bi.phys_avail_end);
	if (lo < ram_lo || hi > ram_hi || lo >= hi || (ram_lo & PAGE_MASK)) {
		um_early_putx("um_vm_init: phys_base ", um_bi.phys_base);
		um_early_putx("um_vm_init: phys_size ", um_bi.phys_size);
		um_early_putx("um_vm_init: phys_free ", um_bi.phys_free);
		um_early_putx("um_vm_init: phys_avail_end ", um_bi.phys_avail_end);
		um_fatal("um_vm_init: inconsistent RAM layout in um_boot_info");
	}
	if (atop_64(hi) - 1 > (uint64_t)PPNUM_MAX) {
		um_fatal("um_vm_init: RAM above the 32-bit ppnum_t range");
	}

	/* physmap (i386/pmap.h PHYSMAP_PTOV): pvaddr = pa + physmap_base, must be < physmap_max */
	physmap_base = (uint64_t)(uintptr_t)um_bi.physmap - um_bi.phys_base;
	physmap_max = (uint64_t)(uintptr_t)um_bi.physmap + um_bi.phys_size;
	{
		/* P-S4: the host's DAX window follows RAM in the physmap (um_dax.c) */
		extern uint64_t um_dax_early_window(uint64_t ram_end);
		extern uint64_t um_slide_early_window(uint64_t prev_end);
		uint64_t dax = um_dax_early_window(um_bi.phys_base + um_bi.phys_size);
		physmap_max += dax;
		/* P-S9: then the slide window (um_slide.c) */
		uint64_t slide = um_slide_early_window(um_bi.phys_base + um_bi.phys_size + dax);
		physmap_max += slide;
		/* P-G8: then the GPU window (um_gpumem.c; from boot_ext only) */
		extern uint64_t um_gpumem_early_window(uint64_t prev_end);
		uint64_t gpu = um_gpumem_early_window(um_bi.phys_base + um_bi.phys_size + dax + slide);
		physmap_max += gpu;
		/* P-G1: then the native anonymous window (um_native.c; from boot_ext only) */
		extern uint64_t um_native_early_window(uint64_t prev_end);
		uint64_t nat = um_native_early_window(um_bi.phys_base + um_bi.phys_size + dax + slide + gpu);
		physmap_max += nat;
		/* BAR2: then the PCI slot's memory BAR (um_pcislot.c), the last window, or none */
		extern uint64_t um_pcimem_early_window(uint64_t prev_end);
		physmap_max += um_pcimem_early_window(um_bi.phys_base + um_bi.phys_size + dax + slide + gpu + nat);
	}

	pmap_memory_region_count = pmap_memory_region_current = 0;
	r->base = (ppnum_t)atop_64(lo);
	r->end = (ppnum_t)(atop_64(hi) - 1);
	r->alloc_up = r->base;
	r->alloc_down = r->end;
	RESET_FRAG(r);
	r->type = kEfiConventionalMemory;
	r->attribute = EFI_MEMORY_WB;
	pmap_memory_region_count = 1;
	avail_remaining = (pmap_paddr_t)(r->end - r->base + 1);

	first_avail = lo;
	avail_start = lo;
	avail_end = hi;
	mem_actual = um_bi.phys_size;
	sane_size = mem_actual;

	if (maxmem == 0 && sane_size > KERNEL_MAXMEM) {
		maxmem = KERNEL_MAXMEM;
	}
	/* maxmem= boot-arg: trim the (single) region from the top */
	if (maxmem != 0 && maxmem < sane_size) {
		uint64_t keep = (maxmem > (lo - ram_lo)) ? atop_64(maxmem - (lo - ram_lo)) : 0;
		if (keep == 0) {
			keep = 1;
		}
		if (keep < avail_remaining) {
			r->end = (ppnum_t)(r->base + keep - 1);
			r->alloc_down = r->end;
			avail_remaining = keep;
			avail_end = ptoa_64(r->end + 1ull);
		}
		sane_size = maxmem;
	}

	if (sane_size > (4ull * GB >> 1)) {
		mem_size = (vm_size_t)(4ull * GB >> 1);
	} else {
		mem_size = (vm_size_t)sane_size;
	}
	max_mem = sane_size;
	max_mem_actual = sane_size;

	/*
	 * There is no DMA in xnu-um and all RAM is above 4 GiB "physical": keep the stock low-memory
	 * thresholds but do not reserve a lopage pool (vm_lopage_free_limit stays 0), which would
	 * never fill and makes pmap_startup() delay freeing every page.
	 */
	max_valid_low_ppnum = (ppnum_t)((2 * GB) / PAGE_SIZE);
	max_valid_dma_address = (uint64_t)4 * (uint64_t)GB;

	kprintf("xnu-um: RAM [0x%llx, 0x%llx) managed [0x%llx, 0x%llx) %llu MB, physmap %p\n",
	    ram_lo, ram_hi, (uint64_t)avail_start, (uint64_t)avail_end, sane_size / MB, um_bi.physmap);

	pmap_bootstrap(0, IA32e);
}

unsigned int
pmap_free_pages(void)
{
	return (unsigned int)avail_remaining;
}

/* no EFI "kernel reserved" ranges in xnu-um */
boolean_t
pmap_next_page_reserved(
	ppnum_t              *pn)
{
	(void)pn;
	return FALSE;
}

/*
 * Return the highest large page available. Fails once there are no more large pages.
 */
kern_return_t
pmap_next_page_large(
	ppnum_t              *pn)
{
	int                  r;
	pmap_memory_region_t *region;
	ppnum_t              frag_start;
	ppnum_t              lgpg;

	if (avail_remaining < LG_PPNUM_PAGES) {
		return KERN_FAILURE;
	}

	for (r = (int)pmap_memory_region_count - 1; r >= 0; r--) {
		region = &pmap_memory_regions[r];

		if (region->alloc_down < region->alloc_up ||
		    (region->alloc_down - region->alloc_up + 1) < LG_PPNUM_PAGES) {
			continue;
		}

		if ((region->alloc_down & LG_PPNUM_MASK) == LG_PPNUM_MASK) {
			lgpg = (region->alloc_down & ~LG_PPNUM_MASK);
		} else {
			if (region->alloc_frag_up <= region->alloc_frag_down) {
				continue;
			}
			frag_start = (region->alloc_down & ~LG_PPNUM_MASK);
			if (frag_start < region->alloc_up ||
			    frag_start - region->alloc_up < LG_PPNUM_PAGES) {
				continue;
			}
			lgpg = frag_start - LG_PPNUM_PAGES;
			region->alloc_frag_up = frag_start;
			region->alloc_frag_down = region->alloc_down;
		}

		*pn = lgpg;
		region->alloc_down = lgpg - 1;

		avail_remaining -= LG_PPNUM_PAGES;
		if (*pn + LG_PPNUM_MASK > max_ppnum) {
			max_ppnum = *pn + LG_PPNUM_MASK;
		}
		return KERN_SUCCESS;
	}
	return KERN_FAILURE;
}

/*
 * xnu-um: pmap_steal_memory() maps its pages at ascending VA, one pmap_next_page_hi() call per page. Taking each from
 * the top downwards gave every page a pa one below the previous one, so no two neighbours could share a host
 * mapping (P-M10/P-M11). Hand them out ascending from 16-page blocks taken off the top instead. The pages of the
 * last block that are never handed out stay counted in avail_remaining and go to the free list through
 * pmap_next_page() once the region proper is used up, so nothing is lost.
 */
#define UM_HI_BLOCK 16u
static ppnum_t um_hi_next, um_hi_end;   /* [next, end] of the current block; empty when next > end */

static bool
um_hi_block_take(ppnum_t *pn)
{
	if (um_hi_end == 0 || um_hi_next > um_hi_end) {
		return false;
	}
	*pn = um_hi_next++;
	if (um_hi_next > um_hi_end) {
		um_hi_next = 1;
		um_hi_end = 0;
	}
	return true;
}

boolean_t
pmap_next_page_hi(
	ppnum_t              *pn,
	boolean_t            might_free)
{
	pmap_memory_region_t *region;
	int                  n;

	if (!might_free && pmap_next_page_reserved(pn)) {
		return TRUE;
	}

	if (avail_remaining && pmap_memory_region_count == 1) {
		region = &pmap_memory_regions[0];
		bool got = um_hi_block_take(pn);
		/* the rest above the last large page (up to 511 pages, the end of vm_pages[]): one ascending block too */
		if (!got && region->alloc_frag_up <= region->alloc_frag_down) {
			um_hi_next = region->alloc_frag_up;
			um_hi_end = region->alloc_frag_down;
			region->alloc_frag_up = region->alloc_frag_down + 1;
			got = um_hi_block_take(pn);
		}
		if (!got && !(region->alloc_frag_up <= region->alloc_frag_down) && region->alloc_down >= region->alloc_up &&
		    region->alloc_down - region->alloc_up + 1 >= UM_HI_BLOCK) {
			um_hi_end = region->alloc_down;
			um_hi_next = region->alloc_down - (UM_HI_BLOCK - 1);
			region->alloc_down -= UM_HI_BLOCK;
			got = um_hi_block_take(pn);
		}
		if (got) {
			avail_remaining--;
			if (*pn > max_ppnum) {
				max_ppnum = *pn;
			}
			return TRUE;
		}
	}
	if (avail_remaining) {
		for (n = (int)pmap_memory_region_count - 1; n >= 0; n--) {
			region = &pmap_memory_regions[n];
			if (region->alloc_frag_up <= region->alloc_frag_down) {
				*pn = region->alloc_frag_down--;
			} else if (region->alloc_down >= region->alloc_up) {
				*pn = region->alloc_down--;
			} else {
				continue;
			}
			avail_remaining--;
			if (*pn > max_ppnum) {
				max_ppnum = *pn;
			}
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * xnu-um (um_pmap.c): steal 'npages' physically contiguous pages from the top of the last region
 * before the VM owns memory (pv head table). Returns the first page or 0.
 */
ppnum_t um_pmap_steal_contig(uint32_t npages);
ppnum_t
um_pmap_steal_contig(uint32_t npages)
{
	pmap_memory_region_t *region;

	if (pmap_memory_region_count == 0 || npages == 0) {
		return 0;
	}
	region = &pmap_memory_regions[pmap_memory_region_count - 1];
	if (region->alloc_frag_up <= region->alloc_frag_down ||
	    region->alloc_down < region->alloc_up ||
	    region->alloc_down - region->alloc_up + 1 < npages) {
		return 0;
	}
	region->alloc_down -= npages;
	avail_remaining -= npages;
	if (region->alloc_down + npages > max_ppnum) {
		max_ppnum = region->alloc_down + npages;
	}
	return region->alloc_down + 1;
}

void
pmap_hi_pages_done(void)
{
	pmap_memory_region_t *r;

	r = &pmap_memory_regions[pmap_memory_region_count - 1];
	pmap_high_used_top = r->end;
	if (r->alloc_frag_up <= r->alloc_frag_down) {
		pmap_high_used_bottom = r->alloc_frag_down + 1;
		pmap_middle_used_top = r->alloc_frag_up - 1;
		if (r->alloc_up <= r->alloc_down) {
			pmap_middle_used_bottom = r->alloc_down + 1;
		} else {
			pmap_high_used_bottom = r->base;
		}
	} else {
		if (r->alloc_up <= r->alloc_down) {
			pmap_high_used_bottom = r->alloc_down + 1;
		} else {
			pmap_high_used_bottom = r->base;
		}
	}
}

boolean_t
pmap_next_page(
	ppnum_t              *pn)
{
	pmap_memory_region_t *region;

	if (avail_remaining) {
		while (pmap_memory_region_current < pmap_memory_region_count) {
			region = &pmap_memory_regions[pmap_memory_region_current];
			if (region->alloc_up <= region->alloc_down) {
				*pn = region->alloc_up++;
			} else if (region->alloc_frag_up <= region->alloc_frag_down) {
				*pn = region->alloc_frag_up++;
			} else if (um_hi_block_take(pn)) {
				/* the unused rest of the last pmap_next_page_hi block */
			} else {
				pmap_memory_region_current++;
				continue;
			}
			avail_remaining--;
			if (*pn > max_ppnum) {
				max_ppnum = *pn;
			}
			return TRUE;
		}
	}
	return FALSE;
}

boolean_t
pmap_valid_page(
	ppnum_t pn)
{
	unsigned int i;
	pmap_memory_region_t *pmptr = pmap_memory_regions;

	for (i = 0; i < pmap_memory_region_count; i++, pmptr++) {
		if ((pn >= pmptr->base) && (pn <= pmptr->end)) {
			return TRUE;
		}
	}
	return FALSE;
}

bool
kernel_text_contains(vm_offset_t addr)
{
	return vm_kernel_stext <= addr && addr < vm_kernel_etext;
}
