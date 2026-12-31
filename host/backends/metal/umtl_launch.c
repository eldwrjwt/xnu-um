/*
 * Launcher side of the xnu-um-metald protocol (see umtl_launch.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "umtl_launch.h"
#include "../../runtime/um_helper.h"

/* P-MTL-CTMO: how long a request waits for its ACK, and how long a helper killed for a missing ACK has to be reaped.
   The slowest legitimate wait is a close or release behind the slot's GPU work: up to 8.1 s seen (gpu ct1 mt1,
   contended and CPU-throttled host). Test builds lower both with -D. */
#ifndef MTLD_ACK_TIMEOUT_MS
#define MTLD_ACK_TIMEOUT_MS 30000
#endif
#ifndef MTLD_REAP_MS
#define MTLD_REAP_MS 10000
#endif
#ifndef MTLD_TEST_HOOKS   /* test builds only (-DMTLD_TEST_HOOKS=1): mtld_test_withhold_exit / mtld_test_deliver_exit */
#define MTLD_TEST_HOOKS 0
#endif

/* request kinds, for the timeout policy and the longest-wait line */
enum { RK_CONFIG, RK_OPEN, RK_CLOSE, RK_IMPORT, RK_RELEASE, RK_STATS, RK_SHUTDOWN, RK_N };
static const char *const rk_name[RK_N] = { "config", "slot open", "slot close", "memory import", "memory release",
                                           "stats", "shutdown" };
static const uint16_t rk_type[RK_N] = { MTLD_CONFIG, MTLD_SLOT_OPEN, MTLD_SLOT_CLOSE, MTLD_MEM_IMPORT,
                                        MTLD_MEM_RELEASE, MTLD_STATS, MTLD_SHUTDOWN };
/* request outcomes: RQ_ACK (status in *st), RQ_GONE (no ACK, and on_exit_cb ran: the helper and its mappings are
   gone), RQ_MAPPED (no ACK; killed, but not reaped within MTLD_REAP_MS: it may still map what it was given),
   RQ_LATE (no ACK in time, helper left running: stats only), RQ_FAIL (not sent), RQ_BUSY (no table entry free) */
enum rq_out { RQ_ACK, RQ_GONE, RQ_MAPPED, RQ_LATE, RQ_FAIL, RQ_BUSY };

/* prom24 (P-MTL-KA): requests in flight. The helper answers close, release, stats and shutdown in order on its main
   thread and open and import on its control thread (metald.c), so several may be pending; an ACK is matched by seq,
   generation and request type. Entries [0, MTLD_ASYNC_MAX) are for the *_start calls (the gpu core sends at most that
   many), [MTLD_ASYNC_MAX, MTLD_PEND_MAX) for the synchronous calls, so opens and imports never take a close's room.
   Each entry completes exactly once: an ACK (on_msg), its deadline (the watcher), or its generation's reap
   (exited_now), whichever comes first, under L->lk. */
#define MTLD_PEND_MAX (MTLD_ASYNC_MAX + MTLD_SYNC_MAX)
#define MTLD_ACK_PAYLOAD 256u   /* metald's ack() payload limit */
enum { PE_FREE, PE_PEND, PE_DONE };
struct mtld_pend {
	int state, async, k, fwd;
	int sent;                   /* it reached the helper's socket */
	int held;                   /* never sent: its generation was killed or wedged; its reap (or wedge) decides */
	int now;                    /* async, never sent: the watcher completes it with now_rc */
	int now_rc;
	uint32_t seq, gen, slot;
	uint64_t order;             /* registration order (the forwarded-request clock) */
	uint64_t t_reg, t_clock;    /* registered; deadline clock start (0: behind an earlier forwarded request) */
	uint64_t cookie;            /* async */
	/* sync outcome (PE_DONE) */
	enum rq_out out;
	int32_t status;
	uint32_t plen;
	uint8_t payload[MTLD_ACK_PAYLOAD];
};

/* per generation, the um_helper callback context: which generation an ACK or an exit came from */
struct mtld_genctx {
	struct mtld_launcher *L;
	uint32_t gen;
};

struct mtld_launcher {
	struct mtld_launch_cfg lc;
	struct um_helper *h;            /* replaced only under req */
	int irq_efd, page_fd;
	struct mtld_irq_page *irq;
	int db[64];
	pthread_mutex_t req;            /* deciding a request's generation and sending it (never across a wait) */
	pthread_mutex_t lk;             /* protects the fields below */
	pthread_cond_t cv;
	uint32_t seq;
	uint64_t order;
	struct mtld_pend pe[MTLD_PEND_MAX];
	struct mtld_genctx gx[2];       /* gx[gen & 1] */
	uint32_t acks_unmatched, acks_untyped;
	uint32_t import_undos, import_undo_held;   /* import_undo: partial imports released / left held (wedged) */
	pthread_t wd;                   /* the watcher: deadlines, wedges, at-once completions */
	int has_wd, wd_stop;
	uint32_t killed_gen;            /* killed for a missing ACK, reap not seen yet (0: none) */
	uint64_t killed_at;
	int hello, dead, wstatus;
	struct mtld_hello hello_msg;
	uint64_t ready_ns;              /* spawn to the CONFIG ACK */
	int seed;                       /* 1: a seed went to the helper, -1: $XNU_UM_METAL_SEED refused, 0: none */
	/* P-MTL-RESTART generations: gen = the latest helper's (1 = the first); up = it acknowledged its CONFIG and has
	   not died. A slot belongs to slot_gen[slot]; it is stale unless up && slot_gen == gen. */
	_Atomic uint32_t gen;
	_Atomic int up;
	/* (lk) the number of the newest helper spawned (gen while it is up; gen + 1 or more while one starts). Every
	   spawn takes a new number, so a start that fails after spawning (a death right after its CONFIG ACK) never
	   shares its number with the next one */
	uint32_t spawned_gen;
	uint32_t slot_gen[64];
	/* launch state kept for respawns: the environment (env[] points into envbuf) and the helper config */
	char envbuf[16][64];
	const char *env[16];
	struct um_helper_cfg hc;
	/* respawn / kill-hook thread (lk + cv): stopping = mtld_shutdown runs; died = a death not handled yet */
	pthread_t thr;
	int has_thr, stopping, died, gave_up;
	uint64_t up_ns;                 /* CLOCK_MONOTONIC of the current generation's CONFIG ACK */
	uint64_t kill_after_ns;         /* XNU_UM_METALD_KILL_AFTER_S (test hook), 0 = off */
	uint64_t deaths[MTLD_RESPAWN_MAX];   /* times of the latest deaths (ring) */
	uint32_t ndeaths;
	/* P-MTL-CTMO (lk): reaped_gen = the latest generation whose on_exit_cb ran (nothing of it is mapped any more);
	   wedged_gen = killed for a missing ACK and not reaped within MTLD_REAP_MS (0: none): its slots and imports
	   stay held, no slot opens, no respawn until its on_exit_cb; notified_gen = on_dead ran for it */
	uint32_t reaped_gen, wedged_gen, notified_gen;
	uint64_t ack_max_ns[RK_N];
	uint32_t timeouts[RK_N], kills, kills_reaped, kills_unconfirmed;
#if MTLD_TEST_HOOKS
	int test_withhold, test_withheld, test_wstatus;
	int test_cfg_delay_ms;          /* gen_start waits this long after a CONFIG ACK before marking the helper up */
	uint32_t test_gen;
#endif
};

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* 1: the slot was opened on the helper now up (requests may go to it) */
static int slot_live(struct mtld_launcher *L, uint32_t slot)
{
	return slot < 64 && atomic_load(&L->up) && L->slot_gen[slot] == atomic_load(&L->gen);
}

/* ------------------------------------------------------------------ the request table (L->lk held)
   Lock order: L->req before L->lk. No launcher lock is held while a callback runs (on_irq, on_dead, on_done,
   on_respawn): umgpu_kreq_done takes the gpu device lock, and the gpu core holds that lock only around calls that
   never enter the launcher's locks (mtld_doorbell is lock-free). um_helper_send runs under L->req alone, never under
   L->lk; um_helper_kill (a pidfd signal, never blocks) may run under L->lk. */
static int fwd_kind(int k) { return k == RK_CLOSE || k == RK_RELEASE || k == RK_STATS || k == RK_SHUTDOWN; }
static int kill_kind(int k) { return k == RK_OPEN || k == RK_CLOSE || k == RK_IMPORT || k == RK_RELEASE; }
static void cv_wait_ns(struct mtld_launcher *L, uint64_t ns);

/* a free entry of the async or of the sync part, or -1 */
static int pe_alloc(struct mtld_launcher *L, int async)
{
	const int lo = async ? 0 : MTLD_ASYNC_MAX, hi = async ? MTLD_ASYNC_MAX : MTLD_PEND_MAX;
	for (int i = lo; i < hi; i++)
		if (L->pe[i].state == PE_FREE)
			return i;
	return -1;
}

