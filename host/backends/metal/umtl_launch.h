/*
 * Launcher side of the xnu-um-metald protocol (metald_proto.h), on the runtime's helper API (host/runtime/um_helper.h:
 * spawn, sandbox policy, supervision). Used by tests/test_metald.c now and by the gpu backend's MTL slot hooks later
 * (P-MTL6). The synchronous calls return after the helper's ACK; P-MTL-KA (prom24) adds async close and release
 * (mtld_*_start, completed through lc.on_done). Several requests may be in flight: each ACK is matched by seq, helper
 * generation and request type. Callbacks (irq, death, done) run with no launcher lock held: on the runtime's
 * supervisor thread, the launcher's watcher thread, or (at shutdown) the thread calling mtld_shutdown.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_LAUNCH_H
#define UMTL_LAUNCH_H

#include <errno.h>
#include "metald_proto.h"

struct mtld_launcher;

struct mtld_launch_cfg {
	const char *helper_path;   /* NULL: the runtime's default ($XNU_UM_METALD_PATH, else next to xnu-um) */
	int mem_fd;                /* the GPU window memfd (P-G8, um_gpu_window()), never guest RAM; caller-owned */
	struct mtld_config cfg;    /* header filled by the launcher; xlat_dir "" = $XNU_UM_M2V_DIR or m2v next to the
	                              helper; cache_dir "" = $XNU_UM_METAL_CACHE (per VM) or none; the
	                              seed is $XNU_UM_METAL_SEED (a read-only directory of seed packs, MTLD_CFG_SEED: the
	                              launcher sets it) */
	int require_ns;            /* 1: fail if the helper cannot get its own namespaces */
	int trap_unknown;          /* 1: sandbox raises SIGSYS on unknown syscalls (debug) */
	uint64_t rlimit_data;      /* 0: (1152 + 64 * threads) MiB (rc9d) (UMMetal DESIGN.md 5.1); UINT64_MAX: none (sanitizer builds) */
	int verbose;
	/* P-MTL-RESTART: 1 = respawn the helper after an unexpected exit, with the same environment, RLIMIT_DATA, config
	   and fds; after a backoff of 1 s, doubling to 30 s (reset after an instance lived MTLD_RESPAWN_WINDOW_S);
	   given up, with a console line, after MTLD_RESPAWN_MAX deaths within MTLD_RESPAWN_WINDOW_S. 0 = a death is
	   final (before rc10) */
	int respawn;
	/* slot bits whose irq the helper raised (OR them into irq_slots, raise the irq line) */
	void (*on_irq)(void *ctx, uint64_t slot_bits);
	/* the helper is gone: fail every open MTL slot with EIO. Once per death (per generation), supervisor thread */
	void (*on_dead)(void *ctx, int wstatus);
	/* respawn = 1: generation gen (mtld_generation()) acknowledged its CONFIG; new slots open on it. Runs on the
	   launcher's respawn thread (never a vCPU, never the supervisor thread); may be NULL */
	void (*on_respawn)(void *ctx, uint32_t gen);
	/* P-MTL-KA: completion of an mtld_*_start, exactly once per start that returned 0; any thread but the caller's
	   inside mtld_*_start (it may run before that call returns). rc: close 0 (the helper acknowledged: nothing of
	   the slot is in use or mapped), release the ACK status; no ACK: 0 once the helper's process was reaped (its
	   mappings are gone, as the sync calls answer), -EIO only if it may still map them (the kernel keeps the pages).
	   NULL: the *_start calls return -EINVAL */
	void (*on_done)(void *ctx, uint64_t cookie, int rc);
	void *ctx;
};

/* P-MTL-KA requests in flight: MTLD_ASYNC_MAX for the *_start calls (the gpu core's limit), MTLD_SYNC_MAX more for
   the synchronous calls, so opens and imports never take a close's or release's room */
#define MTLD_ASYNC_MAX 16
#define MTLD_SYNC_MAX  4

#define MTLD_RESPAWN_MAX      5
#define MTLD_RESPAWN_WINDOW_S 600

