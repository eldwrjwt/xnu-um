/*
 * Host-only test of prom24 async kernel answers (dev_gpu.h umgpu_ka_area, umgpu_core.c "async kernel records").
 * Fake metal hooks with slot_close_start / mem_release_start that the test completes itself (umgpu_kreq_done), as
 * metald answering late or its helper dying. Checks:
 *   legacy     no opt-in: the in-order kring_done / kring_status protocol is unchanged, the cap is offered
 *   nocap      UMGPU_NO_KRING_ASYNC=1: no cap, an opt-in is ignored (in-order)
 *   order      a pending release on slot 1 does not hold slot 2; slot 1's next import waits behind it and is answered
 *              after it, in record order
 *   closes     5 closes pending at once, completed out of order: all answered 0, 0 open slots, 0 live imports
 *   reopen     an open queued behind its slot's pending close runs after it
 *   death      close and release pending, the helper "reaped": done(-DE_IO) -> answers -DE_IO, the slot stays open with
 *              its imports (P-MTL-CTMO); a later reopen closes it again (sync) and opens
 *   startfail  start failing at once: release answered with its error, close -DE_IO, no done expected
 *   early      done from another thread before start returns
 *   tags       tag 0 and a tag in use are refused without an answer; unknown and repeated cookies are ignored
 *   ring       30 records with distinct tags and no answer consumed: 24 answered, the rest wait in the ring; after
 *              consuming, all 30 are answered once (none dropped)
 *   tail       a bogus ka.tail is counted and ignored (the last valid one stands), no write outside ans[]
 *   slotq      a 5th record of a slot with UMGPU_KA_SLOT_QUEUE taken is answered -DE_BUSY
 *   busy       a start answering -DE_BUSY (metal's table full) parks the close: unanswered, slot unchanged, started
 *              again after the next done, then answered 0
 *   badslot    a record for a slot out of range is answered -DE_INVAL
 *   nohooks    async mode without *_start hooks: the synchronous hooks serve, answers by tag
 * Usage: test_kring_async   (needs a Vulkan ICD, e.g. lavapipe; exit 77 = skipped)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/backends/gpu/umgpu_internal.h"
#include "../../drivers/UMGPU/user/umgpu_enc.h"

#define RAM_SIZE  (64ull << 20)
#define PHYS_BASE 0x80000000ull
#define LEN 16384ull
#define NSLOTS 8

static uint8_t *ram;
static int ramfd;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

static void *pa_to_hva(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	if (pa < PHYS_BASE || len > RAM_SIZE || pa - PHYS_BASE > RAM_SIZE - len)
		return NULL;
	return ram + (pa - PHYS_BASE);
}
static void raise_irq(void *ctx) { (void)ctx; }

static struct umgpu_dev *gpu;
static struct umgpu_shm_header *hdr;
static void doorbell(void *ctx) { (void)ctx; umgpu_notify(gpu, UMGPU_QUEUE_KERNEL); }
static void ring_wait(void *ctx) { (void)ctx; usleep(200); }

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------------ fake metal backend */
enum { REQ_CLOSE = 1, REQ_RELEASE = 2 };
struct req { int kind; uint32_t slot, id; uint64_t cookie; };
static pthread_mutex_t mlk = PTHREAD_MUTEX_INITIALIZER;
static struct req reqs[64];
static int nreqs;
static int start_fail;    /* nonzero: *_start returns it */
static int start_early;   /* 1: done (rc 0) from another thread before *_start returns */
static int sync_closes, sync_releases;

static int m_open(void *ctx, const struct umgpu_mtl_slot_info *si) { (void)ctx; (void)si; return 0; }
static int m_close(void *ctx, uint32_t slot) { (void)ctx; (void)slot; __atomic_fetch_add(&sync_closes, 1, __ATOMIC_RELAXED); return 0; }
static int m_import(void *ctx, uint32_t slot, const struct umgpu_k_memory_import *r) { (void)ctx; (void)slot; (void)r; return 0; }
static int m_release(void *ctx, uint32_t slot, uint32_t id)
{
	(void)ctx; (void)slot; (void)id;
	__atomic_fetch_add(&sync_releases, 1, __ATOMIC_RELAXED);
	return 0;
}
static void m_doorbell(void *ctx, uint32_t slot) { (void)ctx; (void)slot; }
static void m_gone(void *ctx) { (void)ctx; }

