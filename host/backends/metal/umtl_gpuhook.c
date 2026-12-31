/*
 * The gpu backend's UMGPU_SLOT_CLASS_MTL hooks (P-MTL6), implemented on the xnu-um-metald launcher (umtl_launch.c).
 * Linked into xnu-um by host/backends/metal/module.mk; gpu_module.c finds umtl_gpu_hooks() through a weak reference.
 *
 * - The helper is spawned lazily, at the first MTL slot open: VMs that never use Metal pay nothing for it.
 * - GPU memfd = the runtime's GPU window memfd ("xnu-um-gpu", P-G8: um_gpu_window(), kernel part + host part), never
 *   the guest RAM memfd: offset = pa - window base. The slot's shared area and every imported segment must lie
 *   inside the window (checked before it becomes an offset); a slot outside it (old gpu0 without shm_where, or
 *   XNU_UM_GPU_MB=0) is refused with ENODEV, and without a window the helper is never started.
 * - Helper irqs -> umgpu_slots_irq(); helper death -> every open MTL slot gets error = -EIO and its irq.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/runtime.h"
#include "backends/gpu/umgpu_backend.h"
#include "umtl_launch.h"

#define DE_IO     5
#define DE_BUSY  16
#define DE_NOMEM 12
#define DE_NODEV 19
#define DE_INVAL 22

static struct {
	pthread_mutex_t lk;
	struct mtld_launcher *L;
	struct umgpu_dev *dev;
	struct umdev_env env;
	uint64_t win_pa, win_size;   /* P-G8 GPU window (whole span) */
	int win_fd;
	struct umgpu_slot_status *st[64];
	uint64_t open_mask;
	int respawn;                     /* P-MTL-RESTART: the launcher respawns the helper */
	int dead, failed;                /* dead: this generation of the helper exited (P-MTL-RESTART: on_respawn clears
	                                    it); failed: no helper at all, permanent */
	/* P-MTL-KA: the device async completions go to (kept until mtld_shutdown returned: it may still complete some),
	   and the async closes in flight (cookie -> slot), so a close's done can settle open_mask first */
	struct umgpu_dev *kdev;
	struct { uint64_t cookie; uint32_t slot; int used; } kc[MTLD_ASYNC_MAX];
} G = { .lk = PTHREAD_MUTEX_INITIALIZER };

static void on_irq(void *ctx, uint64_t bits)
{
	(void)ctx;
	struct umgpu_dev *d = __atomic_load_n(&G.dev, __ATOMIC_ACQUIRE);
	if (d)
		umgpu_slots_irq(d, bits);
}