/* never 0, never the seq of an entry still in the table */
static uint32_t next_seq(struct mtld_launcher *L)
{
	for (;;) {
		const uint32_t s = ++L->seq;
		int busy = !s;
		for (int i = 0; i < MTLD_PEND_MAX && !busy; i++)
			busy = L->pe[i].state != PE_FREE && L->pe[i].seq == s;
		if (!busy)
			return s;
	}
}

/* The helper answers the forwarded kinds in order (metald's main thread), so one waits for those sent before it:
   its ACK deadline counts from the moment the one ahead of it was answered (or from its send, with none ahead). */
static int fwd_ahead(struct mtld_launcher *L, uint32_t g, uint64_t order)
{
	for (int i = 0; i < MTLD_PEND_MAX; i++) {
		const struct mtld_pend *e = &L->pe[i];
		if (e->state == PE_PEND && e->fwd && e->gen == g && e->order < order)
			return 1;
	}
	return 0;
}

static void fwd_next(struct mtld_launcher *L, uint32_t g, uint64_t now)
{
	struct mtld_pend *best = NULL;
	for (int i = 0; i < MTLD_PEND_MAX; i++) {
		struct mtld_pend *e = &L->pe[i];
		if (e->state == PE_PEND && e->fwd && e->gen == g && (!best || e->order < best->order))
			best = e;
	}
	if (best && !best->t_clock)
		best->t_clock = now;
}

/* async completions collected under L->lk, delivered after it is dropped */
struct done_list {
	int n;
	struct { uint64_t cookie; int rc; } d[MTLD_PEND_MAX];
};

/* Complete entry i once (L->lk held): sync -> PE_DONE for its waiter (which frees it); async -> freed now, its done
   on dl. An async close answers 0 on any ACK (the helper maps nothing of the slot after it), a release its status.
   No ACK: RQ_GONE (its generation was reaped: nothing of it is mapped any more) 0, as on the sync paths, so the
   kernel frees the slot and the pages at once; RQ_MAPPED (or any other outcome) -EIO: the helper may still map
   them, so the kernel keeps them (async entries are answered only at the reap today, so this is a backstop). An
   at-once completion (never sent: the slot's generation was reaped already) answers now_rc. */
static void pe_complete(struct mtld_launcher *L, int i, enum rq_out o, int32_t status, const void *pl, uint32_t plen,
                        struct done_list *dl, uint64_t now)
{
	struct mtld_pend *e = &L->pe[i];
	const uint32_t g = e->gen;
	const int fwd = e->fwd;
	if (o == RQ_ACK && now - e->t_reg > L->ack_max_ns[e->k])
		L->ack_max_ns[e->k] = now - e->t_reg;
	if (e->async) {
		const int rc = e->now ? e->now_rc : o == RQ_ACK ? (e->k == RK_CLOSE ? 0 : status) : o == RQ_GONE ? 0 : -EIO;
		dl->d[dl->n].cookie = e->cookie;
		dl->d[dl->n].rc = rc;
		dl->n++;
		memset(e, 0, sizeof(*e));
	} else {
		e->state = PE_DONE;
		e->out = o;
		e->status = status;
		e->plen = plen > MTLD_ACK_PAYLOAD ? MTLD_ACK_PAYLOAD : plen;
		if (e->plen)
			memcpy(e->payload, pl, e->plen);
	}
	if (fwd)
		fwd_next(L, g, now);
	pthread_cond_broadcast(&L->cv);
}

static void deliver(struct mtld_launcher *L, struct done_list *dl)
{
	for (int i = 0; i < dl->n; i++)
		L->lc.on_done(L->lc.ctx, dl->d[i].cookie, dl->d[i].rc);
	dl->n = 0;
}

/* ------------------------------------------------------------------ supervisor-thread callbacks */
static void on_msg(void *ctx, const void *buf, size_t len, const int *fds, int nfds)
{
	(void)fds; (void)nfds;          /* the helper never sends fds; the runtime closes any after return */
	const struct mtld_genctx *x = ctx;
	struct mtld_launcher *L = x->L;
	struct mtld_hdr h;
	if (len < sizeof(h) || len > MTLD_MAX_MSG)
		return;
	memcpy(&h, buf, sizeof(h));
	struct done_list dl = { 0 };
	pthread_mutex_lock(&L->lk);
	if (h.type == MTLD_HELLO && len == sizeof(struct mtld_hello)) {
		memcpy(&L->hello_msg, buf, len);
		L->hello = 1;
	} else if (h.type == MTLD_ACK) {
		/* v4: an ACK names its request by seq, by the helper it came from and (in nfds) by the request's type */
		int i;
		for (i = 0; i < MTLD_PEND_MAX; i++) {
			const struct mtld_pend *e = &L->pe[i];
			if (e->state == PE_PEND && !e->held && !e->now && e->seq == h.seq && e->gen == x->gen &&
			    rk_type[e->k] == h.nfds)
				break;
		}
		if (i < MTLD_PEND_MAX) {
			pe_complete(L, i, RQ_ACK, h.status, (const uint8_t *)buf + sizeof(h), (uint32_t)(len - sizeof(h)), &dl,
			            mono_ns());
		} else if (L->acks_unmatched++ < 8) {   /* unknown, repeated, late (given up) or another generation's */
			fprintf(stderr, "xnu-um: metald generation %u: ACK seq %u (type %u, status %d) matches no request in "
				"flight: ignored (%u such)\n", x->gen, h.seq, h.nfds, h.status, L->acks_unmatched);
		}
	}
	pthread_cond_broadcast(&L->cv);
	pthread_mutex_unlock(&L->lk);
	deliver(L, &dl);
}

static void on_event(void *ctx, uint64_t count)
{
	(void)count;
	struct mtld_launcher *L = ((const struct mtld_genctx *)ctx)->L;
	uint64_t bits = __atomic_exchange_n(&L->irq->pending, 0, __ATOMIC_SEQ_CST);
	if (bits && L->lc.on_irq)
		L->lc.on_irq(L->lc.ctx, bits);
}

/* generation xg was reaped (its supervisor's waitid returned): nothing of it is mapped any more. Every request
   pending on it completes now: sync RQ_GONE, async 0 (P-MTL-CTMO: answered only after the confirmed reap). Only the
   newest helper's exit (xg == spawned_gen: up, or still starting) changes up, dead and died; a late exit of an
   older generation only answers what was pending on it. */
static void exited_now(struct mtld_launcher *L, int wstatus, uint32_t xg)
{
	struct done_list dl = { 0 };
	pthread_mutex_lock(&L->lk);
	const int newest = xg == L->spawned_gen;
	const int was_up = newest && xg == atomic_load(&L->gen) ? atomic_exchange(&L->up, 0) : 0;
	if (newest) {
		L->dead = 1;
		L->wstatus = wstatus;
	}
	if (xg > L->reaped_gen)
		L->reaped_gen = xg;   /* P-MTL-CTMO: closes and releases of its slots may answer 0 from now on */
	if (L->killed_gen == xg) {
		if (L->wedged_gen != xg)
			L->kills_reaped++;
		L->killed_gen = 0;
	}
	if (L->wedged_gen == xg) {
		L->wedged_gen = 0;
		fprintf(stderr, "xnu-um: metald generation %u reaped after all; its held slots close normally now\n", xg);
	}
	const uint64_t now = mono_ns();
	for (int i = 0; i < MTLD_PEND_MAX; i++)
		if (L->pe[i].state == PE_PEND && L->pe[i].gen == xg)
			pe_complete(L, i, RQ_GONE, 0, NULL, 0, &dl, now);
	if (was_up && !L->stopping)
		L->died = 1;   /* P-MTL-RESTART: the respawn thread takes it from here (a failed respawn is its own) */
	const int notify = was_up && L->notified_gen != xg;   /* a wedged generation was notified when it wedged */
	if (notify)
		L->notified_gen = xg;
	pthread_cond_broadcast(&L->cv);
	pthread_mutex_unlock(&L->lk);
	deliver(L, &dl);
	if (notify && L->lc.on_dead)
		L->lc.on_dead(L->lc.ctx, wstatus);
}

static void on_exit_cb(void *ctx, int wstatus)
{
	const struct mtld_genctx *x = ctx;
	struct mtld_launcher *L = x->L;
#if MTLD_TEST_HOOKS
	pthread_mutex_lock(&L->lk);
	const int hold = L->test_withhold;
	if (hold) {   /* the backstop test: as if the reap never came, until mtld_test_deliver_exit */
		L->test_withheld = 1;
		L->test_wstatus = wstatus;
		L->test_gen = x->gen;
	}
	pthread_mutex_unlock(&L->lk);
	if (hold)
		return;
#endif
	exited_now(L, wstatus, x->gen);
}