static void *early_done(void *arg)
{
	umgpu_kreq_done(gpu, *(uint64_t *)arg, 0);
	return NULL;
}
static int start_busy;    /* > 0: that many *_start calls return -DE_BUSY (metal's table full) */
static int start(int kind, uint32_t slot, uint32_t id, uint64_t cookie)
{
	if (start_busy > 0) {
		start_busy--;
		return -DE_BUSY;
	}
	if (start_fail)
		return start_fail;
	if (start_early) {
		pthread_t t;
		uint64_t c = cookie;
		pthread_create(&t, NULL, early_done, &c);
		pthread_join(t, NULL);
		return 0;
	}
	pthread_mutex_lock(&mlk);
	if (nreqs < 64)
		reqs[nreqs++] = (struct req){ kind, slot, id, cookie };
	pthread_mutex_unlock(&mlk);
	return 0;
}
static int m_close_start(void *ctx, uint32_t slot, uint64_t cookie) { (void)ctx; return start(REQ_CLOSE, slot, 0, cookie); }
static int m_release_start(void *ctx, uint32_t slot, uint32_t id, uint64_t cookie)
{
	(void)ctx;
	return start(REQ_RELEASE, slot, id, cookie);
}
static const struct umgpu_mtl_ops mops = { .slot_open = m_open, .slot_close = m_close, .mem_import = m_import,
	.mem_release = m_release, .doorbell = m_doorbell, .device_gone = m_gone,
	.slot_close_start = m_close_start, .mem_release_start = m_release_start };
static const struct umgpu_mtl_ops mops_sync = { .slot_open = m_open, .slot_close = m_close, .mem_import = m_import,
	.mem_release = m_release, .doorbell = m_doorbell, .device_gone = m_gone };

/* wait until n requests are started; returns 0 or -1 */
static int wait_reqs(int n)
{
	uint64_t end = now_ms() + 3000;
	for (;;) {
		pthread_mutex_lock(&mlk);
		int k = nreqs;
		pthread_mutex_unlock(&mlk);
		if (k >= n)
			return 0;
		if (now_ms() > end)
			return -1;
		usleep(200);
	}
}
/* complete started request i (index into reqs[]) */
static void complete(int i, int rc)
{
	pthread_mutex_lock(&mlk);
	uint64_t c = reqs[i].cookie;
	pthread_mutex_unlock(&mlk);
	umgpu_kreq_done(gpu, c, rc);
}

/* ------------------------------------------------------------------ device and guest side */
static struct umgpu_ring_prod kprod;
static uint32_t ksent;

static int dev_up(const struct umgpu_mtl_ops *ops)
{
	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.nslots = NSLOTS;
	gc.cmd_ring_size = 4096;
	gc.resp_ring_size = 4096;
	gc.mtl = ops;
	struct umdev_env ge;
	memset(&ge, 0, sizeof(ge));
	ge.shm = ram; ge.shm_size = umgpu_shm_size(&gc); ge.shm_pa = PHYS_BASE; ge.pa_to_hva = pa_to_hva; ge.ram_fd = ramfd;
	ge.ram_phys_base = PHYS_BASE; ge.ram_size = RAM_SIZE; ge.raise_irq = raise_irq; ge.gpu_fd = -1;
	const char *why = "";
	if (umgpu_create(&ge, &gc, &gpu, &why)) {
		printf("SKIP: umgpu_create failed: %s\n", why);
		return -1;
	}
	hdr = (struct umgpu_shm_header *)ram;
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	ksent = hdr->kring_done;
	nreqs = 0;
	start_fail = start_early = start_busy = 0;
	return 0;
}

