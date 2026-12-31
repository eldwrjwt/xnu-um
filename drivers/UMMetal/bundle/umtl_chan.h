/*
 * umtl_chan: one UMGPU MTL-class slot per UMMetalDevice per task (drivers/UMMetal/DESIGN.md sections 2-4).
 * Plain C: the IOKit user client, the command ring producer (UMTL records), the response ring consumer, the fence
 * page, guest handles, and guest memory (AllocMemory chunks, ImportMemory). The Objective-C objects in
 * UMMetalObjects.m sit on top of this.
 *
 * Threading: every function is thread safe. Record order on the ring is the order of the calls that push them.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_CHAN_H
#define UMTL_CHAN_H

#include "umsdk.h"
#include "../wire/umtl.h"

struct umtl_chan;

/* Guest-side counters (the host's own are struct umtl_stats, from UMTL_OP_STATS_QUERY). */
struct umtl_gstats {
	uint64_t pushes;            /* ring pushes (one per command buffer, create or destroy) */
	uint64_t records, ring_bytes;
	uint64_t doorbells;         /* kUMGPUMethodDoorbell calls (only when the consumer was asleep) */
	uint64_t doorbells_skipped; /* pushes that needed no doorbell: the helper was polling */
	uint64_t ring_full_waits;
	uint64_t commits;
	uint64_t waits;             /* fence waits that were not already satisfied */
	uint64_t wait_calls;        /* kUMGPUMethodWaitTimeline calls (the rest were satisfied by polling) */
	uint64_t wait_ns;           /* total time in fence waits */
	uint64_t wait_ns_max;
	uint64_t mem_chunks, mem_bytes;   /* AllocMemory: live chunks and bytes */
	uint64_t mem_imports;             /* ImportMemory (newBufferWithBytesNoCopy) live */
	uint64_t cpu_copy_bytes;          /* guest memcpy the driver did (replaceRegion/getBytes staging) */
	uint64_t presents;                /* presentDrawable: calls (drawables presented after completion) */
};

/* A piece of guest memory the host can use: memory object id + offset, and its address in this task. */
struct umtl_alloc {
	void *va;
	uint32_t mem;
	uint32_t chunk;             /* internal: chunk index + 1; 0 = an imported range */
	uint64_t off, len;
};

struct umtl_chan *umtl_chan_open(io_service_t accel, const char **why);
void umtl_chan_close(struct umtl_chan *c);

/* Fatal slot error (-Darwin errno) or 0. After an error nothing reaches the host any more. */
int umtl_chan_error(struct umtl_chan *c);
uint32_t umtl_chan_slot(struct umtl_chan *c);

/* Handles (UMTL_HANDLE_INDEX != 0). destroy pushes UMTL_OP_DESTROY and recycles the index. */
uint32_t umtl_chan_handle_new(struct umtl_chan *c);
void umtl_chan_handle_destroy(struct umtl_chan *c, uint32_t handle);

/* Push whole records (a buffer of back-to-back UMTL records). */
int umtl_chan_push(struct umtl_chan *c, const void *recs, uint32_t len);
/* One command buffer: CB_BEGIN, recs, CB_COMMIT on fence 0 with the next value; *value gets that value. */
int umtl_chan_commit(struct umtl_chan *c, const void *recs, uint32_t len, uint64_t *value);

/* Fence 0. done: value reached. wait: until reached or a slot error (0 / -errno), timeout_ns 0 = forever. */
int umtl_chan_done(struct umtl_chan *c, uint64_t value);
int umtl_chan_wait(struct umtl_chan *c, uint64_t value, uint64_t timeout_ns);
uint64_t umtl_chan_last_value(struct umtl_chan *c);

/* Memory. alloc: zeroed, align must be a power of two <= 4096. free: the range may be reused at once, so call it
   only when no GPU work can still use it (Metal's rule; command buffers retain resources until completion). */
int umtl_chan_mem_alloc(struct umtl_chan *c, uint64_t len, uint64_t align, struct umtl_alloc *a);
void umtl_chan_mem_free(struct umtl_chan *c, struct umtl_alloc *a);
/* Zero-copy import of task memory (page aligned va and len) */
int umtl_chan_mem_import(struct umtl_chan *c, void *va, uint64_t len, int readonly, struct umtl_alloc *a);
/* An IOSurface's pages (UMGPU ImportIOSurface): a->mem, a->len (the object's bytes, from the surface's start), va
   NULL. *copied: bytes the kernel copied into a GPU-window buffer (0: zero-copy, the surface's own pages). A copied
   import must be kept in step: umtl_chan_surface_sync(dir 1) after CPU writes, (dir 2) after GPU writes. */
int umtl_chan_mem_import_surface(struct umtl_chan *c, uint32_t surface_id, int readonly, struct umtl_alloc *a,
    uint64_t *copied);
/* bytes copied, or -errno */
int64_t umtl_chan_surface_sync(struct umtl_chan *c, uint32_t mem, uint64_t off, uint64_t len, int dir);

int umtl_chan_host_stats(struct umtl_chan *c, struct umtl_stats *out);
/* Responses by cookie (thread safe: answers for other cookies are parked for their waiters). cookie: a fresh one.
   pso_wait: the UMTL_RESP_PSO of a RENDER_PSO_CREATE pushed with that cookie; 0, or -errno (slot error, -60 timeout). */
uint32_t umtl_chan_cookie(struct umtl_chan *c);
#define UMTL_FMT_INDEX_MAX 512u   /* MTLPixelFormat values the guest keeps caps for */
int umtl_chan_fmt_caps(struct umtl_chan *c, uint32_t mtl, uint8_t *caps);
/* 0.9: limits of format mtl, shape tl (UMTL_TL_*): 1 and *out (all zero: no such texture), 0 without the record */
int umtl_chan_tex_limit(struct umtl_chan *c, uint32_t mtl, uint32_t tl, struct umtl_tex_limit *out);
int umtl_chan_pso_wait(struct umtl_chan *c, uint32_t cookie, struct umtl_resp_pso *out, uint64_t timeout_ns);
/* Wait until the host consumed (executed) every record pushed so far: memory a record names may be reused after. */
int umtl_chan_sync(struct umtl_chan *c);
void umtl_chan_guest_stats(struct umtl_chan *c, struct umtl_gstats *out);
/* dev36: releases left to the reaper (the helper had not consumed up to the free yet), of those released since,
   and waiting now. Not in umtl_gstats: that struct is an SPI layout and keeps its size. */
void umtl_chan_rel_stats(struct umtl_chan *c, uint64_t out[3]);
void umtl_chan_count_cpu_copy(struct umtl_chan *c, uint64_t bytes);
void umtl_chan_count_present(struct umtl_chan *c);

uint64_t umtl_now_ns(void);

#endif
