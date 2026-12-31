/*
 * P-MTL-KA: the launcher with several requests in flight (umtl_launch.c), against tests/fake_metald.c (no GPU).
 * Build: make test_ka (short ACK timeout and reap bound, MTLD_TEST_HOOKS), also under TSan and ASan.
 *   $(O)/test_ka <fake_metald path> [case]
 * Cases: sync, ooo, five, full, junk, stale, killed, race, wedge, cfgdie, cfgdie2, partial, partialk, all (default).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "../umtl_launch.h"
#include "ka_fake.h"

#ifndef MTLD_ACK_TIMEOUT_MS
#error "build with the test bounds (make test_ka)"
#endif
void mtld_test_counts(struct mtld_launcher *L, uint32_t *unmatched, uint32_t *kills, uint32_t *inuse);
void mtld_test_withhold_exit(struct mtld_launcher *L, int on);
int mtld_test_deliver_exit(struct mtld_launcher *L);
void mtld_test_config_delay(struct mtld_launcher *L, int ms);
void mtld_test_undos(struct mtld_launcher *L, uint32_t *undos, uint32_t *held);

void um_log(const char *fmt, ...);   /* runtime/helper.c and the launcher log through this (runtime.h) */
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "xnu-um: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static const char *FAKE;
static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)
#define T_MS MTLD_ACK_TIMEOUT_MS
#define R_MS MTLD_REAP_MS