static void push(struct umgpu_stream s, uint16_t tag)
{
	((struct umgpu_rec_hdr *)(void *)s.buf)->flags = tag;
	umgpu_ring_push_stream(&kprod, s.buf, s.len, doorbell, ring_wait, NULL);
	umgpu_stream_free(&s);
}
/* in-order protocol */
static int ksend(struct umgpu_stream s)
{
	__atomic_store_n(&hdr->kring_status, 0, __ATOMIC_RELEASE);
	push(s, 0);
	uint32_t seq = ++ksent;
	uint64_t end = now_ms() + 5000;
	while ((int32_t)(__atomic_load_n(&hdr->kring_done, __ATOMIC_ACQUIRE) - seq) < 0)
		if (now_ms() > end) {
			printf("FAIL: record %u not answered in 5 s\n", seq);
			fails++;
			return -1000;
		} else
			usleep(100);
	return __atomic_load_n(&hdr->kring_status, __ATOMIC_ACQUIRE);
}

/* async answers, consumed in arrival order into ans_tag/ans_rc */
static uint16_t ans_tag[256];
static int ans_rc[256];
static int nans;
static int consume = 1;   /* 0: read nothing (tail stays) */
static uint32_t tail;

static void poll_answers(void)
{
	if (!consume)
		return;
	uint32_t head = __atomic_load_n(&hdr->ka.head, __ATOMIC_ACQUIRE);
	while (tail != head && nans < 256) {
		const struct umgpu_ka_answer *a = (const void *)&hdr->ka.ans[tail % UMGPU_KA_ANSWERS];
		ans_tag[nans] = (uint16_t)a->tag;
		ans_rc[nans] = a->status;
		nans++;
		tail++;
	}
	__atomic_store_n(&hdr->ka.tail, tail, __ATOMIC_RELEASE);
}
/* index of tag's answer, waiting up to ms; -1 if none */
static int answer_of(uint16_t tag, unsigned ms)
{
	uint64_t end = now_ms() + ms;
	for (;;) {
		poll_answers();
		for (int i = 0; i < nans; i++)
			if (ans_tag[i] == tag)
				return i;
		if (now_ms() >= end)
			return -1;
		usleep(200);
	}
}
static int count_of(uint16_t tag)
{
	int c = 0;
	for (int i = 0; i < nans; i++)
		c += ans_tag[i] == tag;
	return c;
}
static void async_on(void)
{
	__atomic_store_n(&hdr->ka.enable, UMGPU_KA_ENABLE, __ATOMIC_RELEASE);
	nans = 0;
	tail = __atomic_load_n(&hdr->ka.head, __ATOMIC_ACQUIRE);
	consume = 1;
}

static struct umgpu_stream rec_open(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_open *r = UMGPU_REC(&s, struct umgpu_k_slot_open, UMGPU_OP_K_SLOT_OPEN);
	r->slot = slot; r->pid = 4242; r->slot_class = UMGPU_SLOT_CLASS_MTL;
	return s;
}
static struct umgpu_stream rec_close(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_close *r = UMGPU_REC(&s, struct umgpu_k_slot_close, UMGPU_OP_K_SLOT_CLOSE);
	r->slot = slot;
	return s;
}
static struct umgpu_stream rec_import(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_import *r = (struct umgpu_k_memory_import *)
		umgpu_rec(&s, UMGPU_OP_K_MEMORY_IMPORT, sizeof(*r) + sizeof(struct umgpu_seg));
	r->slot = slot; r->id = UMGPU_KERNEL_ID_BASE + n; r->size = LEN; r->flags = UMGPU_MEMF_COHERENT; r->nsegs = 1;
	r->segs[0] = (struct umgpu_seg){ PHYS_BASE + (32ull << 20) + n * LEN, LEN };
	return s;
}
static struct umgpu_stream rec_release(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_release *r = UMGPU_REC(&s, struct umgpu_k_memory_release, UMGPU_OP_K_MEMORY_RELEASE);
	r->slot = slot; r->id = UMGPU_KERNEL_ID_BASE + n;
	return s;
}
static struct umgpu_stream rec_nop(void)
{
	struct umgpu_stream s = { 0 };
	umgpu_rec(&s, UMGPU_OP_NOP, sizeof(struct umgpu_rec_hdr));
	return s;
}