/* Generations (P-MTL-RESTART): the launcher pointer stays valid across respawns. A slot belongs to the generation
   it was opened in. On a slot of a reaped generation: close and release return 0 without reaching the helper (its
   process and mappings are gone), import returns -EIO, the doorbell does nothing. Slot open returns -ENODEV while no
   helper is up (the respawn window, or given up). The host-operator test hook XNU_UM_METALD_KILL_AFTER_S=N (digits,
   unset = off) SIGKILLs each generation N s after its CONFIG ACK, for the kill test.

   Missing ACKs (P-MTL-CTMO): a slot open, close, import or release the helper does not acknowledge within 30 s (from its turn: a close or
   release waits for the forwarded requests ahead of it) gets
   the helper killed (pidfd) and its exit awaited for up to 10 s before the call returns, so an answer never lets the
   kernel reuse pages the helper may still map. Reaped: as for a reaped generation above, and the respawn follows.
   Not reaped within 10 s ("wedged", counted and logged): every slot of that generation is held until the reap:
   close returns MTLD_E_MAPPED (the kernel must keep the slot and its pages), release -EIO (it keeps the pages for
   the close), an import that reached the helper returns 0 (the kernel keeps its pages; the slot failed already),
   one that did not -EIO, a slot open that reached it MTLD_OPEN_HELD (hold the slot as open and failed), any later
   open -ENODEV; on_dead runs at once (with wstatus -1) and not again at the reap; no respawn before the reap. A
   stats request only fails (-ETIMEDOUT) and is counted. mtld_shutdown logs the longest ACK wait per kind. */
#define MTLD_E_MAPPED  (-EBUSY)   /* slot close: the slot's helper may still map its pages: keep them */
#define MTLD_OPEN_HELD 1          /* slot open: a wedged helper got the slot: hold it as open and failed */

int  mtld_spawn(const struct mtld_launch_cfg *lc, struct mtld_launcher **out, struct mtld_ready *ready,
                const char **why);
/* creates the doorbell eventfd; 0, MTLD_OPEN_HELD or -errno */
int  mtld_slot_open(struct mtld_launcher *L, const struct mtld_slot_open *m);
/* 0 (or the helper's ACK status): nothing of the slot is mapped any more; MTLD_E_MAPPED: see above */
int  mtld_slot_close(struct mtld_launcher *L, uint32_t slot);
/* Splits into packets. 0: imported (or held: one reached a wedged helper, see above). An error: nothing of the
   object is mapped by the helper, so the kernel may drop the pages and the id is free. When a later packet fails or
   is refused after earlier ones were mapped, the call releases the id first (in order behind what metald has
   queued) and returns the error only after that release is answered or the helper is reaped; the pages and the id
   stay parked until then. */
int  mtld_mem_import(struct mtld_launcher *L, uint32_t slot, uint32_t id, uint32_t flags, const struct mtld_seg *segs,
                     uint32_t nsegs);
int  mtld_mem_release(struct mtld_launcher *L, uint32_t slot, uint32_t id);
/* P-MTL-KA: 0 = started (one lc.on_done follows); -EBUSY = MTLD_ASYNC_MAX in flight, nothing pending (keep it
   parked, start it again after a done); -EINVAL. Never wait for the helper. The ACK deadline of a close or release
   counts from when the forwarded request before it on that helper was answered (metald serves those in order), so a
   queue behind one slow close does not time out; a missing ACK: kill, answers 0 after the reap, held while the
   helper is wedged. Sync open/import/stats return -EBUSY when MTLD_SYNC_MAX are in flight. */
int  mtld_slot_close_start(struct mtld_launcher *L, uint32_t slot, uint64_t cookie);
int  mtld_mem_release_start(struct mtld_launcher *L, uint32_t slot, uint32_t id, uint64_t cookie);
int  mtld_stats(struct mtld_launcher *L, struct mtld_stats_reply *r);   /* -ETIMEDOUT: no ACK in time (not killed) */
void mtld_doorbell(struct mtld_launcher *L, uint32_t slot);                       /* never blocks; any thread */
int  mtld_isolated(struct mtld_launcher *L);                                      /* own namespaces */
uint64_t mtld_ready_ns(const struct mtld_launcher *L);  /* spawn to the CONFIG ACK of the current generation */
uint32_t mtld_generation(const struct mtld_launcher *L); /* 1 = the first helper; each helper started takes a new
                                                           number (a failed start uses one up); any thread */
int  mtld_seed_state(const struct mtld_launcher *L);    /* 1 seed passed, -1 $XNU_UM_METAL_SEED refused, 0 none */
int  mtld_shutdown(struct mtld_launcher *L);                                      /* the helper's wait status */

#endif