static uint64_t ms_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* ------------------------------------------------------------------ completions */
#define DMAX 512
static struct {
	pthread_mutex_t lk;
	pthread_cond_t cv;
	int n, dups, deads;
	uint64_t cookie[DMAX], t[DMAX];
	int rc[DMAX];
} D = { .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void on_done(void *ctx, uint64_t cookie, int rc)
{
	(void)ctx;
	pthread_mutex_lock(&D.lk);
	for (int i = 0; i < D.n; i++)
		if (D.cookie[i] == cookie)
			D.dups++;
	if (D.n < DMAX) {
		D.cookie[D.n] = cookie;
		D.rc[D.n] = rc;
		D.t[D.n] = ms_now();
		D.n++;
	}
	pthread_cond_broadcast(&D.cv);
	pthread_mutex_unlock(&D.lk);
}

static void on_dead(void *ctx, int ws)
{
	(void)ctx;
	(void)ws;
	pthread_mutex_lock(&D.lk);
	D.deads++;
	pthread_mutex_unlock(&D.lk);
}

static void d_reset(void)
{
	pthread_mutex_lock(&D.lk);
	D.n = D.dups = D.deads = 0;
	pthread_mutex_unlock(&D.lk);
}

/* index of cookie's completion, waiting up to ms; -1: none */
static int d_wait(uint64_t cookie, int ms)
{
	const uint64_t until = ms_now() + (uint64_t)ms;
	pthread_mutex_lock(&D.lk);
	for (;;) {
		for (int i = 0; i < D.n; i++)
			if (D.cookie[i] == cookie) {
				pthread_mutex_unlock(&D.lk);
				return i;
			}
		const uint64_t now = ms_now();
		if (now >= until)
			break;
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 20 * 1000000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		pthread_cond_timedwait(&D.cv, &D.lk, &ts);
	}
	pthread_mutex_unlock(&D.lk);
	return -1;
}

static int d_count(uint64_t cookie)
{
	int c = 0;
	pthread_mutex_lock(&D.lk);
	for (int i = 0; i < D.n; i++)
		c += D.cookie[i] == cookie;
	pthread_mutex_unlock(&D.lk);
	return c;
}

static int d_get(const int *v)
{
	pthread_mutex_lock(&D.lk);
	const int x = *v;
	pthread_mutex_unlock(&D.lk);
	return x;
}

/* on_dead runs right after the reap's completions are delivered (outside the launcher's lock), so a test that just
   saw them waits a little for it: the count after up to 1 s */
static int d_deads_after(int want)
{
	for (int i = 0; i < 100 && d_get(&D.deads) < want; i++)
		usleep(10000);
	return d_get(&D.deads);
}

/* ------------------------------------------------------------------ helpers */
static int memfd = -1;
static struct ka_ctl *K;

static void k_reset(void)
{
	const uint32_t last = K->last_seq;
	memset(K, 0, sizeof(*K));
	K->magic = KA_MAGIC;
	K->last_seq = last;
}

static struct mtld_launcher *spawn(int respawn)
{
	struct mtld_launch_cfg lc;
	memset(&lc, 0, sizeof(lc));
	lc.helper_path = FAKE;
	lc.mem_fd = memfd;
	lc.cfg.mem_size = 1u << 20;
	lc.cfg.nslots = 64;
	lc.cfg.threads = 1;
	lc.cfg.mem_budget = 1u << 20;
	lc.cfg.slot_budget = 1u << 20;
	lc.respawn = respawn;
	lc.on_done = on_done;
	lc.on_dead = on_dead;
	struct mtld_launcher *L = NULL;
	struct mtld_ready r;
	const char *why = NULL;
	int rc = mtld_spawn(&lc, &L, &r, &why);
	CHECK(rc == 0 && L, "spawn: %d %s", rc, why ? why : "");
	return rc ? NULL : L;
}

static int open_slot(struct mtld_launcher *L, uint32_t slot)
{
	struct mtld_slot_open m;
	memset(&m, 0, sizeof(m));
	m.slot = slot;
	m.off = 4096;
	m.len = 4096;
	return mtld_slot_open(L, &m);
}

static int import1(struct mtld_launcher *L, uint32_t slot, uint32_t id)
{
	struct mtld_seg sg = { .off = 8192, .len = 4096 };
	return mtld_mem_import(L, slot, id, 0, &sg, 1);
}

static void counts(struct mtld_launcher *L, uint32_t *un, uint32_t *kills, uint32_t *inuse)
{
	mtld_test_counts(L, un, kills, inuse);
}

static uint64_t cookie_next = 1000;

/* ------------------------------------------------------------------ cases */
/* the synchronous API, unchanged, including a sync close behind an async one */
static void c_sync(void)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(0);
	if (!L)
		return;
	CHECK(open_slot(L, 1) == 0, "open 1");
	CHECK(open_slot(L, 2) == 0, "open 2");
	CHECK(import1(L, 1, 7) == 0, "import");
	CHECK(mtld_mem_release(L, 1, 7) == 0, "release");
	struct mtld_stats_reply sr;
	CHECK(mtld_stats(L, &sr) == 0, "stats");
	K->close_delay_ms[2] = 300;
	const uint64_t ck = cookie_next++;
	uint64_t t0 = ms_now();
	CHECK(mtld_slot_close_start(L, 2, ck) == 0, "async close 2");
	CHECK(ms_now() - t0 < 100, "async close start took %llu ms", (unsigned long long)(ms_now() - t0));
	CHECK(mtld_slot_close(L, 1) == 0, "sync close 1 (behind the async one)");
	const uint64_t dt = ms_now() - t0;
	CHECK(dt >= 280, "sync close returned before the one ahead of it (%llu ms)", (unsigned long long)dt);
	const int i = d_wait(ck, 2000);
	CHECK(i >= 0 && D.rc[i] == 0, "async close done rc %d", i >= 0 ? D.rc[i] : 99);
	CHECK(open_slot(L, 1) == 0, "reopen 1");
	CHECK(mtld_slot_close(L, 1) == 0, "close 1 again");
	uint32_t un, kills, inuse;
	counts(L, &un, &kills, &inuse);
	CHECK(un == 0 && kills == 0 && inuse == 0, "unmatched %u kills %u in use %u", un, kills, inuse);
	mtld_shutdown(L);
	CHECK(d_get(&D.dups) == 0, "duplicate completions %d", d_get(&D.dups));
	printf("sync: done\n");
}

/* out-of-order ACKs: an open and an import answered while a close is pending */
static void c_ooo(void)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(0);
	if (!L)
		return;
	CHECK(open_slot(L, 1) == 0 && open_slot(L, 2) == 0, "opens");
	K->close_delay_ms[1] = 800;
	const uint64_t ck = cookie_next++;
	const uint64_t t0 = ms_now();
	CHECK(mtld_slot_close_start(L, 1, ck) == 0, "async close");
	CHECK(open_slot(L, 3) == 0, "open 3 while the close is pending");
	CHECK(import1(L, 2, 9) == 0, "import while the close is pending");
	const uint64_t t1 = ms_now() - t0;
	CHECK(t1 < 300, "open + import took %llu ms behind a pending close", (unsigned long long)t1);
	CHECK(d_count(ck) == 0, "close done too early");
	const int i = d_wait(ck, 3000);
	CHECK(i >= 0 && D.rc[i] == 0 && D.t[i] - t0 >= 750, "close done rc %d after %lld ms", i >= 0 ? D.rc[i] : 99,
	      i >= 0 ? (long long)(D.t[i] - t0) : -1);
	printf("ooo: open + import in %llu ms behind an 800 ms close; close answered after %lld ms\n",
	       (unsigned long long)t1, i >= 0 ? (long long)(D.t[i] - t0) : -1);
	mtld_shutdown(L);
}