/* open (async) and wait for its answer */
static int aopen(uint32_t slot, uint16_t tag)
{
	push(rec_open(slot), tag);
	int i = answer_of(tag, 3000);
	return i < 0 ? -1000 : ans_rc[i];
}
static int aimport(uint32_t slot, uint32_t n, uint16_t tag)
{
	push(rec_import(slot, n), tag);
	int i = answer_of(tag, 3000);
	return i < 0 ? -1000 : ans_rc[i];
}
static uint64_t ctr(uint64_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static uint32_t live_imports(void)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < NSLOTS; i++)
		n += __atomic_load_n(&gpu->slots[i].nimports, __ATOMIC_RELAXED);
	return n;
}
static uint32_t open_slots(void)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < NSLOTS; i++)
		n += __atomic_load_n(&gpu->slots[i].open, __ATOMIC_RELAXED) != 0;
	return n;
}

/* ------------------------------------------------------------------ cases */
static void t_legacy(void)
{
	CHECK(hdr->caps & UMGPU_CAP_KRING_ASYNC, "cap offered");
	CHECK(hdr->ka.nans == UMGPU_KA_ANSWERS, "nans %u", hdr->ka.nans);
	int a = ksend(rec_open(1)), b = ksend(rec_import(1, 1)), c = ksend(rec_release(1, 1)), e = ksend(rec_close(1));
	CHECK(!a && !b && !c && !e, "legacy answers %d %d %d %d", a, b, c, e);
	CHECK(hdr->ka.active == 0 && hdr->ka.head == 0, "legacy: async not latched (active %u head %u)", hdr->ka.active,
	      hdr->ka.head);
	CHECK(nreqs == 0 && sync_releases == 1 && sync_closes == 1, "legacy used the sync hooks (%d started, %d/%d sync)",
	      nreqs, sync_releases, sync_closes);
	__atomic_store_n(&hdr->ka.enable, UMGPU_KA_ENABLE, __ATOMIC_RELEASE);   /* too late: the mode is latched */
	CHECK(ksend(rec_open(2)) == 0 && ksend(rec_close(2)) == 0 && hdr->ka.active == 0, "a late opt-in is ignored");
	CHECK(open_slots() == 0 && live_imports() == 0, "legacy end: %u open, %u imports", open_slots(), live_imports());
}

static void t_nocap(void)
{
	CHECK(!(hdr->caps & UMGPU_CAP_KRING_ASYNC), "no cap with UMGPU_NO_KRING_ASYNC=1");
	__atomic_store_n(&hdr->ka.enable, UMGPU_KA_ENABLE, __ATOMIC_RELEASE);   /* a driver ignoring the cap */
	int a = ksend(rec_open(1)), e = ksend(rec_close(1));
	CHECK(!a && !e && hdr->ka.active == 0, "nocap: in order (%d %d, active %u)", a, e, hdr->ka.active);
}

