/*
 * xnu-um x86_64: the GPU memory window allocator (P-G6.1 / P-G8, include/um/PROPOSALS.md).
 *
 * The host has a memfd of its own behind its own guest-physical window, after the slide window:
 * boot_ext.gpu_base / gpu_size (P-BI1, UM_BOOTEXT_HAVE_GPU), the kernel-allocatable part only. The part after it is the
 * host's: the display's shared memory lives there. The window is sparse on the host (memory only for pages written)
 * and is mapped linearly in the physmap, so phystokv(pa) works for it.
 *
 * Window pages are not vm_page-managed: no vm_page_t, not on any free list, never paged or compressed. User
 * mappings (as_map of window pa) are unmanaged in the pmap (no pv heads, no ref/mod emulation), like device memory
 * that the host can mirror (um_pa_is_mirrorable).
 *
 * The GPU driver this allocator was written for was removed on 31 Dec 2026. Its only user now is um_copypv_selftest
 * (um_copyio.c). Declared in um_private.h:
 *   kern_return_t um_gpumem_alloc(uint64_t size, uint64_t align, uint64_t *pa);
 *       size: bytes, rounded up to pages; align: 0 or a power of two >= PAGE_SIZE.
 *       Returns KERN_SUCCESS and *pa, KERN_RESOURCE_SHORTAGE (no run free), KERN_INVALID_ARGUMENT, or
 *       KERN_NOT_SUPPORTED (no window). The pages read as zero (the window starts as one host hole and every free
 *       punches its pages). May block (mutex); not from interrupt context.
 *   void um_gpumem_free(uint64_t pa, uint64_t size);
 *       Gives the run back and asks the host to drop its pages (phys_discard), so freed GPU memory stops costing
 *       host memory. May block.
 *   bool um_gpumem_window(uint64_t *base, uint64_t *size);   bool um_pa_is_gpumem(uint64_t pa);
 * Sized on demand: nothing is reserved up front and guest RAM is never used.
 * Counters: sysctl machdep.um.gpumem ("size:.. inuse:.. peak:.. allocs:.. frees:.. fails:..", bytes / calls).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include "um_private.h"

uint64_t um_gpumem_base, um_gpumem_size;
uint64_t um_gpumem_st_inuse, um_gpumem_st_peak, um_gpumem_st_allocs, um_gpumem_st_frees, um_gpumem_st_fails;

static uint64_t *um_gpumem_map;         /* one bit per page, 1 = in use */
static uint32_t um_gpumem_npn;
static bool um_gpumem_ready;
static LCK_GRP_DECLARE(um_gpumem_grp, "um_gpumem");
static LCK_MTX_DECLARE(um_gpumem_lock, &um_gpumem_grp);

/*
 * Called from um_vm_init (early, before kalloc) with the end of the window before it (slide, DAX or RAM): returns
 * the size to add to physmap_max. The window must start there and be 2 MiB aligned (P-G8 layout).
 */
uint64_t um_gpumem_early_window(uint64_t prev_end);
uint64_t
um_gpumem_early_window(uint64_t prev_end)
{
	uint64_t b, s;

	if (!UM_BEXT_HAS(gpu_size) || !(um_bext->flags & UM_BOOTEXT_HAVE_GPU) || um_bext->gpu_size == 0) {
		return 0;
	}
	b = um_bext->gpu_base;
	s = um_bext->gpu_size;
	if (b != prev_end || ((b | s) & ((2ull << 20) - 1)) != 0 || atop_64(b + s) > (uint64_t)PPNUM_MAX ||
	    atop_64(s) > UINT32_MAX) {
		return 0;
	}
	um_gpumem_base = b;
	um_gpumem_size = s;
	um_gpumem_npn = (uint32_t)atop_64(s);
	return s;
}

bool um_pa_is_gpumem(uint64_t pa);
bool
um_pa_is_gpumem(uint64_t pa)
{
	return pa - um_gpumem_base < um_gpumem_size;
}

bool um_gpumem_window(uint64_t *base, uint64_t *size);
bool
um_gpumem_window(uint64_t *base, uint64_t *size)
{
	if (!um_gpumem_ready) {
		return false;
	}
	*base = um_gpumem_base;
	*size = um_gpumem_size;
	return true;
}

void um_copypv_selftest(void);  /* um_copyio.c: copypv through a window alias (runs once the window is up) */

static void
um_gpumem_start(void)
{
	if (um_gpumem_size == 0) {
		printf("xnu-um gpumem: no GPU window\n");
		return;
	}
	um_gpumem_map = kalloc_data(((size_t)um_gpumem_npn + 63) / 64 * sizeof(uint64_t), Z_WAITOK | Z_ZERO);
	if (um_gpumem_map == NULL) {
		printf("xnu-um gpumem: off (no memory for the bitmap)\n");
		return;
	}
	um_gpumem_ready = true;
	printf("xnu-um gpumem: window [%#llx, %#llx) %llu MiB\n", um_gpumem_base, um_gpumem_base + um_gpumem_size,
	    um_gpumem_size >> 20);
	um_copypv_selftest();
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_gpumem_start);

