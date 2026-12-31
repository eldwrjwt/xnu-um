/*
 * "vkdirect": a UMTL engine on plain Vulkan 1.3 (no shader translator). It covers the M2 surface: buffers, textures,
 * command buffers, render passes that clear or store, and blits. Guest buffers are imported zero-copy
 * (VK_EXT_external_memory_host over the helper's contiguous mapping of the memory object). Shared linear textures
 * get a private optimal image ("shadow") synced by counted GPU copies. Engine-neutral callers see only
 * struct umtl_engine_ops (umtl_decode.h); a shader-capable engine (metal2vulkan, Indium) plugs in the same way.
 *
 * Threads: everything runs on the caller's (helper main) thread, except completions: one internal thread waits on
 * the device timeline and calls uvk_slot_hooks.complete. Garbage is freed by uvk_collect on the main thread.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_VK_H
#define UMTL_VK_H

#include <stdint.h>
#include "umtl_decode.h"

struct uvk_dev;
struct uvk_mem;
struct uvk_slot;

struct uvk_info {
	char     name[64];
	uint32_t vendor_id, device_id;
	uint64_t device_local_bytes;
	uint8_t  cache_uuid[16];   /* h24: VkPhysicalDeviceProperties.pipelineCacheUUID (Mesa: from its build id) */
	uint32_t driver_version;
	int      cpu;               /* h29: VK_PHYSICAL_DEVICE_TYPE_CPU */
};

/* match: substring of the device name, NULL/"" = first device with Vulkan 1.3 and VK_EXT_external_memory_host */
int  uvk_create(const char *match, int validate, struct uvk_dev **out, struct uvk_info *info, const char **why);
void uvk_destroy(struct uvk_dev *d);
int  uvk_warmup(struct uvk_dev *d);              /* clear, built-in pipeline draw, copy, waited: JIT and driver
                                                    pools exist after (call before the sandbox) */
int  uvk_collect_fd(struct uvk_dev *d);          /* readable when uvk_collect has work */
void uvk_collect(struct uvk_dev *d);             /* free resources of completed work (main thread) */

/* A guest memory object: hva/size page aligned, mapped by the caller until uvk_mem_release returns. */
int  uvk_mem_import(struct uvk_dev *d, void *hva, uint64_t size, int readonly, struct uvk_mem **out);
/* waits for submitted GPU work, revokes every buffer/texture on it (later use: ENOENT), drops the import */
void uvk_mem_release(struct uvk_dev *d, struct uvk_mem *m);

struct uvk_slot_hooks {
	struct uvk_mem *(*mem_get)(void *ctx, uint32_t mem_id);              /* main thread */
	void (*complete)(void *ctx, uint32_t fence_index, uint64_t value);  /* completion thread, in submit order */
	/* the answer to a RENDER_PSO_CREATE the engine deferred (resp->status was UMTL_PSO_DEFERRED): main thread,
	   from uvk_pso_poll; never called after uvk_slot_destroy began. NULL: this slot's pipelines are built inline */
	void (*pso_done)(void *ctx, const struct umtl_resp_pso *resp);
	void *ctx;
	struct umtl_stats *st;   /* the slot's counters; the engine adds completions, gpu_copy_bytes, gpu_busy_ns */
};
/* any thread: device-level create calls only (a command pool, a host buffer), none takes lavapipe's queue lock */
struct uvk_slot *uvk_slot_create(struct uvk_dev *d, const struct uvk_slot_hooks *h);
/* call after umtl_slot_fini: waits until the slot's work completed and every complete() call returned (main thread) */
void uvk_slot_destroy(struct uvk_slot *s);
/* a slot uvk_slot_create made that nothing used (its open failed after it): no wait, no device-wide step; any thread */
void uvk_slot_discard(struct uvk_slot *s);