#if MTLD_TEST_HOOKS
void mtld_test_withhold_exit(struct mtld_launcher *L, int on);
int mtld_test_deliver_exit(struct mtld_launcher *L);
void mtld_test_config_delay(struct mtld_launcher *L, int ms);
void mtld_test_config_delay(struct mtld_launcher *L, int ms)
{
	__atomic_store_n(&L->test_cfg_delay_ms, ms, __ATOMIC_SEQ_CST);
}
void mtld_test_withhold_exit(struct mtld_launcher *L, int on)
{
	pthread_mutex_lock(&L->lk);
	L->test_withhold = on;
	pthread_mutex_unlock(&L->lk);
}
/* P-MTL-KA tests: ACKs that matched nothing, kills, entries in use */
void mtld_test_counts(struct mtld_launcher *L, uint32_t *unmatched, uint32_t *kills, uint32_t *inuse);
void mtld_test_counts(struct mtld_launcher *L, uint32_t *unmatched, uint32_t *kills, uint32_t *inuse)
{
	pthread_mutex_lock(&L->lk);
	*unmatched = L->acks_unmatched;
	*kills = L->kills;
	*inuse = 0;
	for (int i = 0; i < MTLD_PEND_MAX; i++)
		*inuse += L->pe[i].state != PE_FREE;
	pthread_mutex_unlock(&L->lk);
}
/* P-MTL-KA tests: partial imports released before their error / left held */
void mtld_test_undos(struct mtld_launcher *L, uint32_t *undos, uint32_t *held);
void mtld_test_undos(struct mtld_launcher *L, uint32_t *undos, uint32_t *held)
{
	pthread_mutex_lock(&L->lk);
	*undos = L->import_undos;
	*held = L->import_undo_held;
	pthread_mutex_unlock(&L->lk);
}
/* 1: a withheld on_exit_cb ran now */
int mtld_test_deliver_exit(struct mtld_launcher *L)
{
	pthread_mutex_lock(&L->lk);
	const int w = L->test_withheld, ws = L->test_wstatus;
	const uint32_t xg = L->test_gen;
	L->test_withheld = L->test_withhold = 0;
	pthread_mutex_unlock(&L->lk);
	if (w)
		exited_now(L, ws, xg);
	return w;
}
#endif

/* ------------------------------------------------------------------ requests */
static int wait_cond(struct mtld_launcher *L, int (*done)(struct mtld_launcher *, uint32_t), uint32_t arg, int ms)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ms / 1000;
	ts.tv_nsec += (long)(ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	int rc = 0;
	while (!done(L, arg) && !L->dead && rc == 0)
		rc = pthread_cond_timedwait(&L->cv, &L->lk, &ts);
	return done(L, arg) ? 0 : -EIO;
}

static int helloed(struct mtld_launcher *L, uint32_t x) { (void)x; return L->hello; }
static int exited(struct mtld_launcher *L, uint32_t x) { (void)x; return L->dead; }

/* one packet; the runtime's send never blocks (-EAGAIN when the socket is full): retried for at most ~100 ms, and a
   packet with fds goes whole or not at all (SOCK_SEQPACKET) */
static int send_bounded(struct um_helper *hp, const void *msg, size_t len, const int *fds, int nfds)
{
	if (!hp)
		return -EIO;
	for (int tries = 0;; tries++) {
		int rc = um_helper_send(hp, msg, len, fds, nfds);
		if (rc != -EAGAIN || tries > 1000)
			return rc;
		usleep(100);
	}
}

/* Register one request of kind k and send it. P-MTL-CTMO decisions are made under L->req and L->lk, so a death,
   wedge or respawn between the caller's look and the send cannot hand it to the wrong generation:
   - slot >= 0, the slot's generation was reaped (or it was never opened): RQ_GONE, nothing sent (async: an entry the
     watcher completes with 0);
   - its generation is wedged: sync RQ_MAPPED at once; async held (answered -EIO at its reap);
   - its generation was killed and its reap is not seen yet: close and release held (the reap or the wedge decides),
     import RQ_MAPPED (not sent: -EIO), open RQ_FAIL -ENODEV;
   - else it goes to the helper.
   slot -1: config, stats, shutdown. Returns the entry, or -1 with *o (RQ_GONE, RQ_MAPPED, RQ_FAIL + *st, RQ_BUSY).
   L->req is held only while deciding and sending, never while waiting for an ACK. */
static int rq_send(struct mtld_launcher *L, int k, int slot, void *msg, size_t len, const int *fds, int nfds,
                   int async, uint64_t cookie, enum rq_out *o, int *st)
{
	struct mtld_hdr *h = msg;
	*o = RQ_ACK;
	*st = 0;
	pthread_mutex_lock(&L->req);
	pthread_mutex_lock(&L->lk);
	const uint32_t cur = atomic_load(&L->gen);
	const int up = atomic_load(&L->up);
	uint32_t g = cur;
	int held = 0, now = 0;
	enum rq_out pre = RQ_ACK;
	if (k == RK_CONFIG) {
		g = L->spawned_gen;   /* gen_start: the generation being started */
		if (L->dead)
			pre = RQ_FAIL;
	} else if (k == RK_OPEN) {
		if (!up || L->dead || L->wedged_gen || L->killed_gen) {
			pre = RQ_FAIL;
			*st = -ENODEV;   /* P-MTL-RESTART: no helper now (respawn window, given up, or killed): the guest retries */
		}
	} else if (slot >= 0) {
		g = L->slot_gen[slot];
		if (!g || g <= L->reaped_gen) {
			pre = RQ_GONE;
		} else if (L->wedged_gen == g || L->killed_gen == g || g != cur || !up) {
			/* the last two cannot happen (a newer generation starts only after the reap): treated as held */
			if (k == RK_IMPORT || (L->wedged_gen == g && !async))
				pre = RQ_MAPPED;
			else
				held = 1;
		}
	} else if (L->dead) {
		pre = RQ_GONE;
	} else if (L->wedged_gen || L->killed_gen) {
		pre = RQ_FAIL;
	}
	if (async && pre == RQ_GONE) {
		pre = RQ_ACK;
		now = 1;
	}
	int i = -1;
	if (pre == RQ_ACK && (i = pe_alloc(L, async)) < 0)
		pre = RQ_BUSY;
	if (pre != RQ_ACK) {
		pthread_mutex_unlock(&L->lk);
		pthread_mutex_unlock(&L->req);
		*o = pre;
		return -1;
	}
	struct mtld_pend *e = &L->pe[i];
	memset(e, 0, sizeof(*e));
	e->state = PE_PEND;
	e->async = async;
	e->k = k;
	e->held = held;
	e->now = now;
	e->fwd = fwd_kind(k) && !held && !now;
	e->gen = g;
	e->slot = (uint32_t)slot;
	e->cookie = cookie;
	e->seq = next_seq(L);
	e->order = ++L->order;
	e->t_reg = mono_ns();
	e->t_clock = e->fwd && fwd_ahead(L, g, e->order) ? 0 : e->t_reg;
	const uint32_t seq = e->seq;
	if (held || now) {
		pthread_cond_broadcast(&L->cv);   /* the watcher completes an at-once entry */
		pthread_mutex_unlock(&L->lk);
		pthread_mutex_unlock(&L->req);
		return i;
	}
	h->seq = seq;
	h->nfds = (uint16_t)nfds;
	h->size = (uint32_t)len;
	struct um_helper *hp = L->h;   /* replaced only under L->req */
	pthread_mutex_unlock(&L->lk);
	const int rc = send_bounded(hp, msg, len, fds, nfds);
	pthread_mutex_lock(&L->lk);
	if (e->state != PE_FREE && e->seq == seq) {   /* an ACK may have completed it already (async: freed) */
		if (!rc) {
			e->sent = 1;
		} else if (e->state == PE_PEND) {
			if (k == RK_CLOSE || k == RK_RELEASE) {
				/* never lost: the helper is not reading its socket; its deadline is now (kill, then the reap answers) */
				e->t_clock = e->t_reg - (uint64_t)MTLD_ACK_TIMEOUT_MS * 1000000ull;
				e->sent = 1;
			} else {
				struct done_list dl = { 0 };
				pe_complete(L, i, RQ_FAIL, 0, NULL, 0, &dl, mono_ns());   /* sync only: nothing on dl */
			}
		}
	}
	pthread_cond_broadcast(&L->cv);
	pthread_mutex_unlock(&L->lk);
	pthread_mutex_unlock(&L->req);
	return i;
}

/* Wait for sync entry i and free it. Open, close, import and release: the watcher decides a missing ACK (kill, then
   RQ_GONE at the reap or RQ_MAPPED at the wedge). Config, stats and shutdown time out here: stats RQ_LATE (the
   helper is left running, counted), config and shutdown RQ_FAIL (their callers stop the helper); a late ACK then
   matches nothing. *sent: it reached the helper. *gen: the generation it went to. */