static inline bool
um_gpumem_bit(uint32_t i)
{
	return (um_gpumem_map[i >> 6] >> (i & 63)) & 1;
}

static void
um_gpumem_bits(uint32_t i, uint32_t n, bool set)
{
	for (uint32_t j = i; j < i + n; j++) {
		if (set) {
			um_gpumem_map[j >> 6] |= 1ull << (j & 63);
		} else {
			um_gpumem_map[j >> 6] &= ~(1ull << (j & 63));
		}
	}
}

/* first fit of n pages at a multiple of alignment a (pages); UINT32_MAX if none (lock held) */
static uint32_t
um_gpumem_find(uint32_t n, uint32_t a)
{
	uint32_t i = 0;

	while (i + n <= um_gpumem_npn) {
		uint32_t j;

		/* skip whole in-use words quickly */
		if ((i & 63) == 0 && um_gpumem_map[i >> 6] == ~0ull) {
			i += 64;
			i = (i + a - 1) / a * a;
			continue;
		}
		for (j = 0; j < n && !um_gpumem_bit(i + j); j++) {
		}
		if (j == n) {
			return i;
		}
		i = (i + j + 1 + a - 1) / a * a;        /* past the page in use, next aligned start */
	}
	return UINT32_MAX;
}

kern_return_t um_gpumem_alloc(uint64_t size, uint64_t align, uint64_t *pa);
kern_return_t
um_gpumem_alloc(uint64_t size, uint64_t align, uint64_t *pa)
{
	uint64_t n, a;
	uint32_t i;

	if (!um_gpumem_ready) {
		return KERN_NOT_SUPPORTED;
	}
	if (pa == NULL || size == 0 || size > um_gpumem_size || (align != 0 && ((align & (align - 1)) != 0 ||
	    align < PAGE_SIZE || align > um_gpumem_size))) {
		return KERN_INVALID_ARGUMENT;
	}
	n = atop_64(round_page_64(size));
	a = align != 0 ? atop_64(align) : 1;
	lck_mtx_lock(&um_gpumem_lock);
	i = um_gpumem_find((uint32_t)n, (uint32_t)a);
	if (i == UINT32_MAX) {
		um_gpumem_st_fails++;
		lck_mtx_unlock(&um_gpumem_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	um_gpumem_bits(i, (uint32_t)n, true);
	um_gpumem_st_allocs++;
	um_gpumem_st_inuse += ptoa_64(n);
	if (um_gpumem_st_inuse > um_gpumem_st_peak) {
		um_gpumem_st_peak = um_gpumem_st_inuse;
	}
	lck_mtx_unlock(&um_gpumem_lock);
	*pa = um_gpumem_base + ptoa_64(i);
	return KERN_SUCCESS;
}

void um_gpumem_free(uint64_t pa, uint64_t size);
void
um_gpumem_free(uint64_t pa, uint64_t size)
{
	int64_t (*discard)(uint64_t, uint64_t) = um_hostop_v6(phys_discard);
	uint64_t n;
	uint32_t i;

	if (!um_gpumem_ready || size == 0) {
		return;
	}
	n = atop_64(round_page_64(size));
	if ((pa & PAGE_MASK) != 0 || !um_pa_is_gpumem(pa) || pa + ptoa_64(n) > um_gpumem_base + um_gpumem_size) {
		panic("um_gpumem_free: [%#llx, +%#llx) is not in the GPU window", pa, size);
	}
	i = (uint32_t)atop_64(pa - um_gpumem_base);
	/*
	 * Punch first, then mark free: a new owner of these pages must find them zero. The host drops its copy
	 * (fallocate PUNCH_HOLE on the GPU memfd); without the op, zero them here instead.
	 */
	if (discard == NULL || discard(pa, ptoa_64(n)) != 0) {
		bzero(um_phystokv(pa), (size_t)ptoa_64(n));
	}
	lck_mtx_lock(&um_gpumem_lock);
	for (uint32_t j = i; j < i + n; j++) {
		if (!um_gpumem_bit(j)) {
			panic("um_gpumem_free: page %#llx of [%#llx, +%#llx) is not allocated",
			    um_gpumem_base + ptoa_64(j), pa, size);
		}
	}
	um_gpumem_bits(i, (uint32_t)n, false);
	um_gpumem_st_frees++;
	um_gpumem_st_inuse -= ptoa_64(n);
	lck_mtx_unlock(&um_gpumem_lock);
}
