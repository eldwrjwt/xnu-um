/*
 * Glue between the GPU backend and host/runtime (UM_HOST_MODULE, um_dev_register).
 *
 *   --gpu [device=<substring of the Vulkan device name>][,shadow=1][,slots=<n>][,validation=1][,off=1][,metal=0]
 *         [,prewarm=0][,window=0]
 *
 * window (P-G8, default 1): gpu0's shm (header, kring, slot rings) comes from the GPU window's host part instead of
 * guest RAM, and UMGPU then allocates AllocMemory from the window too (um_gpumem_alloc). The metal hooks refuse MTL
 * slots outside the window, so window=0 (shm in host-reserved RAM) leaves only Vulkan slots working.
 *
 * Registers "gpu0" (include/um/dev_gpu.h). Vulkan is loaded (dlopen libvulkan.so.1) only when the kernel opens
 * the device (UMGPUAccelerator: ops->dev_open("gpu0")); without a Vulkan 1.3 driver the open fails with ENXIO.
 * PRESENT goes to display0 (host/backends/display/display_module.c) when that is open.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "runtime/runtime.h"
#include "umgpu_backend.h"
#include "../display/umdisplay.h"

void umdev_env_from_info(struct umdev_env *e, const struct um_dev_info *info);  /* display_module.c */
/* UMGPU_SLOT_CLASS_MTL hooks from host/backends/metal (P-MTL6); weak so the gpu module builds without it */
const struct umgpu_mtl_ops *umtl_gpu_hooks(void **ctx) __attribute__((weak));

static struct umgpu_config g_cfg;
static char g_match[128];
static struct umgpu_dev *g_gpu;

static void present(void *ctx, uint32_t display, uint32_t plane, const void *pixels, uint32_t w, uint32_t h,
                    uint32_t stride, uint32_t fmt)
{
	(void)ctx;
	struct umdisp_dev *d = umdisp_module_device();
	if (d && display == 0)
		umdisp_present_external(d, plane, pixels, w, h, stride, fmt);
}

static int64_t gpu_open(void *ctx, struct um_dev_info *info)
{
	(void)ctx;
	if (g_gpu)
		return -16; /* EBUSY: one opener (UMGPUAccelerator) */
	struct umdev_env env;
	umdev_env_from_info(&env, info);
	const char *why = NULL;
	struct umgpu_dev *d = NULL;
	int r = umgpu_create(&env, &g_cfg, &d, &why);
	if (r < 0 || !d) {
		um_log("gpu0: unavailable: %s", why ? why : "umgpu_create failed");
		return -6; /* ENXIO */
	}
	__atomic_store_n(&g_gpu, d, __ATOMIC_RELEASE);
	um_log("gpu0: %s, shm %#llx+%#llx, irq %u", umgpu_device_name(d), (unsigned long long)info->shm_pa,
	       (unsigned long long)info->shm_size, info->irq_line);
	return 0;
}

static void gpu_notify(void *ctx, uint32_t q)
{
	(void)ctx;
	struct umgpu_dev *d = __atomic_load_n(&g_gpu, __ATOMIC_ACQUIRE);
	if (d)
		umgpu_notify(d, q);
}

/* P-EX1: at the host's normal exit (platform halt) the device is never closed, so umgpu_destroy's summary line would
   not print: this exit report prints it instead (once: whichever comes first). It only reads counters. g_report_busy
   and g_gpu (seq_cst, Dekker style) keep gpu_close from freeing the device while the report reads it. */
static int g_report_busy;

static void gpu_exit_report(void)
{
	__atomic_store_n(&g_report_busy, 1, __ATOMIC_SEQ_CST);
	struct umgpu_dev *d = __atomic_load_n(&g_gpu, __ATOMIC_SEQ_CST);
	if (d)
		umgpu_exit_summary(d, "platform halt");
	__atomic_store_n(&g_report_busy, 0, __ATOMIC_SEQ_CST);
}

static int64_t gpu_close(void *ctx)
{
	(void)ctx;
	struct umgpu_dev *d = __atomic_exchange_n(&g_gpu, NULL, __ATOMIC_SEQ_CST);
	if (!d)
		return 0;
	while (__atomic_load_n(&g_report_busy, __ATOMIC_SEQ_CST))
		usleep(1000);   /* the exit report is printing; the process exits right after it */
	umgpu_destroy(d);   /* prints the summary line first unless the exit report already did */
	return 0;
}

static void gpu_install(struct um_hostops *ops)
{
	(void)ops;
	const char *o = um_opt_get("gpu", 0);
	char v[64];
	int prewarm = 1;   /* Vulkan init in parallel with the kernel boot (umgpu_prewarm) */
	int window = 1;    /* P-G8: shm in the GPU window (see the top comment) */
	memset(&g_cfg, 0, sizeof(g_cfg));
	if (o) {
		if (um_opt_kv(o, "off", v, sizeof(v)) && atoi(v))
			return;
		if (um_opt_kv(o, "device", g_match, sizeof(g_match)))
			g_cfg.device_match = g_match;
		if (um_opt_kv(o, "shadow", v, sizeof(v)))
			g_cfg.force_shadow = atoi(v);
		if (um_opt_kv(o, "validation", v, sizeof(v)))
			g_cfg.validation = atoi(v);
		if (um_opt_kv(o, "slots", v, sizeof(v)))
			g_cfg.nslots = (uint32_t)strtoul(v, NULL, 0);
		if (um_opt_kv(o, "prewarm", v, sizeof(v)))
			prewarm = atoi(v);
		if (um_opt_kv(o, "window", v, sizeof(v)))
			window = atoi(v);
	}
	if (umtl_gpu_hooks && !(o && um_opt_kv(o, "metal", v, sizeof(v)) && !atoi(v)))
		g_cfg.mtl = umtl_gpu_hooks(&g_cfg.mtl_ctx);
	if (g_cfg.nslots > UMGPU_MAX_SLOTS)
		g_cfg.nslots = UMGPU_MAX_SLOTS;
	g_cfg.present = present;
	g_cfg.verbose = um_verbose;
	struct um_dev_backend be = { .name = "gpu0", .type = UMGPU_DEV_TYPE, .nqueues = 1 + UMGPU_MAX_SLOTS,
	                             .shm_size = umgpu_shm_size(&g_cfg), .open = gpu_open, .notify = gpu_notify,
	                             .close = gpu_close };
#ifdef UM_HAVE_GPU_WINDOW
	if (window)
		be.shm_where = UM_DEV_SHM_GPU; /* the runtime falls back to RAM, with a log line, without a window */
#else
	if (window)
		um_log("gpu: window=1 ignored: this runtime has no GPU window (P-G8)");
#endif
	if (um_dev_register(&be)) {
		um_log("gpu: device registry full");
		return;
	}
	if (um_exit_report_register(gpu_exit_report))
		um_log("gpu: exit report table full: no GPU summary line at platform halt");
	if (prewarm && umgpu_prewarm(&g_cfg))
		um_log("gpu: prewarm thread failed; Vulkan initialises at open");
}
UM_HOST_MODULE(gpu, 310, gpu_install);