static void t_order(void)
{
	CHECK(aopen(1, 1) == 0 && aopen(2, 2) == 0, "opens");
	CHECK(aimport(1, 1, 3) == 0 && aimport(2, 2, 4) == 0, "imports");
	CHECK(gpu->ka_mode == 1 && hdr->ka.active == 1, "async latched");
	push(rec_release(1, 1), 5);   /* pending */
	CHECK(wait_reqs(1) == 0 && reqs[0].kind == REQ_RELEASE && reqs[0].slot == 1, "release started");
	CHECK(aimport(2, 3, 6) == 0, "slot 2 goes on while slot 1's release is pending");
	push(rec_import(1, 4), 7);    /* queued behind the release */
	usleep(50000);
	poll_answers();
	CHECK(count_of(5) == 0 && count_of(7) == 0, "slot 1: release and next import not answered yet");
	complete(0, 0);
	int ir = answer_of(5, 3000), ii = answer_of(7, 3000);
	CHECK(ir >= 0 && ii > ir && ans_rc[ir] == 0 && ans_rc[ii] == 0, "slot 1 answered in record order (release %d, "
	      "import %d)", ir, ii);
	CHECK(live_imports() == 3, "live imports %u, want 3", live_imports());
	CHECK(ctr(&gpu->ka_queued) >= 1, "one record waited behind another");
	/* close both (pending), then complete */
	push(rec_close(1), 8);
	push(rec_close(2), 9);
	CHECK(wait_reqs(3) == 0, "closes started");
	complete(2, 0);
	complete(1, 0);
	CHECK(answer_of(8, 3000) >= 0 && answer_of(9, 3000) >= 0, "closes answered");
	CHECK(open_slots() == 0 && live_imports() == 0, "end: %u open, %u imports", open_slots(), live_imports());
}

static void t_closes(void)
{
	for (uint32_t s = 0; s < 5; s++) {
		CHECK(aopen(s, (uint16_t)(10 + s)) == 0, "open %u", s);
		CHECK(aimport(s, 10 + s, (uint16_t)(20 + s)) == 0, "import %u", s);
	}
	for (uint32_t s = 0; s < 5; s++)
		push(rec_close(s), (uint16_t)(30 + s));
	CHECK(wait_reqs(5) == 0, "5 closes pending at once");
	poll_answers();
	for (uint32_t s = 0; s < 5; s++)
		CHECK(count_of((uint16_t)(30 + s)) == 0, "close %u waits for its done", s);
	const int order[5] = { 4, 0, 3, 1, 2 };
	for (int k = 0; k < 5; k++)
		complete(order[k], 0);
	for (uint32_t s = 0; s < 5; s++) {
		int i = answer_of((uint16_t)(30 + s), 3000);
		CHECK(i >= 0 && ans_rc[i] == 0, "close %u answered 0", s);
	}
	CHECK(umgpu_idle(gpu, 2000000000ull) == 0, "idle");
	CHECK(open_slots() == 0 && live_imports() == 0, "5 closes: %u open, %u imports", open_slots(), live_imports());
}

static void t_reopen(void)
{
	CHECK(aopen(3, 40) == 0, "open");
	push(rec_close(3), 41);
	CHECK(wait_reqs(1) == 0, "close pending");
	push(rec_open(3), 42);   /* the kernel never does this before the answer; the host keeps the order anyway */
	usleep(50000);
	poll_answers();
	CHECK(count_of(42) == 0, "reopen waits behind the close");
	complete(0, 0);
	int ic = answer_of(41, 3000), io = answer_of(42, 3000);
	CHECK(ic >= 0 && io > ic && ans_rc[ic] == 0 && ans_rc[io] == 0, "close then open (%d, %d)", ic, io);
	push(rec_close(3), 43);
	CHECK(wait_reqs(2) == 0, "close 2 pending");
	complete(1, 0);
	CHECK(answer_of(43, 3000) >= 0 && open_slots() == 0, "closed");
}