/* M3: render pipelines translated by the broker (umtl_xlat.h); without one, pipelines are refused with a reason */
struct uxl;
void uvk_set_xlat(struct uvk_dev *d, struct uxl *x);
/* h13 (wire 0.8): the RESP_FORMATS record for this device, sent once per slot after HELLO; its size, 0 if cap is short */
uint32_t uvk_fmt_record(struct uvk_dev *d, void *buf, uint32_t cap);
/* h14 (wire 0.9): the RESP_TEXLIMITS record (same formats and order), sent right after it; its size, 0 if cap is short */
uint32_t uvk_texlimits_record(struct uvk_dev *d, void *buf, uint32_t cap);
/* Asynchronous pipelines: one worker thread translates (broker round trip) and builds every new pipeline, so a
   slot's first SkyLight pipeline does not stall the other slots' rings. Call after uvk_set_xlat and before the
   sandbox (it creates the thread and an eventfd). Without it, pipelines are built inline on the main thread. */
int  uvk_pso_async_start(struct uvk_dev *d);
/* the driver's pipeline cache (VkPipelineCache), kept by the broker next to the translations when the disk cache is
   on: load after uvk_set_xlat and before uvk_warmup; save at shutdown (after the slots closed). Data for another
   device or driver version has another name; Vulkan checks the header too. */
int  uvk_pso_cache_load(struct uvk_dev *d);      /* bytes loaded (0: started empty) */
void uvk_pso_cache_save(struct uvk_dev *d);
int  uvk_pso_fd(struct uvk_dev *d);              /* readable when uvk_pso_poll has answers; -1 without the worker */
void uvk_pso_poll(struct uvk_dev *d);            /* main thread: finish built pipelines, answer their waiters */
uint32_t uvk_pso_evict_unused(struct uvk_dev *d); /* cached pipelines nothing uses: freed; returns how many */
/* h10: the pipeline cache while slots are open. A cached pipeline no PSO object or in-flight command buffer holds
   ("unreferenced") is freed once unused (no lookup, no release) for max_age_ns, and the least recently used ones
   beyond max_unref; referenced pipelines always stay. A freed one costs a VkPipeline build again (the translation
   stays in the disk cache). uvk_pso_trim_due: when uvk_pso_trim has work (0: none until a pipeline is released);
   uvk_pso_trim: run it (main thread), returns how many it freed. */
void uvk_pso_trim_policy(struct uvk_dev *d, uint64_t max_age_ns, uint32_t max_unref);
uint64_t uvk_pso_trim_due(const struct uvk_dev *d);
/* h26: also free unreferenced pipelines (least recently used first) while they and the idle VkPipelines are
   estimated above cap_bytes (0: no byte cap) */
void uvk_pso_cap_policy(struct uvk_dev *d, uint64_t cap_bytes);
/* h26: lavapipe frees a VkPipeline a command buffer used only at its next queue submit. uvk_pipe_wake (main
   thread, after trims): when VkPipelines were destroyed since the last wake, an empty submit and a fence-only one;
   1 if it submitted. uvk_pipe_wake_done: 1 once that ran (lavapipe freed them; the caller gives the heap back),
   *n = how many VkPipelines it covered. uvk_pipe_wake_policy: on (default) or off. */