static enum rq_out rq_wait(struct mtld_launcher *L, int i, int *st, void *out, size_t cap, int *sent, uint32_t *gen)
{
	const uint64_t T = (uint64_t)MTLD_ACK_TIMEOUT_MS * 1000000ull;
	pthread_mutex_lock(&L->lk);
	struct mtld_pend *e = &L->pe[i];
	enum rq_out o;
	for (;;) {
		if (e->state == PE_DONE) {
			o = e->out;
			*st = e->status;
			if (out && cap) {
				memset(out, 0, cap);
				memcpy(out, e->payload, e->plen < cap ? e->plen : cap);
			}
			break;
		}
		const uint64_t now = mono_ns();
		uint64_t wait = 100000000ull;
		if (!kill_kind(e->k) && e->t_clock) {
			if (now >= e->t_clock + T) {
				o = e->k == RK_STATS ? RQ_LATE : RQ_FAIL;
				L->timeouts[e->k]++;
				fprintf(stderr, "xnu-um: metald generation %u did not acknowledge a %s (seq %u) in %d ms (%u such)\n",
					e->gen, rk_name[e->k], e->seq, MTLD_ACK_TIMEOUT_MS, L->timeouts[e->k]);
				break;
			}
			if (e->t_clock + T - now < wait)
				wait = e->t_clock + T - now;
		}
		cv_wait_ns(L, wait);
	}
	if (sent)
		*sent = e->sent;
	if (gen)
		*gen = e->gen;
	const uint32_t g = e->gen;
	const int fwd = e->fwd && e->state == PE_PEND;   /* given up while pending: the next one's turn starts */
	memset(e, 0, sizeof(*e));
	if (fwd)
		fwd_next(L, g, mono_ns());
	pthread_cond_broadcast(&L->cv);
	pthread_mutex_unlock(&L->lk);
	return o;
}

static enum rq_out rq_sync(struct mtld_launcher *L, int k, int slot, void *msg, size_t len, const int *fds, int nfds,
                           void *out, size_t cap, int *st, int *sent, uint32_t *gen)
{
	enum rq_out o;
	if (sent)
		*sent = 0;
	const int i = rq_send(L, k, slot, msg, len, fds, nfds, 0, 0, &o, st);
	return i < 0 ? o : rq_wait(L, i, st, out, cap, sent, gen);
}

/* config and shutdown: the ACK status, or -EIO */
static int request_sync(struct mtld_launcher *L, int k, void *msg, size_t len, const int *fds, int nfds, void *out,
                        size_t cap)
{
	int st;
	return rq_sync(L, k, -1, msg, len, fds, nfds, out, cap, &st, NULL, NULL) == RQ_ACK ? st : -EIO;
}

/* The pipeline disk cache: $XNU_UM_METAL_CACHE, a directory private to this VM (created 0700 if absent; the broker
   refuses one another user or group can reach). Unset: no disk cache. One per VM, never shared: see metald_proto.h. */
static void default_cache_dir(char *out, size_t cap)
{
	const char *env = getenv("XNU_UM_METAL_CACHE");
	out[0] = 0;
	if (!env || !*env || env[0] != '/' || strlen(env) >= cap)
		return;
	if (mkdir(env, 0700) && errno != EEXIST)
		return;
	snprintf(out, cap, "%s", env);
}

/* h10: the translation seed, $XNU_UM_METAL_SEED: h11: a directory of seed packs, seed-<translator identity>.m2vpack,
   each one immutable file of translator outputs the host operator built from one VM's private cache (make seed).
   Opened here O_RDONLY and passed to the helper as a fourth CONFIG fd (as in h10); the broker opens only its own
   translator's pack in it, reads it after its private cache misses and never writes it. Refused unless it is a
   directory nobody can write (mode a-w) owned by this uid or root: frozen, so not a channel between VMs. -1: none
   (*state -1: set but refused, an absolute path required). */
static int open_seed(int *state)
{
	const char *env = getenv("XNU_UM_METAL_SEED");
	*state = 0;
	if (!env || !*env)
		return -1;
	*state = -1;
	if (env[0] != '/')
		return -1;
	int fd = open(env, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	struct stat st;
	if (fd >= 0 && (fstat(fd, &st) || (st.st_mode & 0222) || (st.st_uid != getuid() && st.st_uid != 0))) {
		close(fd);
		fd = -1;
	}
	if (fd >= 0)
		*state = 1;
	return fd;
}

/* The shader translator directory: $XNU_UM_M2V_DIR, else "m2v" next to the helper executable (the helper's path, else
   $XNU_UM_METALD_PATH, else next to this executable, as the runtime resolves the helper). It holds the GPL
   metal2vulkan executable, which is only ever executed, never linked (DESIGN.md section 10). */
static void default_xlat_dir(const char *helper_path, char *out, size_t cap)
{
	const char *env = getenv("XNU_UM_M2V_DIR");
	out[0] = 0;
	if (env && *env) {
		if (strlen(env) < cap)
			snprintf(out, cap, "%s", env);
		return;
	}
	char base[4096];
	const char *hp = helper_path ? helper_path : getenv("XNU_UM_METALD_PATH");
	if (hp && *hp) {
		snprintf(base, sizeof(base), "%s", hp);
	} else {
		ssize_t n = readlink("/proc/self/exe", base, sizeof(base) - 1);
		if (n <= 0)
			return;
		base[n] = 0;
	}
	char *slash = strrchr(base, '/');
	if (!slash)
		return;
	*slash = 0;
	size_t n = strlen(base);
	if (n + 5 < cap) {
		memcpy(out, base, n);
		memcpy(out + n, "/m2v", 5);
	}
}

/* P-G8: the only memory the helper may get is the GPU window memfd ("xnu-um-gpu"), never the guest RAM memfd.
   The name is the runtime's (memfd_create("xnu-um-gpu")); checked through /proc/self/fd, with the size. */
static int gpu_memfd_ok(int fd, uint64_t size)
{
	char p[64], t[128];
	snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
	ssize_t n = readlink(p, t, sizeof(t) - 1);
	if (n <= 0)
		return 0;
	t[n] = 0;
	static const char want[] = "/memfd:xnu-um-gpu";
	struct stat st;
	return strncmp(t, want, sizeof(want) - 1) == 0 && (t[sizeof(want) - 1] == 0 || t[sizeof(want) - 1] == ' ') &&
	       fstat(fd, &st) == 0 && (uint64_t)st.st_size >= size;
}

/* stop L->h (if any) and clear it, under L->req (requests read L->h there) */
static void helper_drop(struct mtld_launcher *L)
{
	pthread_mutex_lock(&L->req);
	if (L->h)
		um_helper_stop(L->h);   /* on_exit_cb (exited_now) has run when it returns */
	L->h = NULL;
	pthread_mutex_unlock(&L->req);
}

/* One generation: spawn the helper (L->hc), wait for its HELLO, send CONFIG. No helper of L is alive (L->h stopped
   or never set); the caller holds no launcher lock (the waits here are not under L->req, so an async close of an old
   slot is never held up by a respawn). 0: the new generation is up; else L->h is NULL again. */
static int gen_start(struct mtld_launcher *L, struct mtld_ready *ready, const char **why)
{
	const struct mtld_launch_cfg *lc = &L->lc;
	pthread_mutex_lock(&L->lk);
	L->hello = 0;
	L->dead = 0;
	L->wstatus = 0;
	const uint32_t ng = ++L->spawned_gen;   /* a new number per spawn, even after a failed start */
	L->gx[ng & 1] = (struct mtld_genctx){ .L = L, .gen = ng };   /* spawn ng - 2's supervisor was joined long ago */
	L->hc.ctx = &L->gx[ng & 1];
	pthread_mutex_unlock(&L->lk);
	__atomic_store_n(&L->irq->pending, 0, __ATOMIC_SEQ_CST);   /* no stale irq bits from a dead generation */
	const uint64_t t0 = mono_ns();
	struct um_helper *nh = NULL;
	int rc = um_helper_spawn(&L->hc, &nh, why);
	if (rc)
		return rc;
	pthread_mutex_lock(&L->req);
	L->h = nh;
	pthread_mutex_unlock(&L->req);
	*why = "no HELLO from the helper";
	pthread_mutex_lock(&L->lk);
	rc = wait_cond(L, helloed, 0, 10000);
	pthread_mutex_unlock(&L->lk);
	if (rc || L->hello_msg.version != MTLD_VERSION)
		goto fail_helper;
	struct mtld_config c = lc->cfg;
	c.h.type = MTLD_CONFIG;
	if (!c.xlat_dir[0])
		default_xlat_dir(lc->helper_path, c.xlat_dir, sizeof(c.xlat_dir));
	if (!c.cache_dir[0])
		default_cache_dir(c.cache_dir, sizeof(c.cache_dir));
	int seed = open_seed(&L->seed);
	int fds[4] = { lc->mem_fd, L->irq_efd, L->page_fd, seed };
	if (seed >= 0)
		c.flags |= MTLD_CFG_SEED;
	else
		c.flags &= ~MTLD_CFG_SEED;
	struct mtld_ready r;
	*why = "CONFIG refused (engine init or sandbox lock failed; see the helper's log line)";
	rc = request_sync(L, RK_CONFIG, &c, sizeof(c), fds, seed >= 0 ? 4 : 3, &r, sizeof(r));
	if (seed >= 0)
		close(seed);
	if (rc)
		goto fail_helper;
#if MTLD_TEST_HOOKS
	const int dly = __atomic_load_n(&L->test_cfg_delay_ms, __ATOMIC_SEQ_CST);
	if (dly > 0)
		usleep((useconds_t)dly * 1000u);   /* the test: a death right after the CONFIG ACK lands before the check */
#endif
	pthread_mutex_lock(&L->lk);
	if (L->dead) {   /* died between its ACK and here: on_exit_cb saw it not up, so this start failed */
		pthread_mutex_unlock(&L->lk);
		*why = "the helper exited right after its CONFIG ACK";
		goto fail_helper;
	}
	L->ready_ns = mono_ns() - t0;
	L->up_ns = mono_ns();
	atomic_store(&L->gen, ng);
	atomic_store(&L->up, 1);
	pthread_cond_broadcast(&L->cv);
	pthread_mutex_unlock(&L->lk);
	if (ready)
		*ready = r;
	return 0;
fail_helper:
	helper_drop(L);
	return -EIO;
}

/* wait on L->cv (L->lk held) for at most ns */
static void cv_wait_ns(struct mtld_launcher *L, uint64_t ns)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	const uint64_t t = (uint64_t)ts.tv_nsec + ns % 1000000000ull;
	ts.tv_sec += (time_t)(ns / 1000000000ull + t / 1000000000ull);
	ts.tv_nsec = (long)(t % 1000000000ull);
	pthread_cond_timedwait(&L->cv, &L->lk, &ts);
}