static void t_death(void)
{
	CHECK(aopen(4, 50) == 0 && aopen(5, 51) == 0, "opens");
	CHECK(aimport(4, 50, 52) == 0 && aimport(5, 51, 53) == 0 && aimport(5, 52, 54) == 0, "imports");
	push(rec_close(4), 55);
	push(rec_release(5, 51), 56);
	CHECK(wait_reqs(2) == 0, "close and release pending");
	usleep(50000);
	poll_answers();
	CHECK(count_of(55) == 0 && count_of(56) == 0, "nothing answered before the reap");
	/* the reap: metal completes both with -DE_IO, from another thread than the worker */
	complete(0, -DE_IO);
	complete(1, -DE_IO);
	int ic = answer_of(55, 3000), ir = answer_of(56, 3000);
	CHECK(ic >= 0 && ans_rc[ic] == -DE_IO, "close answered -DE_IO (%d)", ic >= 0 ? ans_rc[ic] : 1);
	CHECK(ir >= 0 && ans_rc[ir] == -DE_IO, "release answered -DE_IO (%d)", ir >= 0 ? ans_rc[ir] : 1);
	CHECK(gpu->slots[4].open && gpu->slots[4].nimports == 1, "CTMO: slot 4 stays open with its import (open %d, %u)",
	      gpu->slots[4].open, gpu->slots[4].nimports);
	CHECK(gpu->slots[5].nimports == 2, "slot 5 keeps the unreleased import counted (%u)", gpu->slots[5].nimports);
	int c0 = sync_closes;
	CHECK(aopen(4, 57) == 0 && sync_closes == c0 + 1, "reopen after the reap closes the old slot first (sync)");
	push(rec_close(4), 58);
	push(rec_close(5), 59);
	CHECK(wait_reqs(4) == 0, "closes pending");
	complete(2, 0);
	complete(3, 0);
	CHECK(answer_of(58, 3000) >= 0 && answer_of(59, 3000) >= 0, "closed");
	CHECK(open_slots() == 0 && live_imports() == 0, "death end: %u open, %u imports", open_slots(), live_imports());
}

static void t_startfail(void)
{
	CHECK(aopen(6, 60) == 0 && aimport(6, 60, 61) == 0, "open, import");
	start_fail = -DE_NODEV;
	push(rec_release(6, 60), 62);
	int ir = answer_of(62, 3000);
	CHECK(ir >= 0 && ans_rc[ir] == -DE_NODEV, "release start failure answered (%d)", ir >= 0 ? ans_rc[ir] : 1);
	push(rec_close(6), 63);
	int ic = answer_of(63, 3000);
	CHECK(ic >= 0 && ans_rc[ic] == -DE_IO && gpu->slots[6].open, "close start failure: -DE_IO, slot kept open");
	start_fail = 0;
	push(rec_close(6), 64);
	CHECK(wait_reqs(1) == 0, "close pending");
	complete(0, 0);
	CHECK(answer_of(64, 3000) >= 0 && open_slots() == 0 && live_imports() == 0, "closed, 0 imports");
}

static void t_early(void)
{
	CHECK(aopen(7, 70) == 0 && aimport(7, 70, 71) == 0, "open, import");
	start_early = 1;
	push(rec_release(7, 70), 72);
	int ir = answer_of(72, 3000);
	CHECK(ir >= 0 && ans_rc[ir] == 0, "done before start returned: release answered 0");
	push(rec_close(7), 73);
	int ic = answer_of(73, 3000);
	CHECK(ic >= 0 && ans_rc[ic] == 0, "done before start returned: close answered 0");
	start_early = 0;
	CHECK(open_slots() == 0 && live_imports() == 0, "early end");
}

static void t_tags(void)
{
	CHECK(aopen(1, 80) == 0 && aimport(1, 80, 81) == 0, "open, import");
	uint64_t bt = ctr(&gpu->ka_bad_tags), bc = ctr(&gpu->ka_bad_cookies);
	push(rec_release(1, 80), 82);   /* pending */
	CHECK(wait_reqs(1) == 0, "release pending");
	push(rec_nop(), 82);            /* tag in use */
	push(rec_nop(), 0);             /* tag 0 */
	push(rec_nop(), 83);            /* fine */
	CHECK(answer_of(83, 3000) >= 0, "a good record after the bad ones");
	CHECK(count_of(82) == 0 && ctr(&gpu->ka_bad_tags) == bt + 2, "2 refused, none answered (bad_tags +%llu)",
	      (unsigned long long)(ctr(&gpu->ka_bad_tags) - bt));
	umgpu_kreq_done(gpu, 0, 0);
	umgpu_kreq_done(gpu, 0xdeadbeefull, 0);
	CHECK(ctr(&gpu->ka_bad_cookies) == bc + 2, "unknown cookies ignored");
	complete(0, 0);
	CHECK(answer_of(82, 3000) >= 0 && count_of(82) == 1, "release answered once");
	complete(0, 0);                 /* repeated */
	CHECK(ctr(&gpu->ka_bad_cookies) == bc + 3, "a repeated done is ignored");
	/* an answered tag is free again once consumed */
	push(rec_nop(), 83);
	usleep(20000);
	poll_answers();
	CHECK(count_of(83) == 2, "tag reused after its answer was consumed");
	push(rec_close(1), 84);
	CHECK(wait_reqs(2) == 0, "close pending");
	complete(1, 0);
	CHECK(answer_of(84, 3000) >= 0 && open_slots() == 0 && live_imports() == 0, "tags end");
}