void uvk_pipe_wake_policy(struct uvk_dev *d, int on);
int uvk_pipe_wake(struct uvk_dev *d);
int uvk_pipe_wake_pending(const struct uvk_dev *d);
int uvk_pipe_wake_done(struct uvk_dev *d, uint32_t *n);
uint32_t uvk_pso_trim(struct uvk_dev *d, uint64_t now_ns);
struct uvk_pso_stats {
	uint32_t entries, unref, pending;
	uint64_t bytes, unref_bytes;     /* estimates: malloc in use grown across each VkPipeline build (worker) */
	uint64_t oldest_unref_ns;        /* age of the least recently used unreferenced one (0: none) */
	uint64_t trimmed, trimmed_bytes; /* freed by uvk_pso_trim / evict so far, and their estimates */
	uint64_t capped, cap_bytes;      /* h26: of them, freed by the byte cap; the cap (0: none) */
	uint64_t wakes;                  /* h26: lavapipe wakes after trims */
	/* h15: VkPipelines of translated render pipelines: alive now, made so far, and pipelines that found one made */
	uint32_t vk_live;
	uint64_t vk_built, vk_shared;
	uint32_t vk_idle;                /* h16: kept VkPipelines no pipeline uses; revived: a pipeline made again found one */
	uint64_t vk_idle_bytes, vk_revived, vk_idle_dropped;
	/* h16 prewarm: recipes loaded, VkPipelines it built (and skipped: there already), found by a pipeline */
	uint32_t pre_loaded, pre_built, pre_skipped, pre_failed;
	uint64_t pre_used, pre_ns;
	int pre_done, rec_saved;
	uint32_t rec_n;
	uint32_t settles, settled;       /* h17: settle runs so far; 1: settled now (no idle tier until a new pipeline) */
	uint64_t settle_dropped;
};
uint32_t uvk_pso_workers(const struct uvk_dev *d);   /* h15: pipeline worker threads (0: builds inline) */
const char *uvk_pso_share_mode(const struct uvk_dev *d);   /* h15: what shared VkPipelines leave dynamic */
/* h15: a second concurrent build starts only while vmdata_kib() + headroom stays under limit_kib (RLIMIT_DATA);
   call after uvk_pso_async_start; vmdata_kib may be called from the workers (thread-safe, -1: unknown) */
void uvk_pso_mem_gate(struct uvk_dev *d, long (*vmdata_kib)(void), uint64_t limit_kib);
uint64_t uvk_pso_gated(struct uvk_dev *d);   /* builds that waited for the gate so far */
/* h16: load the last boot's pipeline recipes (disk cache only) and build their VkPipelines on an idle-priority thread,
   kept idle for the pipelines that need them; record this boot's most expensive ones. Before the sandbox, after the
   gate. 0 started, 1 nothing to prewarm, 2 no idle-priority thread (recording on for both), <0 off */
int uvk_pso_prewarm_start(struct uvk_dev *d);
/* h18: one slow command buffer (>= 200 ms of its own execution) formatted into out, its slot's hooks ctx in *ctx;
   0: none queued. Main thread. */
int uvk_slow_take(struct uvk_dev *d, void **ctx, char *out, size_t cap);
/* P-MTLT1 (measurement only): open /proc/self/task/<tid>/schedstat of the threads alive now, before the sandbox; the
   slow-command-buffer line then carries their run-queue delay. Returns the number opened (at most 16). Built only with
   UMTL_RQ_SAMPLE=1 (measurement builds); the default build opens no /proc/self/task files and returns 0 here. */
#ifndef UMTL_RQ_SAMPLE
#define UMTL_RQ_SAMPLE 0
#endif
int uvk_rq_open(void);
int uvk_rq_threads(void);   /* threads seen by uvk_rq_open */
/* h28 / P-MTL-KA: XNU_UM_METALD_REL_WIDE=1 (the old device-wide waits for a release and a slot close) is read only in
   builds with UMTL_TEST_REL_WIDE=1 (test builds); the default build always waits narrowly and never reads it */
#ifndef UMTL_TEST_REL_WIDE
#define UMTL_TEST_REL_WIDE 0
#endif
/* P-MTL-KA fix 2 (test builds, UMTL_TEST_LIVE=1): VkSamplers and VkImageViews alive now, and garbage entries queued,
   after collecting what retired (main thread). metald prints them on each STATS control message. The default build
   keeps no counts and returns -1 */