/* 5 closes, two slow: each one's deadline starts at its turn, so none times out though the last ends after T */
static void c_five(void)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(0);
	if (!L)
		return;
	for (uint32_t s = 1; s <= 5; s++)
		CHECK(open_slot(L, s) == 0, "open %u", s);
	K->close_delay_ms[1] = T_MS * 4 / 5;
	K->close_delay_ms[2] = T_MS * 4 / 5;
	uint64_t ck[6];
	const uint64_t t0 = ms_now();
	for (uint32_t s = 1; s <= 5; s++) {
		ck[s] = cookie_next++;
		CHECK(mtld_slot_close_start(L, s, ck[s]) == 0, "close %u", s);
	}
	uint64_t last = 0;
	for (uint32_t s = 1; s <= 5; s++) {
		const int i = d_wait(ck[s], 4 * T_MS);
		CHECK(i >= 0 && D.rc[i] == 0, "close %u rc %d", s, i >= 0 ? D.rc[i] : 99);
		if (i >= 0 && D.t[i] - t0 > last)
			last = D.t[i] - t0;
	}
	uint32_t un, kills, inuse;
	counts(L, &un, &kills, &inuse);
	CHECK(kills == 0, "a healthy helper was killed (%u)", kills);
	CHECK(last > (uint64_t)T_MS, "the last close ended at %llu ms, not after T %d", (unsigned long long)last, T_MS);
	CHECK(K->starts == 1, "helper restarted (%u starts)", K->starts);
	printf("five: 5 closes (two of %d ms) all answered 0, last after %llu ms > T %d ms, kills %u\n", T_MS * 4 / 5,
	       (unsigned long long)last, T_MS, kills);
	mtld_shutdown(L);
}

struct stats_arg {
	struct mtld_launcher *L;
	int rc;
};
static void *stats_thr(void *a)
{
	struct stats_arg *s = a;
	struct mtld_stats_reply r;
	s->rc = mtld_stats(s->L, &r);
	return NULL;
}

/* full table: 16 async releases in flight, the 17th -EBUSY (parked by the core), opens still served; the sync part
   full: one of 5 concurrent stats -EBUSY */
static void c_full(void)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(0);
	if (!L)
		return;
	CHECK(open_slot(L, 1) == 0, "open");
	K->release_delay_ms = 40;
	uint64_t ck[MTLD_ASYNC_MAX + 1];
	for (int i = 0; i < MTLD_ASYNC_MAX; i++) {
		ck[i] = cookie_next++;
		CHECK(mtld_mem_release_start(L, 1, (uint32_t)i + 1, ck[i]) == 0, "release %d", i);
	}
	ck[MTLD_ASYNC_MAX] = cookie_next++;
	CHECK(mtld_mem_release_start(L, 1, 99, ck[MTLD_ASYNC_MAX]) == -EBUSY, "17th release not -EBUSY");
	const uint64_t t0 = ms_now();
	CHECK(open_slot(L, 2) == 0, "open with the async part full");
	CHECK(ms_now() - t0 < 300, "open took %llu ms", (unsigned long long)(ms_now() - t0));
	for (int i = 0; i < MTLD_ASYNC_MAX; i++) {
		const int j = d_wait(ck[i], 4 * T_MS);
		CHECK(j >= 0 && D.rc[j] == 0, "release %d rc %d", i, j >= 0 ? D.rc[j] : 99);
	}
	CHECK(d_count(ck[MTLD_ASYNC_MAX]) == 0, "a refused start completed");
	CHECK(mtld_mem_release_start(L, 1, 99, ck[MTLD_ASYNC_MAX]) == 0, "retry after the dones");
	CHECK(d_wait(ck[MTLD_ASYNC_MAX], 2 * T_MS) >= 0, "retried release done");
	K->stats_delay_ms = 600;
	struct stats_arg sa[MTLD_SYNC_MAX + 1];
	pthread_t th[MTLD_SYNC_MAX + 1];
	for (int i = 0; i <= MTLD_SYNC_MAX; i++) {
		sa[i].L = L;
		sa[i].rc = 99;
		pthread_create(&th[i], NULL, stats_thr, &sa[i]);
	}
	int busy = 0, ok = 0;
	for (int i = 0; i <= MTLD_SYNC_MAX; i++) {
		pthread_join(th[i], NULL);
		busy += sa[i].rc == -EBUSY;
		ok += sa[i].rc == 0;
	}
	CHECK(busy >= 1 && busy + ok == MTLD_SYNC_MAX + 1, "%d stats ok, %d busy", ok, busy);
	uint32_t un, kills, inuse;
	counts(L, &un, &kills, &inuse);
	CHECK(kills == 0 && inuse == 0, "kills %u in use %u", kills, inuse);
	printf("full: 16 releases in flight, 17th -EBUSY then OK; open served meanwhile; %d of %d concurrent stats "
	       "-EBUSY\n", busy, MTLD_SYNC_MAX + 1);
	mtld_shutdown(L);
}