/* P-MTL-CTMO + P-MTL-KA watcher thread (always runs): at-once async completions; an open, close, import or release
   of the current generation with no ACK MTLD_ACK_TIMEOUT_MS after its clock started gets the helper killed (once
   per generation, through its pidfd), and everything pending on it is answered at its reap (exited_now). Not reaped
   within MTLD_REAP_MS: wedged; its sync requests return RQ_MAPPED (the kernel keeps their pages), its async ones
   stay unanswered until the reap, on_dead tells the slots at once, and nothing opens and nothing respawns until the
   reap. On wd_stop (mtld_shutdown, after the last helper is stopped) whatever is left completes (async -EIO). */
static void *wd_main(void *a)
{
	struct mtld_launcher *L = a;
	const uint64_t T = (uint64_t)MTLD_ACK_TIMEOUT_MS * 1000000ull, R = (uint64_t)MTLD_REAP_MS * 1000000ull;
	pthread_mutex_lock(&L->lk);
	for (;;) {
		struct done_list dl = { 0 };
		const uint64_t now = mono_ns();
		uint64_t next = now + 1000000000ull;
		const uint32_t g = atomic_load(&L->gen);
		const int stop = L->wd_stop;
		int kk = -1;
		uint32_t kseq = 0;
		for (int i = 0; i < MTLD_PEND_MAX; i++) {
			struct mtld_pend *e = &L->pe[i];
			if (e->state != PE_PEND)
				continue;
			if (e->now || stop) {
				pe_complete(L, i, RQ_GONE, 0, NULL, 0, &dl, now);
				continue;
			}
			if (!kill_kind(e->k) || e->held || !e->t_clock)
				continue;
			const uint64_t at = e->t_clock + T;
			if (now < at) {
				if (at < next)
					next = at;
			} else if (kk < 0 && e->gen == g && atomic_load(&L->up) && L->killed_gen != g && L->wedged_gen != g) {
				kk = e->k;
				kseq = e->seq;
			}
		}
		if (kk >= 0) {
			/* up under L->lk: exited_now has not run, so L->h is still this generation's helper (it is replaced only
			   after the reap) */
			L->timeouts[kk]++;
			L->kills++;
			L->killed_gen = g;
			L->killed_at = now;
			const pid_t pid = um_helper_pid(L->h);
			const int kr = um_helper_kill(L->h);
			fprintf(stderr, "xnu-um: metald generation %u (pid %d) did not acknowledge a %s (seq %u) in %d ms: killed "
				"(%d); its requests are answered after its exit (waiting up to %d ms for it)\n", g, (int)pid,
				rk_name[kk], kseq, MTLD_ACK_TIMEOUT_MS, kr, MTLD_REAP_MS);
		}
		int notify = 0;
		const uint32_t kg = L->killed_gen;
		if (kg && L->wedged_gen != kg && !stop) {
			if (now >= L->killed_at + R) {
				L->wedged_gen = kg;
				L->kills_unconfirmed++;
				notify = L->notified_gen != kg;
				L->notified_gen = kg;
				fprintf(stderr, "xnu-um: metald generation %u not reaped %d ms after the kill: it may still map guest "
					"pages; its slots and imports stay held (the kernel keeps their pages), no slot opens and no "
					"respawn until it is reaped (%u such so far)\n", kg, MTLD_REAP_MS, L->kills_unconfirmed);
				for (int i = 0; i < MTLD_PEND_MAX; i++)
					if (L->pe[i].state == PE_PEND && !L->pe[i].async && L->pe[i].gen == kg)
						pe_complete(L, i, RQ_MAPPED, 0, NULL, 0, &dl, now);
			} else if (L->killed_at + R < next) {
				next = L->killed_at + R;
			}
		}
		pthread_mutex_unlock(&L->lk);
		deliver(L, &dl);
		if (notify && L->lc.on_dead)
			L->lc.on_dead(L->lc.ctx, -1);   /* fail its open slots now (EIO); not again at the reap */
		pthread_mutex_lock(&L->lk);
		if (stop)
			break;
		int any_now = 0;
		for (int i = 0; i < MTLD_PEND_MAX && !any_now; i++)
			any_now = L->pe[i].state == PE_PEND && L->pe[i].now;
		const uint64_t n2 = mono_ns();
		if (!any_now && !L->wd_stop && next > n2)
			cv_wait_ns(L, next - n2);
	}
	pthread_mutex_unlock(&L->lk);
	return NULL;
}

/* record a death (or a failed respawn); 1 = MTLD_RESPAWN_MAX of them fell within MTLD_RESPAWN_WINDOW_S: give up */
static int note_death(struct mtld_launcher *L, uint64_t now)
{
	L->deaths[L->ndeaths++ % MTLD_RESPAWN_MAX] = now;
	return L->ndeaths >= MTLD_RESPAWN_MAX &&
	       now - L->deaths[L->ndeaths % MTLD_RESPAWN_MAX] < (uint64_t)MTLD_RESPAWN_WINDOW_S * 1000000000ull;
}

/* P-MTL-RESTART respawn thread (lc.respawn) and the kill test hook (XNU_UM_METALD_KILL_AFTER_S). Never a vCPU and
   never the helper's supervisor thread (um_helper_stop joins that one). */