static void t_ring(void)
{
	consume = 0;
	for (int k = 0; k < 30; k++)
		push(rec_nop(), (uint16_t)(100 + k));
	usleep(100000);
	uint32_t head = __atomic_load_n(&hdr->ka.head, __ATOMIC_ACQUIRE);
	CHECK(head - tail == UMGPU_KA_ANSWERS, "24 answered without consuming (%u)", head - tail);
	consume = 1;
	poll_answers();
	umgpu_notify(gpu, UMGPU_QUEUE_KERNEL);   /* the kernel rings again after consuming (records left in the ring) */
	for (int k = 0; k < 30; k++)
		CHECK(answer_of((uint16_t)(100 + k), 3000) >= 0 && count_of((uint16_t)(100 + k)) == 1, "nop %d answered once", k);
}

static void t_tail(void)
{
	uint64_t b0 = ctr(&gpu->ka_bad_tail);
	consume = 0;
	__atomic_store_n(&hdr->ka.tail, tail + 1000, __ATOMIC_RELEASE);   /* ahead of head: bogus */
	push(rec_nop(), 200);
	usleep(50000);
	CHECK(ctr(&gpu->ka_bad_tail) == b0 + 1, "bogus tail counted");
	consume = 1;
	poll_answers();   /* writes the valid tail */
	umgpu_notify(gpu, UMGPU_QUEUE_KERNEL);
	CHECK(answer_of(200, 3000) >= 0, "answered once the tail is valid");
}

static void t_slotq(void)
{
	CHECK(aopen(2, 210) == 0 && aimport(2, 210, 211) == 0, "open, import");
	uint64_t f0 = ctr(&gpu->ka_slot_full);
	push(rec_release(2, 210), 212);   /* pending head */
	CHECK(wait_reqs(1) == 0, "release pending");
	for (int k = 0; k < 4; k++)       /* 3 fit behind it, the 4th is the slot's 5th */
		push(rec_import(2, 220 + k), (uint16_t)(213 + k));
	int ib = answer_of(216, 3000);
	CHECK(ib >= 0 && ans_rc[ib] == -DE_BUSY && ctr(&gpu->ka_slot_full) == f0 + 1, "5th record of the slot: -DE_BUSY");
	complete(0, 0);
	for (int k = 0; k < 3; k++) {
		int i = answer_of((uint16_t)(213 + k), 3000);
		CHECK(i >= 0 && ans_rc[i] == 0, "queued import %d answered 0", k);
	}
	push(rec_close(2), 217);
	CHECK(wait_reqs(2) == 0, "close pending");
	complete(1, 0);
	CHECK(answer_of(217, 3000) >= 0 && open_slots() == 0 && live_imports() == 0, "slotq end");
}