/* duplicate, unknown-seq and wrong-type ACKs are ignored and counted; each request completes once */
static void c_junk(void)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(0);
	if (!L)
		return;
	CHECK(open_slot(L, 1) == 0 && open_slot(L, 2) == 0, "opens");
	K->junk_acks = 1;
	K->dup_acks = 1;
	K->close_delay_ms[1] = 50;
	const uint64_t c1 = cookie_next++, c2 = cookie_next++;
	CHECK(mtld_mem_release_start(L, 2, 5, c2) == 0, "release start");
	CHECK(mtld_slot_close_start(L, 1, c1) == 0, "close start");
	CHECK(mtld_mem_release(L, 2, 6) == 0, "sync release among junk");
	CHECK(d_wait(c1, 2000) >= 0 && d_wait(c2, 2000) >= 0, "dones");
	usleep(200000);
	CHECK(d_count(c1) == 1 && d_count(c2) == 1 && d_get(&D.dups) == 0, "completions c1 %d c2 %d dups %d", d_count(c1),
	      d_count(c2), d_get(&D.dups));
	uint32_t un, kills, inuse;
	counts(L, &un, &kills, &inuse);
	CHECK(un >= 9, "unmatched ACKs counted %u (3 requests x (dup + unknown + wrong type))", un);
	CHECK(kills == 0, "kills %u", kills);
	printf("junk: %u stray ACKs ignored, each request completed once\n", un);
	mtld_shutdown(L);
}

/* the helper is killed with several requests pending (a close never answered, releases behind it): all complete
   once with 0 after the reap (its mappings are gone), on_dead once, then the respawned generation serves; an
   old-generation seq ACKed by the new helper matches nothing; a close of an old-generation slot answers 0 */