static void *respawn_main(void *a)
{
	struct mtld_launcher *L = a;
	const uint64_t s1 = 1000000000ull, smax = 30ull * s1, win = (uint64_t)MTLD_RESPAWN_WINDOW_S * s1;
	uint64_t backoff = s1;
	uint32_t killed = 0;   /* the generation the hook killed */
	pthread_mutex_lock(&L->lk);
	while (!L->stopping) {
		if (L->died) {
			L->died = 0;
			const uint64_t now = mono_ns();
			const uint32_t g = atomic_load(&L->gen);
			if (now - L->up_ns >= win)
				backoff = s1;   /* it lived long: a fresh failure, not a crash loop */
			int give = note_death(L, now);
			if (!L->lc.respawn) {
				fprintf(stderr, "xnu-um: metald generation %u exited (status %#x); respawn is off\n", g, L->wstatus);
				continue;
			}
			while (!L->stopping) {
				if (give) {
					L->gave_up = 1;
					fprintf(stderr, "xnu-um: metald: %d deaths within %d s: not respawned again; no Metal for the "
						"rest of this boot\n", MTLD_RESPAWN_MAX, MTLD_RESPAWN_WINDOW_S);
					break;
				}
				fprintf(stderr, "xnu-um: metald generation %u exited (status %#x); respawning in %llu s\n", g,
					L->wstatus, (unsigned long long)(backoff / s1));
				const uint64_t until = mono_ns() + backoff;
				while (!L->stopping && mono_ns() < until)
					cv_wait_ns(L, until - mono_ns());
				if (L->stopping)
					break;
				backoff = backoff * 2 > smax ? smax : backoff * 2;
				pthread_mutex_unlock(&L->lk);
				helper_drop(L);   /* the dead one: its supervisor is done (on_exit ran) */
				const char *why = NULL;
				struct mtld_ready r;
				int rc = gen_start(L, &r, &why);
				if (!rc) {
					const uint32_t ng = atomic_load(&L->gen);
					fprintf(stderr, "xnu-um: metald generation %u ready in %.1f ms (respawn %u)\n", ng,
						(double)L->ready_ns / 1e6, ng - 1);
					if (L->lc.on_respawn)
						L->lc.on_respawn(L->lc.ctx, ng);
					pthread_mutex_lock(&L->lk);
					break;
				}
				fprintf(stderr, "xnu-um: metald respawn failed: %s (%d)\n", why ? why : "?", rc);
				pthread_mutex_lock(&L->lk);
				give = note_death(L, mono_ns());
			}
			continue;
		}
		const uint32_t g = atomic_load(&L->gen);
		if (L->kill_after_ns && atomic_load(&L->up) && killed != g) {
			const uint64_t at = L->up_ns + L->kill_after_ns, now = mono_ns();
			if (now >= at) {
				killed = g;
				const pid_t pid = L->h ? um_helper_pid(L->h) : 0;
				fprintf(stderr, "xnu-um: metald: test hook: killing generation %u (pid %d) after %llu s\n", g,
					(int)pid, (unsigned long long)(L->kill_after_ns / s1));
				if (pid > 0)
					kill(pid, SIGKILL);
				continue;
			}
			cv_wait_ns(L, at - now);
			continue;
		}
		pthread_cond_wait(&L->cv, &L->lk);
	}
	pthread_mutex_unlock(&L->lk);
	return NULL;
}

int mtld_spawn(const struct mtld_launch_cfg *lc, struct mtld_launcher **out, struct mtld_ready *ready,
               const char **why)
{
	*out = NULL;
	if (lc->mem_fd < 0 || !lc->cfg.mem_size || !gpu_memfd_ok(lc->mem_fd, lc->cfg.mem_size)) {
		*why = "the memory fd is not the GPU window memfd (xnu-um-gpu) of at least mem_size bytes";
		return -EINVAL;
	}
	*why = "out of memory";
	struct mtld_launcher *L = calloc(1, sizeof(*L));
	if (!L)
		return -ENOMEM;
	L->lc = *lc;
	pthread_mutex_init(&L->req, NULL);
	pthread_mutex_init(&L->lk, NULL);
	pthread_cond_init(&L->cv, NULL);
	for (int i = 0; i < 64; i++)
		L->db[i] = -1;
	*why = "irq eventfd/page";
	L->irq_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	L->page_fd = memfd_create("xnu-um-metald-irq", MFD_CLOEXEC);
	if (L->irq_efd < 0 || L->page_fd < 0 || ftruncate(L->page_fd, 4096) ||
	    (L->irq = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, L->page_fd, 0)) == MAP_FAILED)
		goto fail;
	uint32_t threads = lc->cfg.threads ? lc->cfg.threads : 1;
	char e_threads[32];
	snprintf(e_threads, sizeof(e_threads), "LP_NUM_THREADS=%u", threads);
	/* LP_NUM_THREADS + up to 11 forwards below + the terminating NULL = 13; keep the size in step with them */
	const char *env[16] = { e_threads };
	int ne = 1;
	/* host operator, A/B runs (metald h15+): pipeline sharing on/off and the prewarm worker count, digits only;
	   unset = metald's defaults (on, 2) */
	char e_share[40], e_workers[40];
	const char *shv = getenv("XNU_UM_METAL_SHARE"), *wkv = getenv("XNU_UM_METAL_WORKERS");
	if (shv && *shv && strlen(shv) <= 2 && strspn(shv, "0123456789") == strlen(shv)) {
		snprintf(e_share, sizeof(e_share), "XNU_UM_METAL_SHARE=%s", shv);
		env[ne++] = e_share;
	}
	if (wkv && *wkv && strlen(wkv) <= 2 && strspn(wkv, "0123456789") == strlen(wkv)) {
		snprintf(e_workers, sizeof(e_workers), "XNU_UM_METAL_WORKERS=%s", wkv);
		env[ne++] = e_workers;
	}
	if (getenv("XNU_UM_METALD_NO_DIRECT"))   /* host operator, A/B runs: shadow images for every shared texture */
		env[ne++] = "XNU_UM_METALD_NO_DIRECT=1";
#if defined(UMTL_TEST_REL_WIDE) && UMTL_TEST_REL_WIDE
	/* test builds only (metald built with it too, umtl_vk.h): the old device-wide release and close waits; on when
	   it starts with '1' */
	const char *rw = getenv("XNU_UM_METALD_REL_WIDE");
	if (rw && rw[0] == '1')
		env[ne++] = "XNU_UM_METALD_REL_WIDE=1";
#endif
	/* host operator, A/B runs (metald h26+, metald.c): cap on unused pipelines in MiB (0 = no cap, else 16..65536;
	   metald range-checks), and lavapipe wake after trims (only "0" turns it off); digits only */
	char e_cap[48];
	const char *cap = getenv("XNU_UM_METALD_PSO_CAP_MB");
	if (cap && *cap && strlen(cap) <= 5 && strspn(cap, "0123456789") == strlen(cap)) {
		snprintf(e_cap, sizeof(e_cap), "XNU_UM_METALD_PSO_CAP_MB=%s", cap);
		env[ne++] = e_cap;
	}
	/* host operator (metald h29+, metald.c): first-draw warm-up threshold in KiB of fragment SPIR-V; "0" turns the
	   warm-up off without a rebuild (P-MTL-ENV); digits only */
	char e_jw[48];
	const char *jw = getenv("XNU_UM_METALD_JITWARM_KIB");
	if (jw && *jw && strlen(jw) <= 8 && strspn(jw, "0123456789") == strlen(jw)) {
		snprintf(e_jw, sizeof(e_jw), "XNU_UM_METALD_JITWARM_KIB=%s", jw);
		env[ne++] = e_jw;
	}
	const char *pw = getenv("XNU_UM_METALD_PIPE_WAKE");
	if (pw && (pw[0] == '0' || pw[0] == '1') && !pw[1])
		env[ne++] = pw[0] == '0' ? "XNU_UM_METALD_PIPE_WAKE=0" : "XNU_UM_METALD_PIPE_WAKE=1";
	/* host operator, tests: how long an unused cached pipeline stays (metald.c PSO_MAX_AGE_NS), digits only */
	char e_age[48];
	const char *age = getenv("XNU_UM_METALD_PSO_AGE_MS");
	if (age && *age && strlen(age) <= 8 && strspn(age, "0123456789") == strlen(age)) {
		snprintf(e_age, sizeof(e_age), "XNU_UM_METALD_PSO_AGE_MS=%s", age);
		env[ne++] = e_age;
	}
	/* host operator (metald h29t+): glibc malloc arena count in metald, 1..64, digits only; unset = glibc's
	   default. LLVM compiles on several threads each grow an arena that RLIMIT_DATA keeps counting after a trim
	   (coordinator, rc9d metald note); METALD_ARENA_MAX_DEFAULT (0 = none) is the default when unset */
#define METALD_ARENA_MAX_DEFAULT 0
	char e_ar[40];
	const char *ar = getenv("XNU_UM_METALD_MALLOC_ARENA_MAX");
	if (ar && *ar && strlen(ar) <= 2 && strspn(ar, "0123456789") == strlen(ar) && atoi(ar) >= 1) {
		snprintf(e_ar, sizeof(e_ar), "MALLOC_ARENA_MAX=%s", ar);
		env[ne++] = e_ar;
	} else if (METALD_ARENA_MAX_DEFAULT && !(ar && !strcmp(ar, "0"))) {
		snprintf(e_ar, sizeof(e_ar), "MALLOC_ARENA_MAX=%d", METALD_ARENA_MAX_DEFAULT);
		env[ne++] = e_ar;
	}
	if (lc->verbose)
		env[ne++] = "METALD_VERBOSE=1";
	if (lc->trap_unknown)
		env[ne++] = "METALD_SANDBOX_TRAP=1";
	/* RLIMIT_DATA: the caller's, else XNU_UM_METALD_DATA_MB (host operator; diagnostics and tuning), else the
	   default (DESIGN.md 5.1) */
	uint64_t data = lc->rlimit_data;
	const char *dm = getenv("XNU_UM_METALD_DATA_MB");
	if (!data && dm && *dm) {
		char *end;
		unsigned long long mb = strtoull(dm, &end, 10);
		if (!*end && mb >= 64 && mb <= (1ull << 20))
			data = mb << 20;
	}
	/* measured: CA's uber shader on lavapipe (2 threads) aborts at 576 MiB, runs at 768 (UMMetal DESIGN.md 5.1);
	   the base is one constant so a re-measured worst-case VmData (trimmed LLVM arenas still count) is a one-line
	   change */
