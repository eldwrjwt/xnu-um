/*
 * Host-side device backend environment: what the host runtime hands to a ring backend when the
 * kernel calls ops->dev_open(). Shared by the display, input and gpu backends. Filled from host/runtime
 * (um_dev_register's prefilled um_dev_info + um_physmem_*) by umdev_env_from_info() in display_module.c,
 * and by hand in tests/gpu (memfd fake guest RAM), which keeps the backends testable without the runtime.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMDEV_ENV_H
#define UMDEV_ENV_H

#include <stdint.h>

struct umdev_env {
	void    *shm;            /* host VA of the device's shared window (inside guest RAM) */
	uint64_t shm_size;
	uint64_t shm_pa;         /* its guest-physical address */
	/* guest-physical -> host VA for [pa, pa+len), NULL unless entirely inside guest RAM or the GPU window */
	void  *(*pa_to_hva)(void *ctx, uint64_t pa, uint64_t len);
	int      ram_fd;         /* memfd backing guest RAM (for contiguous remaps), -1 if unavailable */
	uint64_t ram_phys_base;  /* pa of ram_fd offset 0 */
	uint64_t ram_size;
	void   (*raise_irq)(void *ctx);  /* raise this device's irq line; callable from any host thread */
	void    *ctx;
	/* Optional exact write tracking of guest RAM (runtime/skas: userfaultfd async write-protect on every task mapping
	   + PAGEMAP_SCAN, proposal P-G7). Reports, through cb, every guest-physical run in [pa, pa+len) written since the
	   previous call for the same range, and re-arms it. Returns 0, or <0 if tracking is unavailable for the range (the
	   caller then scans the pixels itself). NULL: unavailable. */
	int    (*dirty_pages)(void *ctx, uint64_t pa, uint64_t len, void (*cb)(void *arg, uint64_t pa, uint64_t len),
	                      void *arg);
	/* P-G8 GPU memory window (own memfd, never the RAM memfd): [gpu_phys_base, + gpu_size) is gpu_fd at offset
	   pa - gpu_phys_base. gpu_size == 0: no window (gpu_fd is then meaningless). pa_to_hva covers it as well. */
	int      gpu_fd;
	uint64_t gpu_phys_base;
	uint64_t gpu_size;
	/* With dirty_pages: register the guest-physical window to track (the display's VRAM), once, before any task maps
	   it. 0 or <0 (then dirty_pages is not used). NULL: no registration needed. Last: positional initializers in
	   tests/gpu stay valid. */
	int    (*track_pages)(void *ctx, uint64_t pa, uint64_t len);
};

#endif