#ifndef UMTL_TEST_LIVE
#define UMTL_TEST_LIVE 0
#endif
int uvk_live_counts(struct uvk_dev *d, int64_t *samplers, int64_t *views, uint32_t *garbage);
/* h25: the slot's activity since the last call, as one log line; 0 when it completed no command buffer */
int uvk_activity_take(struct uvk_slot *s, char *out, size_t cap);
/* h18: calls that waited >= 50 ms on lavapipe's queue lock, one per call; totals when they changed */
int uvk_lw_event(struct uvk_dev *d, char *out, size_t cap);
int uvk_lw_summary(struct uvk_dev *d, char *out, size_t cap);
/* h22: the device-memory budget (bytes; 0 = unlimited), set before any slot; and its state for the mem line */
void uvk_devmem_budget(struct uvk_dev *d, uint64_t bytes);
/* h23: textures made (not direct, not refused) and how many of them came from their slot's reuse pool */
#define UVK_REC_FORMAT 2u   /* the prewarm recipe blob, umtl_vk_pso.c PRE_MAGIC "VKREC00" this (metald --compat) */
void uvk_texpool_stats(struct uvk_dev *d, uint64_t *made, uint64_t *reused, uint64_t *zeroed);
/* h28: memory releases, how many waited for GPU work, total wait (ns) */
void uvk_release_stats(struct uvk_dev *d, uint64_t *n, uint64_t *waited, uint64_t *wait_ns);
/* P-MTL-KA: slot closes, how many waited for the slot's own GPU work, total wait (ns) */
void uvk_close_stats(struct uvk_dev *d, uint64_t *n, uint64_t *waited, uint64_t *wait_ns);
void uvk_devmem_stats(struct uvk_dev *d, uint64_t *used, uint64_t *peak, uint64_t *budget, uint32_t *refused);
/* h29: the first-draw warm-up. uvk_jw_start: before the sandbox, while the driver's base cache is open; makes the
   private device on an idle-priority thread and waits for it up to wait_ms. 0 on, 1 still being made (on once
   made), <0 off (why). min_bytes: the fragment SPIR-V size that triggers it. uvk_jw_event: one log line (0: none).
   uvk_jw_selftest: host check (not under the runtime): the blob's largest recipe warmed (unless cold), then drawn
   on d with other dummy values; prints the times; 0 ok */
int  uvk_jw_start(struct uvk_dev *d, const char *match, uint32_t min_bytes, uint32_t wait_ms, const char **why);
int  uvk_jw_event(struct uvk_dev *d, char *out, size_t cap);
void uvk_jw_stats(struct uvk_dev *d, uint32_t *offered, uint32_t *done, uint32_t *failed, uint32_t *skipped);
int  uvk_jw_selftest(struct uvk_dev *d, const uint8_t *blob, size_t len, int cold);
/* h17: anon_kib / pss_anon_kib (thread-safe, -1: unknown) measure each prewarm build; call before prewarm_start.
   uvk_pso_prewarm_detail: 1 once the prewarm ended, with one line per recipe in out (then 0) */
void uvk_pso_mem_probe(struct uvk_dev *d, long (*anon_kib)(void), long (*pss_anon_kib)(void));
int uvk_pso_prewarm_detail(struct uvk_dev *d, char *out, size_t cap);
/* h17: settle. uvk_pso_settle_due: when uvk_pso_settle has work (0: none until a pipeline is made); uvk_pso_settle
   (main thread): drops the idle VkPipelines (prewarmed ones not used yet only after the hold), returns how many and
   their estimate (-1: a pipeline was made meanwhile, nothing done); until a pipeline is made again none is kept idle */
#define UVK_PSO_SETTLE_S 30u
uint64_t uvk_pso_settle_due(const struct uvk_dev *d);
int uvk_pso_settle(struct uvk_dev *d, uint64_t now_ns, uint64_t *bytes, uint32_t *pre_kept);
void uvk_pso_stats(const struct uvk_dev *d, uint64_t now_ns, struct uvk_pso_stats *st);
int  uvk_shader_status(struct uvk_dev *d, const char **why);   /* 1: shader pipelines possible; else why (feature) */
const char *uvk_slot_skip_why(struct uvk_slot *s);              /* why the slot's last skipped draw was skipped */

extern const struct umtl_engine_ops uvk_engine_ops;   /* eng_ctx = struct uvk_slot * */

#endif