#define METALD_DATA_BASE_MB 1152ull   /* metal: worst h28 VmData 1007 MiB (ird2-h28d) vs the old 896+64*3 = 1088 */
#define METALD_DATA_PER_THREAD_MB 64ull
	if (!data)
		data = (METALD_DATA_BASE_MB + METALD_DATA_PER_THREAD_MB * threads) << 20;
	/* P-MTL-RESTART: the environment and the helper config are kept in L for respawns */
	*why = "launch environment too long";
	for (int i = 0; i < ne; i++) {
		if ((size_t)snprintf(L->envbuf[i], sizeof(L->envbuf[i]), "%s", env[i]) >= sizeof(L->envbuf[i]))
			goto fail;
		L->env[i] = L->envbuf[i];
	}
	L->env[ne] = NULL;
	L->hc = (struct um_helper_cfg){
		.name = "xnu-um-metald", .path = lc->helper_path, .env = L->env, .watch_fd = L->irq_efd,
		.rlimit_data = data == UINT64_MAX ? 0 : data, .require_ns = lc->require_ns, .oom_score_adj = 500,
		.on_event = on_event, .on_msg = on_msg, .on_exit = on_exit_cb, .ctx = L,
	};
	/* test hook (host operator, the P-MTL-RESTART kill test): SIGKILL each generation N s after its CONFIG ACK */
	const char *ka = getenv("XNU_UM_METALD_KILL_AFTER_S");
	if (ka && *ka && strlen(ka) <= 6 && strspn(ka, "0123456789") == strlen(ka) && atoi(ka) > 0)
		L->kill_after_ns = (uint64_t)atoi(ka) * 1000000000ull;
	if (pthread_create(&L->wd, NULL, wd_main, L)) {
		*why = "cannot start the launcher's watcher thread";
		goto fail;
	}
	L->has_wd = 1;
	pthread_setname_np(L->wd, "um-metald-wd");
	int rc = gen_start(L, ready, why);
	if (rc)
		goto fail;
	if ((L->lc.respawn || L->kill_after_ns) && pthread_create(&L->thr, NULL, respawn_main, L) == 0) {
		L->has_thr = 1;
		pthread_setname_np(L->thr, "um-metald-rsp");
	}
	if (L->kill_after_ns)
		fprintf(stderr, "xnu-um: metald: test hook XNU_UM_METALD_KILL_AFTER_S: each generation is killed %llu s after "
			"it is ready%s\n", (unsigned long long)(L->kill_after_ns / 1000000000ull),
			L->lc.respawn ? "" : " (respawn is off: once)");
	*out = L;
	*why = NULL;
	return 0;
fail:
	if (L->has_wd) {
		pthread_mutex_lock(&L->lk);
		L->wd_stop = 1;
		pthread_cond_broadcast(&L->cv);
		pthread_mutex_unlock(&L->lk);
		pthread_join(L->wd, NULL);
	}
	if (L->irq_efd >= 0)
		close(L->irq_efd);
	if (L->page_fd >= 0)
		close(L->page_fd);
	free(L);
	return -EIO;
}

int mtld_slot_open(struct mtld_launcher *L, const struct mtld_slot_open *m)
{
	if (m->slot >= 64 || L->db[m->slot] >= 0)
		return -EINVAL;
	if (!atomic_load(&L->up))
		return -ENODEV;   /* P-MTL-RESTART: no helper now (respawn window, or given up): the guest retries */
	int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (fd < 0)
		return -errno;
	struct mtld_slot_open c = *m;
	c.h.type = MTLD_SLOT_OPEN;
	int st, sent;
	uint32_t g = 0;   /* the generation rq_send chose (under L->req) */
	const enum rq_out o = rq_sync(L, RK_OPEN, (int)m->slot, &c, sizeof(c), &fd, 1, NULL, 0, &st, &sent, &g);
	if (o == RQ_ACK && st == 0) {
		pthread_mutex_lock(&L->lk);
		L->slot_gen[m->slot] = g;   /* a death after the ACK leaves it stale at once (gen moves on, up is 0) */
		pthread_mutex_unlock(&L->lk);
		__atomic_store_n(&L->db[m->slot], fd, __ATOMIC_RELEASE);
		return 0;
	}
	if (o == RQ_MAPPED && sent) {
		/* P-MTL-CTMO: the wedged helper got the slot's window and may map it: the slot is held as open (and failed)
		   until the reap, so the kernel cannot give its pages to anyone else */
		pthread_mutex_lock(&L->lk);
		L->slot_gen[m->slot] = g;
		pthread_mutex_unlock(&L->lk);
		__atomic_store_n(&L->db[m->slot], fd, __ATOMIC_RELEASE);
		return MTLD_OPEN_HELD;
	}
	close(fd);
	if (o == RQ_BUSY)
		return -EBUSY;   /* P-MTL-KA: every sync entry in use: refused at once */
	return o == RQ_ACK || o == RQ_FAIL ? (st ? st : -EIO) : -EIO;   /* RQ_GONE: died, and nothing of it is mapped */
}

int mtld_slot_close(struct mtld_launcher *L, uint32_t slot)
{
	if (slot >= 64)
		return -EINVAL;
	struct mtld_slot_close c = { .h.type = MTLD_SLOT_CLOSE, .slot = slot };
	/* a slot of a reaped generation: the guest's close frees it here, the current helper never knew it. Any ACK
	   (also "no such slot") means the helper does not map the slot any more. */
	int st;
	const enum rq_out o = rq_sync(L, RK_CLOSE, (int)slot, &c, sizeof(c), NULL, 0, NULL, 0, &st, NULL, NULL);
	if (o == RQ_BUSY)
		return MTLD_E_MAPPED;   /* not sent: the helper still maps the slot; the kernel keeps it, a later close asks again */
	int fd = __atomic_exchange_n(&L->db[slot], -1, __ATOMIC_ACQ_REL);
	if (fd >= 0)
		close(fd);
	if (o == RQ_ACK)
		return st;
	return o == RQ_GONE ? 0 : MTLD_E_MAPPED;   /* RQ_FAIL: not sent to a live helper; it may still map the slot */
}

/* P-MTL-KA: a later packet of an import failed or was refused (metald's order guard: the slot's close or this id's
   release is queued there) while the packets before it are mapped in the helper. A failed import must not look
   usable, so the caller gets err, but only once nothing of the object is mapped: a MEM_RELEASE of the id goes in
   order behind whatever metald has queued (its main thread runs them in turn) and this waits for it, so the pages and
   the id stay parked until then. Its ACK, whatever its status (0: dropped the partial object; -2: the queued close or
   release did already), or the reap: err. Wedged (the release answers "held"): 0, the CTMO hold: the kernel keeps
   the pages, the slot failed already (on_dead) and its close is held until the reap. */
static int import_undo(struct mtld_launcher *L, uint32_t slot, uint32_t id, int err)
{
	struct mtld_mem_release c = { .h.type = MTLD_MEM_RELEASE, .slot = slot, .id = id };
	const uint64_t until = mono_ns() + (uint64_t)MTLD_ACK_TIMEOUT_MS * 1000000ull;
	for (;;) {
		int st;
		const enum rq_out o = rq_sync(L, RK_RELEASE, (int)slot, &c, sizeof(c), NULL, 0, NULL, 0, &st, NULL, NULL);
		if (o == RQ_BUSY && mono_ns() < until) {   /* every sync entry in use: they are answered or time out */
			usleep(1000);
			continue;
		}
		pthread_mutex_lock(&L->lk);
		const uint32_t nu = ++L->import_undos;
		if (o != RQ_ACK && o != RQ_GONE)
			L->import_undo_held++;
		pthread_mutex_unlock(&L->lk);
		if (nu <= 8 || o == RQ_MAPPED)
			fprintf(stderr, "xnu-um: metald: slot %u import %#x failed (%d) after earlier packets: %s\n", slot, id, err,
			        o == RQ_ACK ? "released them, the error goes to the kernel" :
			        o == RQ_GONE ? "the helper was reaped, the error goes to the kernel" :
			        "the helper may still map them: answered 0, the pages stay held with the failed slot");
		return o == RQ_ACK || o == RQ_GONE ? err : 0;
	}
}

