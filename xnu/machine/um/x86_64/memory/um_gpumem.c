/*
 * xnu-um x86_64: the GPU memory window (P-G6.1 / P-G8, include/um/PROPOSALS.md).
 *
 * The host has a memfd of its own behind its own guest-physical window, after the slide window:
 * boot_ext.gpu_base / gpu_size (P-BI1, UM_BOOTEXT_HAVE_GPU) is the kernel's part. The part after it is the host's: the
 * display's shared memory lives there, and um_pmap.c (um_pa_is_mirrorable) accepts it because this window exists. The
 * window is sparse on the host (memory only for pages written) and is mapped linearly in the physmap, so phystokv(pa)
 * works for it.
 *
 * Window pages are not vm_page-managed: no vm_page_t, not on any free list, never paged or compressed. User
 * mappings (as_map of window pa) are unmanaged in the pmap (no pv heads, no ref/mod emulation), like device memory
 * that the host can mirror (um_pa_is_mirrorable).
 *
 * Nobody hands out pages of the kernel's part: the GPU driver and its allocator were removed on 31 Dec 2026. The only
 * page in use is the first one, for um_copypv_selftest at boot.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/misc_protos.h>
#include <kern/startup.h>
#include <pexpert/pexpert.h>
#include "um_private.h"

uint64_t um_gpumem_base, um_gpumem_size;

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
	return s;
}

void um_copypv_selftest(uint64_t pa);   /* um_copyio.c: copypv through a window alias */

static void
um_gpumem_start(void)
{
	if (um_gpumem_size == 0) {
		printf("xnu-um gpumem: no GPU window\n");
		return;
	}
	printf("xnu-um gpumem: window [%#llx, %#llx) %llu MiB\n", um_gpumem_base, um_gpumem_base + um_gpumem_size,
	    um_gpumem_size >> 20);
	/* the first page belongs to the self-test alone: whoever starts to use the kernel's part must leave it out */
	um_copypv_selftest(um_gpumem_base);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_gpumem_start);