static void on_dead(void *ctx, int wstatus)
{
	(void)ctx;
	pthread_mutex_lock(&G.lk);
	G.dead = 1;
	uint64_t m = G.open_mask;
	for (uint32_t i = 0; i < 64; i++)
		if ((m & (1ull << i)) && G.st[i]) {
			int32_t zero = 0;
			__atomic_compare_exchange_n(&G.st[i]->error, &zero, -DE_IO, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		}
	struct umgpu_dev *d = G.dev;
	pthread_mutex_unlock(&G.lk);
	um_log("metal: xnu-um-metald exited (status %#x); %d open MTL slots failed with EIO%s", wstatus,
	       __builtin_popcountll(m), G.respawn ? " (the launcher respawns it)" : "");
	if (d && m)
		umgpu_slots_irq(d, m);
}

/* P-MTL-KA: the launcher completed an async close or release (any thread, no launcher lock held). A close's slot
   is settled here before the gpu core may let the kernel reuse it: 0 = closed (G.st cleared; also when the helper
   was reaped without acknowledging it: its mappings are gone), -EIO = the helper may still map the slot
   (P-MTL-CTMO backstop; the launcher answers async requests only at the reap): the slot stays open here, as the
   core keeps it open, so a later close asks again */
static void on_done(void *ctx, uint64_t cookie, int rc)
{
	(void)ctx;
	pthread_mutex_lock(&G.lk);
	struct umgpu_dev *d = G.kdev;
	for (int i = 0; i < MTLD_ASYNC_MAX; i++) {
		if (!G.kc[i].used || G.kc[i].cookie != cookie)
			continue;
		const uint32_t slot = G.kc[i].slot;
		G.kc[i].used = 0;
		if (rc && G.st[slot])
			G.open_mask |= 1ull << slot;   /* G.st[slot] kept */
		else
			G.st[slot] = NULL;
		break;
	}
	pthread_mutex_unlock(&G.lk);
	if (d)
		umgpu_kreq_done(d, cookie, rc ? -DE_IO : 0);
}

/* P-MTL-RESTART: generation gen of the helper is up (the launcher's respawn thread): new slots open on it; the slots
   of older generations stay failed until the guest closes them */
static void on_respawn(void *ctx, uint32_t gen)
{
	(void)ctx;
	pthread_mutex_lock(&G.lk);
	G.dead = 0;
	int stale = __builtin_popcountll(G.open_mask);
	pthread_mutex_unlock(&G.lk);
	um_log("metal: xnu-um-metald respawned (generation %u); new MTL slots open on it, %d failed slots wait for their "
	       "close", gen, stale);
}

/* the GPU window, or 0 (the RAM memfd is never a fallback) */
static int window(uint64_t *pa, uint64_t *size, int *fd)
{
#ifdef UM_HAVE_GPU_WINDOW
	return um_gpu_window(pa, size, fd) && *fd >= 0 && *size;
#else
	*pa = *size = 0;
	*fd = -1;
	return 0;
#endif
}

static int in_win(uint64_t wpa, uint64_t wsize, uint64_t pa, uint64_t len)
{
	return len && pa >= wpa && len <= wsize && pa - wpa <= wsize - len;
}

/* caller holds G.lk */
static int ensure_helper(const struct umgpu_mtl_slot_info *si)
{
	if (G.L)
		return G.dead ? -DE_NODEV : 0;   /* between a death and its respawn (or after the launcher gave up) */
	if (G.dead || G.failed)
		return -DE_NODEV;
	G.env = *si->env;
	G.dev = si->dev;
	if (!window(&G.win_pa, &G.win_size, &G.win_fd)) {
		um_log("metal: no GPU memory window (P-G8; XNU_UM_GPU_MB=0?), MTL slots unavailable");
		G.failed = 1;
		return -DE_NODEV;
	}
	struct mtld_launch_cfg lc;
	memset(&lc, 0, sizeof(lc));
	lc.mem_fd = G.win_fd;          /* the GPU memfd only: the helper never holds guest RAM */
	lc.cfg.mem_size = G.win_size;
	lc.cfg.nslots = UMGPU_MAX_SLOTS;
	uint32_t n = um_ncpus();
	lc.cfg.threads = n == 0 ? 1 : n > 8 ? 8 : n;
	/* h22: metald's device-memory budget (all slots): XNU_UM_METAL_DEVMEM_MB (host operator; digits, 64..65536),
	   default 512 MiB. Over it a texture is refused inside the guest (UMTL_REFUSE_MEMORY), never a host OOM */
	lc.cfg.mem_budget = 512ull << 20;
	const char *dmb = getenv("XNU_UM_METAL_DEVMEM_MB");
	if (dmb && *dmb && strlen(dmb) <= 5 && strspn(dmb, "0123456789") == strlen(dmb)) {
		unsigned long v = strtoul(dmb, NULL, 10);
		if (v >= 64 && v <= 65536)
			lc.cfg.mem_budget = (uint64_t)v << 20;
	}
	lc.cfg.slot_budget = 256ull << 20;
	lc.cfg.flags = MTLD_CFG_ROBUST;
	lc.verbose = um_verbose;
	lc.on_irq = on_irq;
	lc.on_dead = on_dead;
	/* P-MTL-RESTART: respawn after an unexpected exit; XNU_UM_METALD_RESPAWN=0 (host operator, A/B) keeps the
	   first death final */
	const char *rs = getenv("XNU_UM_METALD_RESPAWN");
	lc.respawn = G.respawn = !(rs && !strcmp(rs, "0"));
	lc.on_respawn = on_respawn;
	lc.on_done = on_done;
	G.kdev = si->dev;
	struct mtld_ready r;
	const char *why = NULL;
	int rc = mtld_spawn(&lc, &G.L, &r, &why);
	if (rc) {
		um_log("metal: xnu-um-metald unavailable: %s (%d); MTL slots refused", why ? why : "?", rc);
		G.failed = 1;
		return -DE_NODEV;
	}
	um_log("metal: xnu-um-metald ready in %.1f ms: %s, %u threads, %s%s", (double)mtld_ready_ns(G.L) / 1e6,
	       r.device_name, lc.cfg.threads, mtld_isolated(G.L) ? "own namespaces" : "no namespaces",
	       mtld_seed_state(G.L) > 0 ? ", translation seed" : mtld_seed_state(G.L) < 0 ?
	       ", XNU_UM_METAL_SEED refused (an absolute path to a directory nobody can write)" : "");
	return 0;
}

static int h_slot_open(void *ctx, const struct umgpu_mtl_slot_info *si)
{
	(void)ctx;
	if (si->slot >= 64)
		return -DE_INVAL;
	/* the slot's shared area must be in the GPU window (G.win_* is only filled by the first ensure_helper()) */
	uint64_t wpa, wsize;
	int wfd;
	if (!window(&wpa, &wsize, &wfd) || !in_win(wpa, wsize, si->pa, si->len)) {
		um_log("metal: slot %u shared area pa %#llx+%#llx is not in the GPU window [%#llx, +%#llx); refused (ENODEV)",
		       si->slot, (unsigned long long)si->pa, (unsigned long long)si->len, (unsigned long long)wpa,
		       (unsigned long long)wsize);
		return -DE_NODEV;
	}
	pthread_mutex_lock(&G.lk);
	int rc = ensure_helper(si);
	struct mtld_launcher *L = G.L;
	uint64_t base = G.win_pa;
	int same = G.win_pa == wpa && G.win_size == wsize;
	pthread_mutex_unlock(&G.lk);
	if (rc)
		return rc;
	if (!same)
		return -DE_NODEV;   /* the window never moves; refuse rather than mix offsets */
	struct mtld_slot_open m = { .slot = si->slot, .pid = si->pid, .off = si->pa - base,
	                            .len = si->len, .cmd_off = si->cmd_off, .resp_off = si->resp_off,
	                            .cmd_size = si->cmd_size, .resp_size = si->resp_size };
	rc = mtld_slot_open(L, &m);
	if (!rc || rc == MTLD_OPEN_HELD) {
		pthread_mutex_lock(&G.lk);
		G.st[si->slot] = si->st;
		G.open_mask |= 1ull << si->slot;
		pthread_mutex_unlock(&G.lk);
	}
	if (rc == MTLD_OPEN_HELD) {
		/* P-MTL-CTMO: a helper that may still map the slot's window got its open: open (so the kernel keeps the
		   pages and only a close can free them), and failed at once */
		int32_t zero = 0;
		__atomic_compare_exchange_n(&si->st->error, &zero, -DE_IO, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		um_log("metal: slot %u open not acknowledged; the helper was killed and not reaped: the slot is held open and "
		       "failed (EIO) until it is", si->slot);
		if (si->dev)
			umgpu_slots_irq(si->dev, 1ull << si->slot);
		rc = 0;
	}
	return rc;
}

/* 0: the helper acknowledged the close (after the slot's GPU work, with its mappings gone), or its process was
   reaped. -DE_IO (P-MTL-CTMO): the helper was killed for a missing ACK but not reaped: it may still map the slot's
   pages, so the kernel must keep them, and the slot stays open here, so a later close or reopen asks again. */
static int h_slot_close(void *ctx, uint32_t slot)
{
	(void)ctx;
	pthread_mutex_lock(&G.lk);
	struct mtld_launcher *L = G.L;
	int was = slot < 64 && (G.open_mask & (1ull << slot));
	if (slot < 64)
		G.open_mask &= ~(1ull << slot);
	pthread_mutex_unlock(&G.lk);
	int rc = L && was ? mtld_slot_close(L, slot) : 0;
	if (rc == MTLD_E_MAPPED) {
		pthread_mutex_lock(&G.lk);
		if (G.L == L)
			G.open_mask |= 1ull << slot;   /* G.st[slot] kept: on_dead may still fail it */
		pthread_mutex_unlock(&G.lk);
		return -DE_IO;
	}
	if (slot < 64)
		G.st[slot] = NULL;
	return 0;
}

/* P-MTL-KA: the async close (umgpu_mtl_ops.slot_close_start). Never waits for the helper. 0: started (on_done
   answers the core); -DE_BUSY: all MTLD_ASYNC_MAX entries in flight, nothing changed (the core keeps it parked) */
static int h_slot_close_start(void *ctx, uint32_t slot, uint64_t cookie)
{
	(void)ctx;
	if (slot >= 64)
		return -DE_INVAL;
	pthread_mutex_lock(&G.lk);
	struct mtld_launcher *L = G.L;
	const int was = (G.open_mask & (1ull << slot)) != 0;
	int k = -1;
	for (int i = 0; i < MTLD_ASYNC_MAX && k < 0; i++)
		if (!G.kc[i].used)
			k = i;
	if (!L || k < 0) {
		pthread_mutex_unlock(&G.lk);
		return L ? -DE_BUSY : -DE_NODEV;   /* no launcher: the device is gone (no calls follow device_gone) */
	}
	/* not open here (cannot happen: the core closes only what opened): still through the launcher, which answers 0
	   (a never-opened or reaped slot: at once from its watcher; else the helper's ACK) */
	G.open_mask &= ~(1ull << slot);
	G.kc[k].used = 1;
	G.kc[k].cookie = cookie;
	G.kc[k].slot = slot;
	pthread_mutex_unlock(&G.lk);
	const int rc = mtld_slot_close_start(L, slot, cookie);
	if (rc) {
		pthread_mutex_lock(&G.lk);
		if (G.kc[k].used && G.kc[k].cookie == cookie)
			G.kc[k].used = 0;
		if (was)
			G.open_mask |= 1ull << slot;
		pthread_mutex_unlock(&G.lk);
		return rc == -EBUSY ? -DE_BUSY : -DE_IO;
	}
	return 0;
}

static int h_mem_release_start(void *ctx, uint32_t slot, uint32_t id, uint64_t cookie)
{
	(void)ctx;
	struct mtld_launcher *L = __atomic_load_n(&G.L, __ATOMIC_ACQUIRE);
	if (!L)
		return -DE_NODEV;
	const int rc = mtld_mem_release_start(L, slot, id, cookie);
	return rc == -EBUSY ? -DE_BUSY : rc ? -DE_IO : 0;
}

static int h_mem_import(void *ctx, uint32_t slot, const struct umgpu_k_memory_import *r)
{
	(void)ctx;
	struct mtld_launcher *L = G.L;
	if (!L)
		return -DE_NODEV;
	struct mtld_seg *segs = malloc((size_t)r->nsegs * sizeof(*segs));
	if (!segs)
		return -DE_NOMEM;
	for (uint32_t i = 0; i < r->nsegs; i++) {
		if (!in_win(G.win_pa, G.win_size, r->segs[i].pa, r->segs[i].len)) {   /* G.L set: G.win_* filled */
			um_log("metal: slot %u import %u: segment pa %#llx+%#llx outside the GPU window; refused", slot, r->id,
			       (unsigned long long)r->segs[i].pa, (unsigned long long)r->segs[i].len);
			free(segs);
			return -DE_INVAL;
		}
		segs[i].off = r->segs[i].pa - G.win_pa;
		segs[i].len = r->segs[i].len;
	}
	uint32_t fl = (r->flags & UMGPU_MEMF_COHERENT ? MTLD_MEMF_COHERENT : 0) |
	              (r->flags & UMGPU_MEMF_READONLY ? MTLD_MEMF_READONLY : 0);
	int rc = mtld_mem_import(L, slot, r->id, fl, segs, r->nsegs);
	free(segs);
	return rc;
}

static int h_mem_release(void *ctx, uint32_t slot, uint32_t id)
{
	(void)ctx;
	struct mtld_launcher *L = G.L;
	return L ? mtld_mem_release(L, slot, id) : -DE_NODEV;
}

static void h_doorbell(void *ctx, uint32_t slot)
{
	(void)ctx;
	struct mtld_launcher *L = __atomic_load_n(&G.L, __ATOMIC_ACQUIRE);
	if (L)
		mtld_doorbell(L, slot);
}

static void h_device_gone(void *ctx)
{
	(void)ctx;
	pthread_mutex_lock(&G.lk);
	struct mtld_launcher *L = G.L;
	G.L = NULL;
	G.dev = NULL;
	G.open_mask = 0;
	pthread_mutex_unlock(&G.lk);
	if (L) {
		struct mtld_stats_reply st;
		if (!mtld_stats(L, &st))
			um_log("metal: helper totals: %llu doorbells (%llu idle), %llu records, %llu commits, %llu irqs, "
			       "%llu host copy bytes, %llu gpu shadow bytes, peak RSS %llu MiB",
			       (unsigned long long)st.doorbells, (unsigned long long)st.wakeups_idle,
			       (unsigned long long)st.records, (unsigned long long)st.commits, (unsigned long long)st.irqs,
			       (unsigned long long)st.host_copy_bytes, (unsigned long long)st.gpu_copy_bytes,
			       (unsigned long long)(st.rss_bytes >> 20));
		mtld_shutdown(L);
		/* its exit ran on_dead (dead = 1) before mtld_shutdown returned, and answered every async request still in
		   flight (on_done, -EIO); the next device starts a new helper */
		pthread_mutex_lock(&G.lk);
		if (!G.L)
			G.dead = 0;
		G.kdev = NULL;
		memset(G.kc, 0, sizeof(G.kc));
		pthread_mutex_unlock(&G.lk);
	}
}

static const struct umgpu_mtl_ops ops = {
	.slot_open = h_slot_open, .slot_close = h_slot_close, .mem_import = h_mem_import,
	.mem_release = h_mem_release, .doorbell = h_doorbell, .device_gone = h_device_gone,
	.slot_close_start = h_slot_close_start, .mem_release_start = h_mem_release_start,   /* P-MTL-KA */
};

const struct umgpu_mtl_ops *umtl_gpu_hooks(void **ctx);
const struct umgpu_mtl_ops *umtl_gpu_hooks(void **ctx)
{
	*ctx = NULL;
	return &ops;
}

#if defined(MTLD_TEST_HOOKS) && MTLD_TEST_HOOKS   /* test builds only (tests/test_ctmo.c) */
struct mtld_launcher *umtl_gpuhook_test_launcher(void);
struct mtld_launcher *umtl_gpuhook_test_launcher(void)
{
	pthread_mutex_lock(&G.lk);
	struct mtld_launcher *L = G.L;
	pthread_mutex_unlock(&G.lk);
	return L;
}
#endif