int mtld_mem_import(struct mtld_launcher *L, uint32_t slot, uint32_t id, uint32_t flags, const struct mtld_seg *segs,
                    uint32_t nsegs)
{
	if (slot >= 64)
		return -EINVAL;
	uint64_t size = 0;
	for (uint32_t i = 0; i < nsegs; i++)
		size += segs[i].len;
	static __thread uint8_t buf[MTLD_MAX_MSG];
	uint32_t done = 0;
	do {
		uint32_t k = nsegs - done > MTLD_MAX_SEGS ? (uint32_t)MTLD_MAX_SEGS : nsegs - done;
		struct mtld_mem_import *m = (void *)buf;
		memset(m, 0, sizeof(*m));
		m->h.type = MTLD_MEM_IMPORT;
		m->slot = slot;
		m->id = id;
		m->size = size;
		m->flags = (flags & ~MTLD_MEMF_MORE) | (done + k < nsegs ? MTLD_MEMF_MORE : 0);
		m->nsegs = k;
		memcpy(m->segs, segs + done, k * sizeof(*segs));
		int st, sent;
		const enum rq_out o = rq_sync(L, RK_IMPORT, (int)slot, m, sizeof(*m) + k * sizeof(*segs), NULL, 0, NULL, 0,
		                              &st, &sent, NULL);
		if (o == RQ_ACK && !st) {
			done += k;
			continue;
		}
		if (o == RQ_GONE)
			return -EIO;   /* reaped: nothing of it is mapped */
		if (o == RQ_MAPPED && sent)
			return 0;   /* P-MTL-CTMO: this packet reached a wedged helper, which may map it: the kernel keeps the
			               pages (on an error it drops them). The slot failed already (on_dead), so nothing uses the
			               id; its release and the slot's close answer "held" until the reap */
		const int err = o == RQ_ACK ? st : o == RQ_BUSY ? -EBUSY : -EIO;
		/* refused or failed. Without an earlier packet nothing of the object is mapped (metald drops a partial object
		   on its own errors; its order guard and a refusal here touch nothing): the error, and the kernel drops the
		   pages. With one, the helper maps those packets: import_undo releases them first */
		return done ? import_undo(L, slot, id, err) : err;
	} while (done < nsegs);
	return 0;
}

int mtld_mem_release(struct mtld_launcher *L, uint32_t slot, uint32_t id)
{
	if (slot >= 64)
		return -EINVAL;
	struct mtld_mem_release c = { .h.type = MTLD_MEM_RELEASE, .slot = slot, .id = id };
	int st;
	const enum rq_out o = rq_sync(L, RK_RELEASE, (int)slot, &c, sizeof(c), NULL, 0, NULL, 0, &st, NULL, NULL);
	if (o == RQ_ACK)
		return st;
	return o == RQ_GONE ? 0 : -EIO;   /* -EIO: it may still map them; the kernel keeps the pages for the close */
}

/* P-MTL-KA: the gpu core's async close and release (umgpu_mtl_ops.*_start). 0: started; exactly one lc.on_done
   follows, from another thread, possibly before this returns. -EBUSY: all MTLD_ASYNC_MAX entries are in use,
   nothing pending: the core keeps the request parked and starts it again after a done. Never waits for the
   helper (L->req only around the send). */
int mtld_slot_close_start(struct mtld_launcher *L, uint32_t slot, uint64_t cookie)
{
	if (slot >= 64 || !L->lc.on_done)
		return -EINVAL;
	struct mtld_slot_close c = { .h.type = MTLD_SLOT_CLOSE, .slot = slot };
	enum rq_out o;
	int st;
	if (rq_send(L, RK_CLOSE, (int)slot, &c, sizeof(c), NULL, 0, 1, cookie, &o, &st) < 0)
		return o == RQ_BUSY ? -EBUSY : -EIO;   /* only RQ_BUSY can come back for an async close */
	int fd = __atomic_exchange_n(&L->db[slot], -1, __ATOMIC_ACQ_REL);
	if (fd >= 0)
		close(fd);
	return 0;
}

int mtld_mem_release_start(struct mtld_launcher *L, uint32_t slot, uint32_t id, uint64_t cookie)
{
	if (slot >= 64 || !L->lc.on_done)
		return -EINVAL;
	struct mtld_mem_release c = { .h.type = MTLD_MEM_RELEASE, .slot = slot, .id = id };
	enum rq_out o;
	int st;
	if (rq_send(L, RK_RELEASE, (int)slot, &c, sizeof(c), NULL, 0, 1, cookie, &o, &st) < 0)
		return o == RQ_BUSY ? -EBUSY : -EIO;
	return 0;
}

int mtld_stats(struct mtld_launcher *L, struct mtld_stats_reply *r)
{
	struct mtld_hdr c = { .type = MTLD_STATS };
	int st;
	const enum rq_out o = rq_sync(L, RK_STATS, -1, &c, sizeof(c), NULL, 0, r, sizeof(*r), &st, NULL, NULL);
	return o == RQ_ACK ? st : o == RQ_LATE ? -ETIMEDOUT : o == RQ_BUSY ? -EBUSY : -EIO;
}

void mtld_doorbell(struct mtld_launcher *L, uint32_t slot)
{
	uint64_t one = 1;
	int fd = slot_live(L, slot) ? __atomic_load_n(&L->db[slot], __ATOMIC_ACQUIRE) : -1;
	if (fd >= 0 && write(fd, &one, 8) < 0) { /* saturated: the helper is awake */ }
}

int mtld_isolated(struct mtld_launcher *L) { return L->h ? um_helper_isolated(L->h) : 0; }
uint64_t mtld_ready_ns(const struct mtld_launcher *L) { return L->ready_ns; }
int mtld_seed_state(const struct mtld_launcher *L) { return L->seed; }
uint32_t mtld_generation(const struct mtld_launcher *L) { return atomic_load(&((struct mtld_launcher *)L)->gen); }

int mtld_shutdown(struct mtld_launcher *L)
{
	/* P-MTL-RESTART: no respawn from here on; the thread finishes a respawn already running first */
	pthread_mutex_lock(&L->lk);
	L->stopping = 1;
	pthread_cond_broadcast(&L->cv);
	pthread_mutex_unlock(&L->lk);
	if (L->has_thr)
		pthread_join(L->thr, NULL);
	pthread_mutex_lock(&L->lk);
	const int wedged = L->wedged_gen != 0 || L->killed_gen != 0;
	pthread_mutex_unlock(&L->lk);
	if (atomic_load(&L->up) && !wedged) {
		/* P-MTL-KA: metald answers it after the closes and releases still queued before it (in order) */
		struct mtld_hdr c = { .type = MTLD_SHUTDOWN };
		request_sync(L, RK_SHUTDOWN, &c, sizeof(c), NULL, 0, NULL, 0);
		pthread_mutex_lock(&L->lk);
		wait_cond(L, exited, 0, 5000);   /* clean exit after the ACK; um_helper_stop kills it otherwise */
		pthread_mutex_unlock(&L->lk);
	}
	helper_drop(L);   /* its exit answered whatever was still pending on it */
	if (L->has_wd) {   /* last: anything left (at-once completions) is answered before the thread ends */
		pthread_mutex_lock(&L->lk);
		L->wd_stop = 1;
		pthread_cond_broadcast(&L->cv);
		pthread_mutex_unlock(&L->lk);
		pthread_join(L->wd, NULL);
	}
	if (L->acks_unmatched)
		fprintf(stderr, "xnu-um: metald: %u ACKs matched no request in flight (ignored)\n", L->acks_unmatched);
	/* P-MTL-CTMO: the longest ACK wait per request kind (whether 30 s leaves room under load), and the timeouts */
	char line[512];
	int n = 0;
	for (int k = 0; k < RK_N && n < (int)sizeof(line); k++)
		n += snprintf(line + n, sizeof(line) - (size_t)n, "%s%s %.1f", k ? ", " : "", rk_name[k],
		              (double)L->ack_max_ns[k] / 1e6);
	fprintf(stderr, "xnu-um: metald ACK waits, longest per kind (ms): %s; timeouts %u (close %u, import %u, release %u, "
		"open %u, stats %u), kills %u (reaped %u, not reaped %u)\n", line,
		L->timeouts[RK_CONFIG] + L->timeouts[RK_OPEN] + L->timeouts[RK_CLOSE] + L->timeouts[RK_IMPORT] +
		L->timeouts[RK_RELEASE] + L->timeouts[RK_STATS] + L->timeouts[RK_SHUTDOWN], L->timeouts[RK_CLOSE],
		L->timeouts[RK_IMPORT], L->timeouts[RK_RELEASE], L->timeouts[RK_OPEN], L->timeouts[RK_STATS], L->kills,
		L->kills_reaped, L->kills_unconfirmed);
	int st = L->wstatus;
	for (int i = 0; i < 64; i++)
		if (L->db[i] >= 0)
			close(L->db[i]);
	close(L->irq_efd);
	close(L->page_fd);
	munmap(L->irq, 4096);
	free(L);
	return st;
}