static void c_killed(int stale)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(1);
	if (!L)
		return;
	CHECK(open_slot(L, 1) == 0 && open_slot(L, 2) == 0, "opens");
	K->noack_close = 1 + 1;
	K->stale_ack = stale;
	uint64_t ck[5];
	const uint64_t t0 = ms_now();
	ck[0] = cookie_next++;
	CHECK(mtld_slot_close_start(L, 1, ck[0]) == 0, "close (never answered)");
	for (int i = 1; i < 4; i++) {
		ck[i] = cookie_next++;
		CHECK(mtld_mem_release_start(L, 2, (uint32_t)i, ck[i]) == 0, "release %d", i);
	}
	for (int i = 0; i < 4; i++) {
		const int j = d_wait(ck[i], T_MS + R_MS + 3000);
		CHECK(j >= 0 && D.rc[j] == 0, "pending %d rc %d", i, j >= 0 ? D.rc[j] : 99);
		CHECK(j < 0 || D.t[j] - t0 >= (uint64_t)T_MS, "answered before the deadline (%lld ms)",
		      j >= 0 ? (long long)(D.t[j] - t0) : -1);
	}
	CHECK(d_deads_after(1) == 1, "on_dead %d times", d_get(&D.deads));
	uint32_t un, kills, inuse;
	counts(L, &un, &kills, &inuse);
	CHECK(kills == 1, "kills %u", kills);
	/* the respawn (1 s backoff) */
	int rc = -1;
	for (int i = 0; i < 60 && rc; i++) {
		usleep(100000);
		rc = open_slot(L, 3);
	}
	CHECK(rc == 0, "open on the respawned helper: %d", rc);
	K->noack_close = 0;
	const uint64_t c5 = cookie_next++;
	CHECK(mtld_slot_close_start(L, 2, c5) == 0, "close of an old-generation slot");
	const int j = d_wait(c5, 2000);
	CHECK(j >= 0 && D.rc[j] == 0, "old-generation close rc %d", j >= 0 ? D.rc[j] : 99);
	CHECK(mtld_slot_close(L, 3) == 0, "close 3");
	usleep(100000);
	uint32_t un2, kills2, inuse2;
	counts(L, &un2, &kills2, &inuse2);
	if (stale)
		CHECK(un2 >= 1, "the stale ACK was not counted (%u)", un2);
	CHECK(inuse2 == 0 && d_get(&D.dups) == 0, "in use %u dups %d", inuse2, d_get(&D.dups));
	printf("killed%s: 4 pending answered 0 once after the reap (%lld ms), respawned, old slot closed 0%s\n",
	       stale ? " + stale ACK" : "", (long long)(D.t[0] - t0), stale ? ", stale ACK ignored" : "");
	mtld_shutdown(L);
}

/* a deadline racing an ACK: the close is answered right around T; it completes exactly once either way */
static void c_race(void)
{
	const int d[] = { T_MS - 20, T_MS - 5, T_MS, T_MS + 5, T_MS + 20, T_MS - 1 };
	int acked = 0, killed = 0;
	for (unsigned r = 0; r < sizeof(d) / sizeof(d[0]); r++) {
		k_reset();
		d_reset();
		struct mtld_launcher *L = spawn(0);
		if (!L)
			return;
		CHECK(open_slot(L, 1) == 0 && open_slot(L, 2) == 0, "opens");
		K->close_delay_ms[1] = (uint32_t)d[r];
		const uint64_t c1 = cookie_next++, c2 = cookie_next++;
		CHECK(mtld_slot_close_start(L, 1, c1) == 0, "close");
		CHECK(mtld_mem_release_start(L, 2, 1, c2) == 0, "release behind it");
		const int i = d_wait(c1, T_MS + R_MS + 3000), j = d_wait(c2, 2 * T_MS + R_MS + 3000);
		usleep(100000);
		CHECK(i >= 0 && j >= 0 && d_count(c1) == 1 && d_count(c2) == 1 && d_get(&D.dups) == 0,
		      "round %u: completions %d %d dups %d", r, d_count(c1), d_count(c2), d_get(&D.dups));
		/* by its ACK or by the kill + reap, both answer 0 (after the reap nothing of the helper is mapped); the kill
		   counter tells which */
		uint32_t un, kills, inuse;
		counts(L, &un, &kills, &inuse);
		if (i >= 0) {
			acked += !kills;
			killed += kills != 0;
			CHECK(D.rc[i] == 0 && kills <= 1, "round %u rc %d kills %u", r, D.rc[i], kills);
			if (j >= 0)
				CHECK(D.rc[j] == 0, "round %u: release rc %d after close rc %d", r, D.rc[j], D.rc[i]);
		}
		mtld_shutdown(L);
	}
	printf("race: %d rounds, close answered by its ACK %d times, by the kill + reap %d times, never twice\n",
	       (int)(sizeof(d) / sizeof(d[0])), acked, killed);
}

/* wedged: killed, its exit withheld: sync requests of its slots answer "held" at once, opens -ENODEV, async ones
   stay unanswered until the reap, then 0 once (nothing of it is mapped any more) */