static void t_busy(void)
{
	CHECK(aopen(1, 250) == 0 && aopen(2, 251) == 0, "opens");
	CHECK(aimport(1, 250, 252) == 0 && aimport(2, 251, 253) == 0, "imports");
	push(rec_release(1, 250), 254);   /* pending in "metal" */
	CHECK(wait_reqs(1) == 0, "release pending");
	start_busy = 1;
	push(rec_close(2), 255);          /* metal's table full: parked, not failed */
	usleep(50000);
	poll_answers();
	CHECK(count_of(255) == 0 && ctr(&gpu->ka_busy) == 1, "busy close parked, unanswered (busy %llu)",
	      (unsigned long long)ctr(&gpu->ka_busy));
	CHECK(gpu->slots[2].open && gpu->slots[2].nimports == 1, "parked close leaves the slot as it was");
	complete(0, 0);                   /* frees a place: the close is started again */
	int ir = answer_of(254, 3000);
	CHECK(ir >= 0 && ans_rc[ir] == 0, "release answered");
	CHECK(wait_reqs(2) == 0 && reqs[1].kind == REQ_CLOSE && reqs[1].slot == 2, "parked close restarted");
	complete(1, 0);
	int ic = answer_of(255, 3000);
	CHECK(ic >= 0 && ans_rc[ic] == 0, "parked close answered 0, not -DE_IO");
	push(rec_close(1), 256);
	CHECK(wait_reqs(3) == 0, "close pending");
	complete(2, 0);
	CHECK(answer_of(256, 3000) >= 0 && open_slots() == 0 && live_imports() == 0, "busy end: 0 open, 0 imports");
}

static void t_badslot(void)
{
	push(rec_open(NSLOTS + 3), 230);
	int i = answer_of(230, 3000);
	CHECK(i >= 0 && ans_rc[i] == -DE_INVAL, "slot out of range: -DE_INVAL");
}

static void t_nohooks(void)
{
	CHECK(aopen(1, 240) == 0 && aimport(1, 240, 241) == 0, "open, import");
	int r0 = sync_releases, c0 = sync_closes;
	push(rec_release(1, 240), 242);
	push(rec_close(1), 243);
	int ir = answer_of(242, 3000), ic = answer_of(243, 3000);
	CHECK(ir >= 0 && ic > ir && !ans_rc[ir] && !ans_rc[ic], "sync hooks answered by tag in order");
	CHECK(sync_releases == r0 + 1 && sync_closes == c0 + 1 && nreqs == 0, "the synchronous hooks served");
	CHECK(open_slots() == 0 && live_imports() == 0, "nohooks end");
}

static int run(const char *name, const struct umgpu_mtl_ops *ops, int async, void (*fn)(void))
{
	if (dev_up(ops))
		return 77;
	if (async)
		async_on();
	int f0 = fails;
	fn();
	CHECK(umgpu_idle(gpu, 3000000000ull) == 0, "%s: idle at the end", name);
	pthread_mutex_lock(&gpu->lock);
	uint32_t left = gpu->kq_inflight;
	pthread_mutex_unlock(&gpu->lock);
	CHECK(left == 0, "%s: %u requests left", name, left);
	umgpu_destroy(gpu);
	gpu = NULL;
	printf("%s: %s\n", name, fails == f0 ? "ok" : "FAILED");
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(120);
	ramfd = memfd_create("xnu-um-ram", 0);
	if (ramfd < 0 || ftruncate(ramfd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ramfd, 0);
	if (ram == MAP_FAILED)
		return 2;
	if (run("legacy", &mops, 0, t_legacy) == 77)
		return 77;
	setenv("UMGPU_NO_KRING_ASYNC", "1", 1);
	run("nocap", &mops, 0, t_nocap);
	unsetenv("UMGPU_NO_KRING_ASYNC");
	run("order", &mops, 1, t_order);
	run("closes", &mops, 1, t_closes);
	run("reopen", &mops, 1, t_reopen);
	run("death", &mops, 1, t_death);
	run("startfail", &mops, 1, t_startfail);
	run("early", &mops, 1, t_early);
	run("tags", &mops, 1, t_tags);
	run("ring", &mops, 1, t_ring);
	run("tail", &mops, 1, t_tail);
	run("slotq", &mops, 1, t_slotq);
	run("busy", &mops, 1, t_busy);
	run("badslot", &mops, 1, t_badslot);
	run("nohooks", &mops_sync, 1, t_nohooks);
	if (fails) {
		printf("test_kring_async: FAILED (%d failures)\n", fails);
		return 1;
	}
	printf("test_kring_async: PASSED (0 failures)\n");
	return 0;
}
