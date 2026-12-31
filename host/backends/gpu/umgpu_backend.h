/*
 * Host GPU ("gpu0") backend: executes include/um/dev_gpu.h streams on host Vulkan.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMGPU_BACKEND_H
#define UMGPU_BACKEND_H

#include <stdint.h>
#include "../display/umdev_env.h"
#include "../../../include/um/dev_gpu.h"

struct umgpu_dev;

/* UMGPU_SLOT_CLASS_MTL slots (dev_gpu.h 1.1, P-MTL6): the gpu backend keeps the slot window (status page, ring headers)
   and validates kernel records, the metal backend (host/backends/metal) executes everything else. */
struct umgpu_mtl_slot_info {
	uint32_t slot, pid;
	struct umgpu_dev *dev;
	const struct umdev_env *env;
	struct umgpu_slot_status *st;   /* host VA of the slot window (status page first) */
	uint64_t pa, len;               /* guest-physical window [pa, pa+len): slot_offset + slot * slot_size */
	uint32_t cmd_off, resp_off;     /* ring headers, from the window start */
	uint32_t cmd_size, resp_size;   /* ring data bytes */
};
struct umgpu_mtl_ops {
	/* Called on the gpu worker thread with the device lock dropped. They may block (they wait for the metal
	   helper's ACK); the kernel record they serve completes (kring_done) only after they return. */
	int  (*slot_open)(void *ctx, const struct umgpu_mtl_slot_info *si);           /* 0 or -DE_* */
	/* 0: nothing of the slot is in use or mapped any more; -DE_IO: it may still be (the helper did not acknowledge
	   and was not reaped): the kernel must keep the slot's pages (P-MTL-CTMO) */
	int  (*slot_close)(void *ctx, uint32_t slot);
	/* segments already checked: page aligned, inside guest RAM (g_hva), sum == size */
	int  (*mem_import)(void *ctx, uint32_t slot, const struct umgpu_k_memory_import *r);   /* 0 or -DE_* */
	int  (*mem_release)(void *ctx, uint32_t slot, uint32_t id);
	/* any thread, never blocks (umgpu_notify calls it directly: no worker wakeup for MTL doorbells) */
	void (*doorbell)(void *ctx, uint32_t slot);
	void (*device_gone)(void *ctx);   /* umgpu_destroy, after every slot is closed */
	/* prom24 (UMGPU_CAP_KRING_ASYNC, used only when the kernel opted in; NULL: the synchronous calls above serve async
	   mode too, one record at a time). Called on the gpu worker with the device lock dropped; they must not wait for
	   the helper. 0: started, exactly one umgpu_kreq_done(cookie) follows, possibly before the call returns; -DE_*:
	   failed at once, no done follows; -DE_BUSY is the exception: the helper's request table is full, nothing is
	   pending, and the core keeps the record parked (unanswered, slot unchanged) and starts it again, with a new
	   cookie, after the next done or kernel doorbell. A close or release is never refused. rc 0 in done carries
	   slot_close's / mem_release's meaning: the GPU work is finished and the helper has unmapped everything. A helper that dies completes its requests with -DE_IO only
	   after it is reaped (its mappings are gone). Slot numbers are reused over time: match by cookie. */
	int  (*slot_close_start)(void *ctx, uint32_t slot, uint64_t cookie);
	int  (*mem_release_start)(void *ctx, uint32_t slot, uint32_t id, uint64_t cookie);
};

/* Completion of a *_start call: any thread, except from inside a umgpu_mtl_ops call, and without holding a lock that
   an ops call takes (doorbell runs under the device lock). It only marks the request and wakes the gpu worker, which
   answers the kernel: it takes the device lock briefly and never waits for the helper. An unknown or already completed
   cookie is ignored and counted (ka_bad_cookies). Valid until umgpu_destroy has called device_gone and returned. */
void umgpu_kreq_done(struct umgpu_dev *d, uint64_t cookie, int rc);

struct umgpu_config {
	uint32_t nslots;           /* 0: 16 */
	uint32_t cmd_ring_size;    /* power of two, 0: 512 KiB */
	uint32_t resp_ring_size;   /* power of two, 0: 64 KiB */
	uint32_t kring_size;       /* power of two, 0: 64 KiB */
	int      force_shadow;     /* 1: never import guest pages, mirror them (also env UMGPU_FORCE_SHADOW=1) */
	int      validation;       /* 1: enable VK_LAYER_KHRONOS_validation if present */
	const char *device_match;  /* substring of VkPhysicalDeviceProperties.deviceName, NULL = first */
	/* UMGPU_OP_PRESENT sink (display backend). pixels valid only during the call. */
	void (*present)(void *ctx, uint32_t display, uint32_t plane, const void *pixels, uint32_t w,
	                uint32_t h, uint32_t stride, uint32_t umdisp_format);
	void *present_ctx;
	/* UMGPU_SLOT_CLASS_MTL slots: NULL -> K_SLOT_OPEN with class MTL fails with ENODEV */
	const struct umgpu_mtl_ops *mtl;
	void *mtl_ctx;
	int verbose;
};

uint64_t umgpu_shm_size(const struct umgpu_config *cfg);
/* optional, at host start: run Vulkan instance/device creation on a thread so umgpu_create only joins it */
int  umgpu_prewarm(const struct umgpu_config *cfg);
/* returns 0 or -errno; on failure *why gets a static string */
int  umgpu_create(const struct umdev_env *env, const struct umgpu_config *cfg, struct umgpu_dev **out,
                  const char **why);
void umgpu_notify(struct umgpu_dev *d, uint32_t queue);   /* doorbell; never blocks */
void umgpu_destroy(struct umgpu_dev *d);
/* P-EX1 one line to stderr, at most once per device: "umgpu: exit summary (WHY): held= dropped= timed_out= failed=
   open_slots= live_imports=" (batches held for their waits and dropped, worker waits that hit the limit, failed
   slots: totals; open slots and kernel imports not yet released: now). umgpu_destroy prints it first ("device close");
   the host's exit report calls it at platform halt. Lock-free reads, no waits, no teardown: safe while a slot is
   stuck. No line (a killed host) means unknown, not 0. */
void umgpu_exit_summary(struct umgpu_dev *d, const char *why);
/* block until all rings are drained and all submitted GPU work completed (tests, shutdown); -EIO: GPU progress lost.
   Held work (a batch whose wait nothing queued will meet) is not counted: it may never be released. */
int  umgpu_idle(struct umgpu_dev *d, uint64_t timeout_ns);
const char *umgpu_device_name(struct umgpu_dev *d);
/* OR slot_bits (bit s = slot s, s < 63) into irq_slots and raise the irq line; any thread (P-MTL6) */
void umgpu_slots_irq(struct umgpu_dev *d, uint64_t slot_bits);

#endif