static void c_wedge(void)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(0);
	if (!L)
		return;
	CHECK(open_slot(L, 1) == 0 && open_slot(L, 2) == 0, "opens");
	K->noack_close = 1 + 1;
	mtld_test_withhold_exit(L, 1);
	const uint64_t c1 = cookie_next++;
	CHECK(mtld_slot_close_start(L, 1, c1) == 0, "close");
	usleep((useconds_t)(T_MS + R_MS + 500) * 1000u);
	CHECK(d_count(c1) == 0, "answered while wedged");
	uint64_t t0 = ms_now();
	CHECK(mtld_mem_release(L, 2, 1) == -EIO, "sync release while wedged");
	CHECK(mtld_slot_close(L, 2) == MTLD_E_MAPPED, "sync close while wedged");
	CHECK(open_slot(L, 3) == -ENODEV, "open while wedged");
	CHECK(import1(L, 2, 4) == -EIO, "import while wedged");
	CHECK(ms_now() - t0 < 200, "wedged answers took %llu ms", (unsigned long long)(ms_now() - t0));
	const uint64_t c2 = cookie_next++;
	CHECK(mtld_mem_release_start(L, 2, 2, c2) == 0, "async release while wedged (held)");
	usleep(300000);
	CHECK(d_count(c2) == 0, "held release answered while wedged");
	CHECK(d_get(&D.deads) == 1, "on_dead %d", d_get(&D.deads));
	CHECK(mtld_test_deliver_exit(L) == 1, "deliver the withheld exit");
	CHECK(d_wait(c1, 1000) >= 0 && d_wait(c2, 1000) >= 0, "answered at the reap");
	usleep(100000);
	CHECK(d_count(c1) == 1 && d_count(c2) == 1, "completions %d %d", d_count(c1), d_count(c2));
	int i = d_wait(c1, 0), j = d_wait(c2, 0);
	CHECK(i >= 0 && j >= 0 && D.rc[i] == 0 && D.rc[j] == 0, "rc %d %d", i >= 0 ? D.rc[i] : 99,
	      j >= 0 ? D.rc[j] : 99);
	CHECK(d_get(&D.deads) == 1, "on_dead again at the reap (%d)", d_get(&D.deads));
	printf("wedge: async answered only at the reap (0), sync held at once, open refused\n");
	mtld_shutdown(L);
}

/* review fix: the respawned helper (start 2) dies right after its CONFIG ACK, then start 3 comes up. Each start has
   its own generation number (3 now, not 2 again), and the reap of start 2 does not count against start 3: its slots
   are served by the helper, not answered at once as if reaped. delay: the launcher waits 300 ms after each CONFIG ACK
   (test hook), so start 2's exit lands before it is marked up (the respawn fails; on_dead once: the case of the fix);
   without it the exit usually lands just after (it was up a moment; on_dead twice). */
static void c_cfgdie(int delay)
{
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(1);
	if (!L)
		return;
	if (delay)
		mtld_test_config_delay(L, 300);
	CHECK(mtld_generation(L) == 1, "cfgdie: first generation %u", mtld_generation(L));
	CHECK(open_slot(L, 1) == 0, "cfgdie: open");
	K->exit_after_config = 2;
	K->noack_close = 1 + 1;   /* start 1 is killed for this close's missing ACK */
	const uint64_t c1 = cookie_next++;
	CHECK(mtld_slot_close_start(L, 1, c1) == 0, "cfgdie: close");
	const int i = d_wait(c1, T_MS + R_MS + 3000);
	CHECK(i >= 0 && D.rc[i] == 0, "cfgdie: close rc %d after the reap", i >= 0 ? D.rc[i] : 99);
	K->noack_close = 0;
	int rc = -1;
	for (int k = 0; k < 120 && rc; k++) {   /* backoff 1 s (start 2 dies), then 2 s (start 3) */
		usleep(100000);
		rc = open_slot(L, 2);
	}
	CHECK(rc == 0, "cfgdie: open on start 3: %d", rc);
	const uint32_t g = mtld_generation(L), starts = K->starts, deads = (uint32_t)d_get(&D.deads);
	CHECK(starts == 3 && g == 3, "cfgdie: starts %u, generation %u (a number given out twice?)", starts, g);
	CHECK(delay ? deads == 1 : deads == 1 || deads == 2, "cfgdie: on_dead %u", deads);
	const uint32_t closes = K->got[MTLD_SLOT_CLOSE];
	const uint64_t c2 = cookie_next++;
	CHECK(mtld_slot_close_start(L, 2, c2) == 0, "cfgdie: close on start 3");
	const int j = d_wait(c2, 2000);
	CHECK(j >= 0 && D.rc[j] == 0 && K->got[MTLD_SLOT_CLOSE] == closes + 1, "cfgdie: close rc %d, reached the helper "
	      "%u times (1: served, not answered as reaped)", j >= 0 ? D.rc[j] : 99, K->got[MTLD_SLOT_CLOSE] - closes);
	CHECK(open_slot(L, 3) == 0 && import1(L, 3, 9) == 0 && mtld_mem_release(L, 3, 9) == 0 &&
	      mtld_slot_close(L, 3) == 0, "cfgdie: open, import, release, close on start 3");
	uint32_t un, kills, inuse;
	counts(L, &un, &kills, &inuse);
	CHECK(inuse == 0 && d_get(&D.dups) == 0, "cfgdie: in use %u dups %d", inuse, d_get(&D.dups));
	printf("cfgdie%s: start 2 died after its CONFIG ACK (%s); start 3 is generation %u and serves its slots\n",
	       delay ? " (delayed)" : "", deads == 1 ? "before it was marked up: respawn failed" :
	       "just after it was marked up", g);
	mtld_shutdown(L);
}

/* a 3-packet import whose packet 2 is refused (as metald's order guard refuses): the import fails, and only once the
   helper maps nothing of it (the launcher's release of packet 1 answered, or the helper reaped); then the id is
   used (released, again) and imported anew. killed: the helper answers nothing after the refusal (it is killed for
   the missing release ACK; the error comes after the reap, then the respawn) */
#define KA_PARTIAL_ID 0x80000055u
static int import3(struct mtld_launcher *L, uint32_t slot, uint32_t id)
{
	static struct mtld_seg segs[600];
	for (uint32_t k = 0; k < 600; k++)
		segs[k] = (struct mtld_seg){ 8192 + (uint64_t)k * 4096u, 4096u };
	return mtld_mem_import(L, slot, id, 0, segs, 600);
}
static void c_partial(int killed)
{
	const char *nm = killed ? "partial-killed" : "partial";
	k_reset();
	d_reset();
	struct mtld_launcher *L = spawn(1);
	if (!L)
		return;
	CHECK(600 > 2 * MTLD_MAX_SEGS && 600 <= 3 * MTLD_MAX_SEGS, "%s: 600 segments are 3 packets", nm);
	CHECK(open_slot(L, 1) == 0, "%s: open", nm);
	K->model = 1;
	K->refuse_pkt = 2;
	K->stop_after_refuse = (uint32_t)killed;
	const uint32_t x = KA_PARTIAL_ID & 63;
	const uint64_t t0 = ms_now();
	const int rc = import3(L, 1, KA_PARTIAL_ID);
	const uint64_t dt = ms_now() - t0;
	/* when it returned: what the helper maps of it, and whether the release was answered first */
	const uint32_t pkts = K->obj_pkts[x], rel_acked = K->acked[MTLD_MEM_RELEASE], dropped = K->partial_released;
	uint32_t undos = 0, held = 0, un, kills, inuse;
	mtld_test_undos(L, &undos, &held);
	counts(L, &un, &kills, &inuse);
	CHECK(K->refused == 1 && K->got[MTLD_MEM_IMPORT] == 2, "%s: refused %u, import packets sent %u", nm, K->refused,
	      K->got[MTLD_MEM_IMPORT]);
	CHECK(undos == 1 && held == 0, "%s: undos %u held %u", nm, undos, held);
	if (!killed) {
		CHECK(rc == -EBUSY, "%s: import rc %d", nm, rc);
		CHECK(rel_acked == 1 && dropped == 1 && pkts == 0, "%s: at the error: release ACKs %u, partial objects "
		      "dropped %u, packets still mapped %u", nm, rel_acked, dropped, pkts);
		CHECK(kills == 0, "%s: kills %u", nm, kills);
		/* use the id: the helper has nothing by that id (release -2, sync and async), then import it anew */
		CHECK(mtld_mem_release(L, 1, KA_PARTIAL_ID) == -2, "%s: release of the failed id", nm);
		const uint64_t ck = cookie_next++;
		CHECK(mtld_mem_release_start(L, 1, KA_PARTIAL_ID, ck) == 0, "%s: async release start", nm);
		const int j = d_wait(ck, 2000);
		CHECK(j >= 0 && D.rc[j] == -2, "%s: async release of the failed id rc %d", nm, j >= 0 ? D.rc[j] : 99);
	} else {
		CHECK(rc == -EBUSY, "%s: import rc %d (the refusal's error, given after the reap)", nm, rc);
		CHECK(dt >= (uint64_t)T_MS && rel_acked == 0 && kills == 1, "%s: error after %llu ms, release ACKs %u, kills "
		      "%u (the error only after the reap)", nm, (unsigned long long)dt, rel_acked, kills);
		CHECK(d_deads_after(1) == 1, "%s: on_dead %d", nm, d_get(&D.deads));
		K->stop_after_refuse = 0;
		/* use the id: its slot belongs to the reaped helper, so its release answers 0 at once */
		CHECK(mtld_mem_release(L, 1, KA_PARTIAL_ID) == 0, "%s: release on the reaped slot", nm);
		CHECK(mtld_slot_close(L, 1) == 0, "%s: close of the reaped slot (answers 0 at once)", nm);
		int orc = -1;
		for (int i = 0; i < 60 && orc; i++) {   /* the respawn (1 s backoff) */
			usleep(100000);
			orc = open_slot(L, 1);
		}
		CHECK(orc == 0, "%s: reopen on the respawned helper %d", nm, orc);
		CHECK(K->starts == 2, "%s: starts %u", nm, K->starts);
	}
	/* the id again: whole, then released */
	const int rc2 = import3(L, 1, KA_PARTIAL_ID);
	CHECK(rc2 == 0 && K->obj_full[x] && K->obj_pkts[x] == 3, "%s: reimport rc %d, packets %u full %u", nm, rc2,
	      K->obj_pkts[x], K->obj_full[x]);
	CHECK(mtld_mem_release(L, 1, KA_PARTIAL_ID) == 0 && K->obj_pkts[x] == 0, "%s: release after the reimport", nm);
	CHECK(mtld_slot_close(L, 1) == 0, "%s: close", nm);
	counts(L, &un, &kills, &inuse);
	CHECK(inuse == 0 && d_get(&D.dups) == 0, "%s: in use %u dups %d", nm, inuse, d_get(&D.dups));
	printf("%s: packet 2 of 3 refused: import rc %d after %llu ms, %s; the id released, imported again whole and "
	       "released\n", nm, rc, (unsigned long long)dt,
	       killed ? "only after the kill and the reap (the helper answered nothing more)" :
	                "after the launcher's release of packet 1 was answered (nothing left mapped)");
	mtld_shutdown(L);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: %s <fake_metald> [case]\n", argv[0]);
		return 2;
	}
	FAKE = argv[1];
	const char *c = argc > 2 ? argv[2] : "all";
	memfd = memfd_create("xnu-um-gpu", MFD_CLOEXEC);
	if (memfd < 0 || ftruncate(memfd, 1u << 20) ||
	    (K = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0)) == MAP_FAILED) {
		perror("memfd");
		return 2;
	}
	K->magic = KA_MAGIC;
	printf("test_ka: ACK timeout %d ms, reap bound %d ms, %d async + %d sync entries\n", T_MS, R_MS, MTLD_ASYNC_MAX,
	       MTLD_SYNC_MAX);
	const int all = !strcmp(c, "all");
	if (all || !strcmp(c, "sync"))
		c_sync();
	if (all || !strcmp(c, "ooo"))
		c_ooo();
	if (all || !strcmp(c, "five"))
		c_five();
	if (all || !strcmp(c, "full"))
		c_full();
	if (all || !strcmp(c, "junk"))
		c_junk();
	if (all || !strcmp(c, "killed"))
		c_killed(0);
	if (all || !strcmp(c, "stale"))
		c_killed(1);
	if (all || !strcmp(c, "race"))
		c_race();
	if (all || !strcmp(c, "wedge"))
		c_wedge();
	if (all || !strcmp(c, "cfgdie"))
		c_cfgdie(0);
	if (all || !strcmp(c, "cfgdie2"))
		c_cfgdie(1);
	if (all || !strcmp(c, "partial"))
		c_partial(0);
	if (all || !strcmp(c, "partialk"))
		c_partial(1);
	printf("%s: %d checks, %d failures\n", fails ? "FAILED" : "PASSED", checks, fails);
	return fails ? 1 : 0;
}
