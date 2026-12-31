/*
 * Control thread tests (metald answers MEM_IMPORT and SLOT_OPEN on its own thread; everything else in order on the
 * main thread). Included by test_metald.c; run with XNU_UM_TEST_CTL=1 (tests 1, 2, 3, 5, 6, 9, then 4a: shutdown) or
 * =lost (tests 1 and 4b: the launcher's end of the socket closes); with the test hook build xnu-um-metald-open,
 * =hooks (7a, 7b, 8a) or =hookslost (7a, 7b, 8b); =bidx: 10 alone, many rounds. XNU_UM_TEST_CTL_EXPECT=single: the
 * helper has no control thread (today's metald, or the fallback build): tests 1 and 6 then expect the import and the
 * open to wait for the command buffer. The control thread build before slot opens moved (76da5254) fails test 6's
 * open line: the failing control.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>

#define CT_MEMC 0x80000081u     /* [24M, 40M): the long command buffer's two 8 MiB buffers (970 -> 971) */
#define CT_MEMD 0x80000082u     /* [44M, 48M) */
#define CT_MEMY 0x80000083u     /* [48M, 52M) */
#define CT_MEMZ 0x80000084u     /* [40M, 44M): a small object nothing uses, to release */
#define CT_MEMP 0x80000091u     /* [52M, 60M): 2000 pages of 4 KiB: 8 packets */

static uint32_t ct_copies = 64;  /* copies per long command buffer, calibrated to about 2.5 s */
static uint32_t ct_cbid = 8100, ct_tex = 9700;
static int ct_single;

static double ct_ms(uint64_t a, uint64_t b) { return b > a ? (double)(b - a) / 1e6 : 0.0; }

static pid_t ct_helper_pid(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	pid_t p = 0;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] < '1' || e->d_name[0] > '9')
			continue;
		char path[300], c[64] = "";
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(c, sizeof(c), f) && !strncmp(c, "xnu-um-metald", 13))
			p = (pid_t)atoi(e->d_name);
		fclose(f);
	}
	if (d)
		closedir(d);
	return p;
}

/* the helper's RssAnon and VmData (KiB) and open fds (-1: not readable: the helper is not dumpable) */
static void ct_proc(pid_t pid, long *anon, long *vmdata, int *nfd)
{
	char path[64], line[256];
	*anon = *vmdata = -1;
	snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	FILE *f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "RssAnon:", 8))
			*anon = atol(line + 8);
		else if (!strncmp(line, "VmData:", 7))
			*vmdata = atol(line + 7);
	}
	if (f)
		fclose(f);
	snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
	DIR *d = opendir(path);
	*nfd = d ? 0 : -1;
	struct dirent *e;
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.')
			(*nfd)++;
	if (d)
		closedir(d);
}

static int ct_import(uint32_t slot, uint32_t id, uint64_t off, uint64_t len)
{
	struct mtld_seg g = { off, len };
	return mtld_mem_import(L, slot, id, MTLD_MEMF_COHERENT, &g, 1);
}

/* two private 16 MiB buffers (device memory): their copies run inside lavapipe, under its queue lock */
static void ct_buffers(void)
{
	struct umtl_buffer_create ba = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(ba) }, 970, 0, 0, 16u << 20,
	                                 UMTL_STORAGE_PRIVATE, 0 };
	put(&ba);
	ba.handle = 971;
	put(&ba);
}

static void ct_buffers_drop(void)   /* and wait until the helper took the destroys (as the guest's release does) */
{
	struct umtl_destroy d = { { UMTL_OP_DESTROY, 0, sizeof(d) }, 970, 0 };
	put(&d);
	d.handle = 971;
	put(&d);
	kick();
	uint64_t t0 = now_ns();
	while (__atomic_load_n(&cmd->tail, __ATOMIC_ACQUIRE) != head && now_ns() - t0 < 10000000000ull)
		usleep(50);
}

/* n copies of 16 MiB in one command buffer; with tex, a sampler made 60 ms after the commit: its vkCreateSampler
   waits for lavapipe's queue lock, which the command buffer holds while it runs, so the main thread is stuck there
   (as with kx6's vkCreateImageView; a texture's view comes later, at its first use) */
static uint64_t ct_long_cb(uint32_t n, int tex)
{
	uint64_t v = __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) + 1;
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, ct_cbid, 0 };
	put(&cb);
	for (uint32_t k = 0; k < n; k++) {
		struct umtl_copy_buffer cp = { { UMTL_OP_COPY_BUFFER, 0, sizeof(cp) }, 970, 971, 0, 0, 16u << 20 };
		put(&cp);
	}
	struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, ct_cbid, 0, v };
	put(&cm);
	ct_cbid++;
	if (tex) {
		kick();                       /* the command buffer running first: lavapipe's submit thread holds the lock */
		usleep(60 * 1000);
		struct umtl_sampler_create sc;
		memset(&sc, 0, sizeof(sc));
		sc.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(sc) };
		sc.handle = ct_tex;
		sc.max_anisotropy = 1;
		sc.normalized = 1;
		sc.lod_max = 1000.0f;
		put(&sc);
		struct umtl_destroy d = { { UMTL_OP_DESTROY, 0, sizeof(d) }, ct_tex, 0 };
		put(&d);
		ct_tex++;
	}
	kick();
	return v;
}

static int ct_inflight(uint64_t v) { return __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) < v; }
static int ct_inflight_on(struct umgpu_slot_status *s, uint64_t v)
{
	return __atomic_load_n(&s->timeline[0], __ATOMIC_SEQ_CST) < v;
}

static int ct_finish(uint64_t v)
{
	uint64_t w = 0;
	return wait_fence(0, v, &w);
}

static void ct_calibrate(void)
{
	uint64_t t0 = now_ns();
	uint64_t v = ct_long_cb(32, 0);
	int ok = ct_finish(v);
	double ms = ct_ms(t0, now_ns());
	uint32_t n = ms > 0.5 ? (uint32_t)(2500.0 / (ms / 32.0)) : 4000;
	ct_copies = n < 64 ? 64 : n > 9000 ? 9000 : n;
	printf("ctl: 32 copies of 16 MiB ran in %.0f ms (ok %d): long command buffers get %u copies (about 2.5 s)\n", ms,
	       ok, ct_copies);
}

/* (1) an import while a long command buffer holds the queue lock and the main thread waits on it */
static void ct_test1(void)
{
	CHECK(ct_import(0, CT_MEMZ, 40ull << 20, 4ull << 20) == 0, "ctl1: import Z");
	uint64_t t0 = now_ns();
	uint64_t v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	int before = ct_inflight(v);
	uint64_t i0 = now_ns();
	int rc = ct_import(0, CT_MEMD, 44ull << 20, 4ull << 20);
	uint64_t i1 = now_ns();
	int after = ct_inflight(v);
	int ok = ct_finish(v);
	uint64_t t1 = now_ns();
	printf("ctl1: import during a %.0f ms command buffer: acked in %.1f ms, the buffer %s when it was sent and %s at "
	       "the ACK\n", ct_ms(t0, t1), ct_ms(i0, i1), before ? "running" : "done", after ? "still running" : "done");
	CHECK(rc == 0 && ok, "ctl1: import rc %d, command buffer ok %d (error %d)", rc, ok, st->error);
	CHECK(before, "ctl1: the command buffer was done before the import: no proof (raise the copies)");
	if (ct_single)   /* it waits for the queue lock's release (the fence lands a little after: not checked) */
		CHECK(ct_ms(i0, i1) >= 500.0, "ctl1 (no control thread): the import was acked in %.1f ms: the main thread "
		      "was not stuck (no proof)", ct_ms(i0, i1));
	else
		CHECK(ct_ms(i0, i1) < 100.0 && after, "ctl1: import acked in %.1f ms (want < 100 with the buffer running)",
		      ct_ms(i0, i1));
}

/* (2) a release queued behind that buffer, then an import: in order, and how long each waited */
struct ct_rel { uint32_t slot, id; int rc, rc2; uint64_t t_ack, t_ack2, v; int inflight_at_ack, started; };
static void *ct_rel_thread(void *a)
{
	struct ct_rel *r = a;
	__atomic_store_n(&r->started, 1, __ATOMIC_SEQ_CST);
	r->rc = mtld_mem_release(L, r->slot, r->id);
	r->t_ack = now_ns();
	r->inflight_at_ack = ct_inflight(r->v);
	if (r->id == CT_MEMD) {   /* the same id again, right after its release */
		r->rc2 = ct_import(r->slot, r->id, 44ull << 20, 4ull << 20);
		r->t_ack2 = now_ns();
	}
	return NULL;
}

static void ct_test2(void)
{
	uint64_t t0 = now_ns();
	uint64_t v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	struct ct_rel r = { .slot = 0, .id = CT_MEMD, .v = v };
	pthread_t th;
	uint64_t r0 = now_ns();
	pthread_create(&th, NULL, ct_rel_thread, &r);
	while (!__atomic_load_n(&r.started, __ATOMIC_SEQ_CST))
		usleep(100);
	usleep(20 * 1000);                /* it holds the launcher's request lock by now (one request in flight) */
	uint64_t y0 = now_ns();
	int ry = ct_import(0, CT_MEMY, 48ull << 20, 4ull << 20);
	uint64_t y1 = now_ns();
	pthread_join(th, NULL);
	int ok = ct_finish(v);
	uint64_t t1 = now_ns();
	printf("ctl2: during a %.0f ms command buffer: release D acked after %.0f ms (buffer %s at its ACK); import Y "
	       "(sent 20 ms later) acked after %.0f ms, %.1f ms after the release; D imported again %.1f ms after its "
	       "release (rc %d)\n", ct_ms(t0, t1), ct_ms(r0, r.t_ack), r.inflight_at_ack ? "running" : "done",
	       ct_ms(y0, y1), y1 > r.t_ack ? ct_ms(r.t_ack, y1) : -ct_ms(y1, r.t_ack), ct_ms(r.t_ack, r.t_ack2), r.rc2);
	CHECK(r.rc == 0 && ry == 0 && r.rc2 == 0 && ok, "ctl2: release %d, import Y %d, import D again %d, cb ok %d",
	      r.rc, ry, r.rc2, ok);
	/* the order check proper is D's import right after its release (rc2 0: the release was done, not -17). Y's
	   order also depends on the test's threads reaching the launcher's lock in turn: a reversal is reported */
	if (y1 < r.t_ack)
		printf("ctl2: import Y reached the launcher before the release (test thread scheduling): Y's order not shown\n");
	CHECK(mtld_mem_release(L, 0, CT_MEMD) == 0 && mtld_mem_release(L, 0, CT_MEMY) == 0, "ctl2: release D, Y");
}

/* (3) slot close while an import for the same slot is under way (8 packets, MTLD_MEMF_MORE) */
struct ct_imp { uint32_t slot; int rc; uint64_t t_ack; };
static void *ct_imp_thread(void *a)
{
	struct ct_imp *p = a;
	static struct mtld_seg segs[2000];
	for (uint32_t i = 0; i < 2000; i++)
		segs[i] = (struct mtld_seg){ (52ull << 20) + (uint64_t)i * 4096u, 4096u };
	p->rc = mtld_mem_import(L, p->slot, CT_MEMP, MTLD_MEMF_COHERENT, segs, 2000);
	p->t_ack = now_ns();
	return NULL;
}

static void ct_test3(void)
{
	uint8_t rec[1024];
	int rl;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	CHECK(ct_import(1, CT_MEMC, 24ull << 20, 16ull << 20) == 0, "ctl3: import C on slot 1");
	ct_buffers();
	uint64_t t0 = now_ns();
	uint64_t v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	struct ct_imp p = { .slot = 1 };
	pthread_t th;
	pthread_create(&th, NULL, ct_imp_thread, &p);
	usleep(2 * 1000);
	uint64_t c0 = now_ns();
	int rc = mtld_slot_close(L, 1);
	uint64_t c1 = now_ns();
	int done_at_close = !ct_inflight(v);
	pthread_join(th, NULL);
	sp_is_open = 0;   /* closed here, not by sp_close: slot 0's state back */
	st = sp_saved.st; cmd = sp_saved.cmd; resp = sp_saved.resp;
	head = sp_saved.head; resp_tail = sp_saved.resp_tail; resp_sz = sp_saved.resp_sz;
	cur_slot = 0;
	struct mtld_stats_reply sr;
	int rs = mtld_stats(L, &sr);
	printf("ctl3: slot 1 closed during its %.0f ms command buffer: close rc %d after %.0f ms (buffer %s at its ACK); "
	       "the 8-packet import on it: rc %d, acked %s the close (%.0f ms apart); STATS after: rc %d\n",
	       ct_ms(t0, c1), rc, ct_ms(c0, c1), done_at_close ? "done" : "running", p.rc,
	       p.t_ack < c1 ? "before" : "after", p.t_ack < c1 ? ct_ms(p.t_ack, c1) : ct_ms(c1, p.t_ack), rs);
	CHECK(rc == 0 && done_at_close, "ctl3: close rc %d, command buffer done at its ACK %d", rc, done_at_close);
	/* P-MTL-KA: -EBUSY = its first packet met metald's order guard (the close of its slot was queued); a later
	   packet refused counts as 0 (the earlier ones stay mapped until the close) */
	CHECK(p.rc == 0 || p.rc == -EIO || p.rc == -22 || p.rc == -EBUSY, "ctl3: import rc %d", p.rc);
	CHECK(rs == 0, "ctl3: helper answers after the close: %d", rs);
}

/* (5) 10,000 import/release rounds: the helper's anon memory, VmData and fds stay flat */
static void ct_test5(void)
{
	pid_t pid = ct_helper_pid();
	long a0 = -1, d0 = -1, a1 = -1, d1 = -1, a2 = -1, d2 = -1;
	int f0 = -1, f1 = -1, f2 = -1, bad = 0;
	uint64_t x = 0x9e3779b97f4a7c15ull, t0 = now_ns();
	static struct mtld_seg segs[300];
	for (uint32_t i = 0; i < 10000; i++) {
		if (i == 1000)
			ct_proc(pid, &a1, &d1, &f1);
		else if (i == 0)
			ct_proc(pid, &a0, &d0, &f0);
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		uint32_t id = 0x800a0000u + (uint32_t)(x & 7);
		int rc;
		if (i % 16 == 15) {           /* 300 pages: two packets */
			uint64_t base = (44ull << 20) + ((x >> 8) % 16) * (1u << 20);
			for (uint32_t k = 0; k < 300; k++)
				segs[k] = (struct mtld_seg){ base + (uint64_t)k * 4096u, 4096u };
			rc = mtld_mem_import(L, 0, id, MTLD_MEMF_COHERENT, segs, 300);
		} else {
			uint64_t len = (uint64_t)(16u + (x >> 20) % 1009u) * 4096u;   /* 64 KiB .. 4 MiB */
			rc = ct_import(0, id, 44ull << 20, len);
		}
		bad += rc != 0;
		bad += mtld_mem_release(L, 0, id) != 0;
	}
	double ms = ct_ms(t0, now_ns());
	ct_proc(pid, &a2, &d2, &f2);
	printf("ctl5: 10000 import/release rounds in %.0f ms (%.1f us per pair), %d failed; helper RssAnon %ld / %ld / %ld "
	       "KiB, VmData %ld / %ld / %ld KiB, fds %d / %d / %d (rounds 0, 1000, 10000; -1: not readable)\n", ms,
	       ms * 1000.0 / 10000, bad, a0, a1, a2, d0, d1, d2, f0, f1, f2);
	CHECK(bad == 0, "ctl5: %d calls failed", bad);
	CHECK(f2 == f1 && f1 >= 0, "ctl5: fds %d -> %d", f1, f2);
	if (getenv("METALD_NO_RLIMIT")) {   /* the sanitizer helper: its quarantine holds freed memory; printed only */
		printf("ctl5: sanitizer helper: memory not checked (ASan quarantine), fds checked\n");
		return;
	}
	CHECK(a2 >= 0 && a1 >= 0 && a2 - a1 <= 1024, "ctl5: RssAnon grew %ld KiB between rounds 1000 and 10000", a2 - a1);
	CHECK(d2 >= 0 && d1 >= 0 && d2 == d1, "ctl5: VmData %ld -> %ld KiB between rounds 1000 and 10000", d1, d2);
}

/* (6) slot open on the control thread: a new program's open, its first import and a refused open while a long
   command buffer holds the queue lock and the main thread waits on it; then its first batch (HELLO) once the buffer
   is done, its close (forwarded); then 200 open / import / release / close rounds for fds and memory */
#define CT6_OFF  (61ull << 20)  /* slot 2's window: RAM [61M, 61M + WIN_LEN), unused by anything else */
#define CT6_SLOT 2u
#define CT6_MEM  0x800b0001u
static uint8_t *ct6_window(void)
{
	uint8_t *w = ram + CT6_OFF;
	memset(w, 0, WIN_LEN);
	struct umgpu_ring_hdr *c = (void *)(w + CMD_OFF), *r = (void *)(w + RESP_OFF);
	c->size = CMD_SIZE;
	c->data_offset = 256;
	r->size = SP_RESP_SIZE;
	r->data_offset = 256;
	((struct umgpu_slot_status *)(void *)w)->open = 1;
	return w;
}

static struct mtld_slot_open ct6_so(uint32_t slot)
{
	return (struct mtld_slot_open){ .slot = slot, .pid = 4246, .off = CT6_OFF, .len = WIN_LEN, .cmd_off = CMD_OFF,
	                                .resp_off = RESP_OFF, .cmd_size = CMD_SIZE, .resp_size = SP_RESP_SIZE };
}

/* the new slot's first batch (window w), as the guest sends it: the HELLO record, the head, a seq_cst fence, then the
   doorbell only if the helper asked for one (umtl_chan.c). *rang: it rang */
static void ct_hello_send(uint8_t *w, uint32_t slot, int *rang)
{
	struct umgpu_ring_hdr *c = (void *)(w + CMD_OFF);
	struct umtl_hello he = { { UMTL_OP_HELLO, 0, sizeof(he) }, UMTL_VERSION_MAJOR, UMTL_VERSION_MINOR, 0 };
	memcpy((uint8_t *)c + 256, &he, sizeof(he));
	*rang = 0;
#ifdef __SANITIZE_THREAD__
	/* TSan has no fences: a seq_cst store and a seq_cst load give the same store-load order */
	__atomic_store_n(&c->head, (uint32_t)sizeof(he), __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&c->consumer_sleeping, __ATOMIC_SEQ_CST)) {
#else
	__atomic_store_n(&c->head, (uint32_t)sizeof(he), __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&c->consumer_sleeping, __ATOMIC_RELAXED)) {
#endif
		mtld_doorbell(L, slot);
		*rang = 1;
	}
}

/* its answer (the first response record) within ms; reads the responses (tail = head) so none waits for room.
   Returns the ms it took, or -1 */
static double ct_hello_wait(uint8_t *w, double ms)
{
	struct umgpu_ring_hdr *r = (void *)(w + RESP_OFF);
	uint64_t t0 = now_ns();
	while (ct_ms(t0, now_ns()) < ms) {
		uint32_t h = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
		if (h) {
			double t = ct_ms(t0, now_ns());
			for (int i = 0; i < 20; i++) {   /* the rest of what it sends after a HELLO */
				__atomic_store_n(&r->tail, __atomic_load_n(&r->head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
				usleep(500);
			}
			return t;
		}
		usleep(200);
	}
	return -1.0;
}

static void ct_test6(void)
{
	uint8_t *w = ct6_window();
	struct umgpu_ring_hdr *c6 = (void *)(w + CMD_OFF);
	struct mtld_slot_open so = ct6_so(CT6_SLOT), bad = ct6_so(CT6_SLOT + 1);
	bad.cmd_size = 1000;   /* refused (not a power of two): its eventfd must not stay behind */
	uint64_t t0 = now_ns();
	uint64_t v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	int before = ct_inflight(v);
	uint64_t o0 = now_ns();
	int rc = mtld_slot_open(L, &so);
	uint64_t o1 = now_ns();
	uint32_t sleeping = __atomic_load_n(&c6->consumer_sleeping, __ATOMIC_SEQ_CST);
	int rci = rc ? -1 : ct_import(CT6_SLOT, CT6_MEM, 44ull << 20, 4ull << 20);
	uint64_t o2 = now_ns();
	int rcb = mtld_slot_open(L, &bad);
	uint64_t o3 = now_ns();
	int after = ct_inflight(v);
	int rang = 0;
	if (!rc)
		ct_hello_send(w, CT6_SLOT, &rang);
	int ok = ct_finish(v);
	uint64_t t1 = now_ns();
	double hw = rc ? -1.0 : ct_hello_wait(w, 15000.0);
	int answered = hw >= 0;
	printf("ctl6: during a %.0f ms command buffer: slot open acked in %.1f ms (rc %d), its import in %.1f ms (rc %d), a "
	       "refused open in %.1f ms (rc %d); the buffer %s when the open was sent and %s after them; consumer_sleeping "
	       "%u after the open, doorbell %s; its HELLO answered %.1f ms after the buffer ended (%s)\n", ct_ms(t0, t1),
	       ct_ms(o0, o1), rc, ct_ms(o1, o2), rci, ct_ms(o2, o3), rcb, before ? "running" : "done",
	       after ? "still running" : "done", sleeping, rang ? "rung" : "not rung", hw,
	       answered ? "answered" : "no answer");
	(void)c6;
	CHECK(rc == 0 && rci == 0 && ok, "ctl6: open rc %d, import rc %d, command buffer ok %d", rc, rci, ok);
	CHECK(rcb == -22, "ctl6: refused open rc %d (want -22)", rcb);
	CHECK(before, "ctl6: the command buffer was done before the open: no proof (raise the copies)");
	CHECK(answered, "ctl6: the new slot's HELLO was not answered within 15 s after the buffer");
	if (ct_single)
		CHECK(ct_ms(o0, o1) >= 500.0, "ctl6 (open on the main thread): the open was acked in %.1f ms: the main "
		      "thread was not stuck (no proof)", ct_ms(o0, o1));
	else
		CHECK(ct_ms(o0, o1) < 100.0 && ct_ms(o1, o2) < 100.0 && ct_ms(o2, o3) < 100.0 && after,
		      "ctl6: open %.1f, import %.1f, refused open %.1f ms (want each < 100 with the buffer running)",
		      ct_ms(o0, o1), ct_ms(o1, o2), ct_ms(o2, o3));
	CHECK(rc || (mtld_mem_release(L, CT6_SLOT, CT6_MEM) == 0 && mtld_slot_close(L, CT6_SLOT) == 0),
	      "ctl6: release and close of the new slot");

	/* the client dies right after its open, during another program's long buffer: the kernel's close follows the
	   open's ACK (one request in flight), is forwarded and waits for the main thread; the number opens again after */
	ct6_window();
	v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	before = ct_inflight(v);
	uint64_t d0t = now_ns();
	int rd = mtld_slot_open(L, &so);
	uint64_t d1t = now_ns();
	int rdc = mtld_slot_close(L, CT6_SLOT);
	uint64_t d2t = now_ns();
	int okd = ct_finish(v);
	ct6_window();
	int rre = mtld_slot_open(L, &so), rhe = 0;
	double hw2 = -1.0;
	if (!rre) {
		ct_hello_send(w, CT6_SLOT, &rhe);
		hw2 = ct_hello_wait(w, 5000.0);
	}
	int rrc = rre ? -1 : mtld_slot_close(L, CT6_SLOT);
	printf("ctl6 client death: open %.1f ms (rc %d), its close %.1f ms (rc %d, waited for the main thread; buffer %s at "
	       "the open), reopen rc %d, HELLO %.1f ms, close rc %d\n", ct_ms(d0t, d1t), rd, ct_ms(d1t, d2t), rdc,
	       before ? "running" : "done", rre, hw2, rrc);
	CHECK(rd == 0 && rdc == 0 && okd && rre == 0 && hw2 >= 0 && rrc == 0, "ctl6 client death: open %d close %d "
	      "buffer %d reopen %d hello %.1f close %d", rd, rdc, okd, rre, hw2, rrc);

	/* lost wake-up: opens that land as the main thread goes to sleep (a STATS wakes it, it answers, spins SPIN_NS and
	   sleeps; the open comes 0..3 ms after), with nothing else to wake it: the first batch must be answered */
	struct mtld_stats_reply sr;
	int lost = 0, lrang = 0, lbad = 0;
	double lworst = 0;
	uint64_t x = 0x2545f4914f6cdd1dull, l0 = now_ns();
	for (uint32_t i = 0; i < 500; i++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		ct6_window();
		lbad += mtld_stats(L, &sr) != 0;
		usleep((useconds_t)(x % 3000u));
		if (mtld_slot_open(L, &so)) {
			lbad++;
			continue;
		}
		int rg;
		ct_hello_send(w, CT6_SLOT, &rg);
		lrang += rg;
		double t = ct_hello_wait(w, 2000.0);
		lost += t < 0;
		lworst = t > lworst ? t : lworst;
		lbad += mtld_slot_close(L, CT6_SLOT) != 0;
	}
	printf("ctl6 wake-up: 500 opens 0..3 ms after the main loop's last wakeup in %.0f ms: %d first batches not answered "
	       "within 2 s, worst %.1f ms, %d rang the doorbell, %d calls failed\n", ct_ms(l0, now_ns()), lost, lworst, lrang,
	       lbad);
	CHECK(lost == 0 && lbad == 0, "ctl6 wake-up: %d not answered, %d calls failed", lost, lbad);

	pid_t pid = ct_helper_pid();
	long a0 = -1, d0 = -1, a1 = -1, d1 = -1, a2 = -1, d2 = -1;
	int f0 = -1, f1 = -1, f2 = -1, badn = 0;
	uint64_t g0 = now_ns();
	for (uint32_t i = 0; i < 200; i++) {
		if (i == 0)
			ct_proc(pid, &a0, &d0, &f0);
		else if (i == 20)
			ct_proc(pid, &a1, &d1, &f1);
		ct6_window();
		badn += mtld_slot_open(L, &so) != 0;
		badn += ct_import(CT6_SLOT, CT6_MEM, 44ull << 20, 4ull << 20) != 0;
		badn += mtld_slot_open(L, &bad) != -22;
		int rg;
		ct_hello_send(w, CT6_SLOT, &rg);
		badn += ct_hello_wait(w, 2000.0) < 0;
		badn += mtld_mem_release(L, CT6_SLOT, CT6_MEM) != 0;
		badn += mtld_slot_close(L, CT6_SLOT) != 0;
	}
	ct_proc(pid, &a2, &d2, &f2);
	printf("ctl6: 200 open/import/refused open/HELLO/release/close rounds in %.0f ms, %d failed; helper RssAnon %ld / "
	       "%ld / %ld KiB, VmData %ld / %ld / %ld KiB, fds %d / %d / %d (rounds 0, 20, 200; -1: not readable)\n",
	       ct_ms(g0, now_ns()), badn, a0, a1, a2, d0, d1, d2, f0, f1, f2);
	CHECK(badn == 0, "ctl6: %d calls failed", badn);
	CHECK(f2 == f1 && f1 >= 0, "ctl6: fds %d -> %d between rounds 20 and 200", f1, f2);
	if (getenv("METALD_NO_RLIMIT")) {
		printf("ctl6: sanitizer helper: memory not checked (ASan quarantine), fds checked\n");
		return;
	}
	CHECK(a2 >= 0 && a1 >= 0 && a2 - a1 <= 1024, "ctl6: RssAnon grew %ld KiB between rounds 20 and 200", a2 - a1);
	CHECK(d2 >= 0 && d1 >= 0 && d2 == d1, "ctl6: VmData %ld -> %ld KiB between rounds 20 and 200", d1, d2);
}

/* ---- the open test hook (xnu-um-metald-open, -DMETALD_TEST_OPEN=1): slot 5's opens fail in turn at each step
   (0 calloc, 1 mmap, 2 engine, 3 decoder), then succeed (4), then succeed after 600 ms (5); idle eviction after 5 ms */
#define CT7_SLOT 5u

static int ct_open_ms(const struct mtld_slot_open *so, double *ms)
{
	uint64_t t0 = now_ns();
	int rc = mtld_slot_open(L, so);
	*ms = ct_ms(t0, now_ns());
	return rc;
}

/* (7a) each failing step during a long buffer: -12 at once, nothing left, the number opens after; then 30 rounds of
   the six steps for fds and memory. (7b) the open vs idle eviction race, looped (no slot open between rounds) */
static void ct_test7(void)
{
	uint8_t *w = ct6_window();
	struct mtld_slot_open s5 = ct6_so(CT7_SLOT), s3 = ct6_so(3);
	pid_t pid = ct_helper_pid();
	long a0 = -1, d0 = -1, a1 = -1, d1 = -1, a2 = -1, d2 = -1;
	int f0 = -1, f1 = -1, f2 = -1;
	ct_proc(pid, &a0, &d0, &f0);
	uint64_t v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	int before = ct_inflight(v);
	int rcs[5];
	double ms[5], worst = 0;
	for (int k = 0; k < 5; k++) {
		rcs[k] = ct_open_ms(&s5, &ms[k]);
		worst = ms[k] > worst ? ms[k] : worst;
	}
	int after = ct_inflight(v);
	int ok = ct_finish(v);
	int rg = 0;
	double hw = -1.0;
	if (!rcs[4]) {
		ct_hello_send(w, CT7_SLOT, &rg);
		hw = ct_hello_wait(w, 5000.0);
	}
	int rc5 = rcs[4] ? -1 : mtld_slot_close(L, CT7_SLOT);
	ct_proc(pid, &a1, &d1, &f1);
	printf("ctl7a: during a long buffer (%s at the first open, %s after the last): calloc / mmap / engine / decoder "
	       "failures rc %d %d %d %d, then the same number rc %d; slowest %.1f ms; HELLO %.1f ms, close rc %d; helper fds "
	       "%d -> %d\n", before ? "running" : "done", after ? "still running" : "done", rcs[0], rcs[1], rcs[2], rcs[3],
	       rcs[4], worst, hw, rc5, f0, f1);
	CHECK(rcs[0] == -12 && rcs[1] == -12 && rcs[2] == -12 && rcs[3] == -12 && rcs[4] == 0 && ok && hw >= 0 &&
	      rc5 == 0, "ctl7a: failure steps rc %d %d %d %d, then %d; buffer %d, HELLO %.1f, close %d", rcs[0], rcs[1],
	      rcs[2], rcs[3], rcs[4], ok, hw, rc5);
	CHECK(before && after && worst < 100.0, "ctl7a: slowest open %.1f ms with the buffer running (want < 100)", worst);
	CHECK(f1 == f0 && f0 >= 0, "ctl7a: helper fds %d -> %d", f0, f1);
	int bad = 0;
	for (int r = 0; r < 30; r++) {   /* the counter is at step 5 (slow) each round */
		if (r == 3)
			ct_proc(pid, &a1, &d1, &f1);
		for (int k = 0; k < 6; k++) {
			ct6_window();
			int rc = mtld_slot_open(L, &s5), want = k == 0 || k == 5 ? 0 : -12;   /* steps 5, 0..4 */
			bad += rc != want;
			if (!rc)
				bad += mtld_slot_close(L, CT7_SLOT) != 0;
		}
	}
	ct_proc(pid, &a2, &d2, &f2);
	printf("ctl7a: 30 rounds of the six steps, %d unexpected; helper RssAnon %ld / %ld KiB, VmData %ld / %ld KiB, fds "
	       "%d / %d (rounds 3, 30)\n", bad, a1, a2, d1, d2, f1, f2);
	CHECK(bad == 0, "ctl7a: %d unexpected results", bad);
	CHECK(f2 == f1 && f1 >= 0, "ctl7a: fds %d -> %d between rounds 3 and 30", f1, f2);
	if (!getenv("METALD_NO_RLIMIT")) {
		CHECK(a2 >= 0 && a1 >= 0 && a2 - a1 <= 1024, "ctl7a: RssAnon grew %ld KiB", a2 - a1);
		CHECK(d2 >= 0 && d1 >= 0 && d2 == d1, "ctl7a: VmData %ld -> %ld KiB", d1, d2);
	}

	/* 7b: no slot open at all (slot 0 closed), so every close starts the 5 ms idle clock; the next open comes 0..10 ms
	   later, before, during or after the eviction. The first batch must be answered each time */
	CHECK(mtld_slot_close(L, 0) == 0, "ctl7b: close slot 0");
	int lost = 0, nfail = 0;
	double hworst = 0;
	uint64_t x = 0x9e3779b97f4a7c15ull, t0 = now_ns();
	for (uint32_t i = 0; i < 300; i++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		usleep((useconds_t)(x % 10000u));
		ct6_window();
		if (mtld_slot_open(L, &s3)) {
			nfail++;
			continue;
		}
		ct_hello_send(w, 3, &rg);
		double t = ct_hello_wait(w, 2000.0);
		lost += t < 0;
		hworst = t > hworst ? t : hworst;
		nfail += mtld_slot_close(L, 3) != 0;
	}
	printf("ctl7b: 300 opens 0..10 ms after the last close (idle eviction after 5 ms) in %.0f ms: %d first batches "
	       "not answered, worst %.1f ms, %d calls failed (the helper's 'idle ... freed' lines count the evictions)\n",
	       ct_ms(t0, now_ns()), lost, hworst, nfail);
	CHECK(lost == 0 && nfail == 0, "ctl7b: %d not answered, %d failed", lost, nfail);
}

/* (8) the end while an open is in progress (step 5: 600 ms on the control thread): SHUTDOWN (lost = 0) or the
   launcher's end of the socket closing (lost = 1). No hang, the helper goes */
struct ct_op { struct mtld_slot_open so; int rc; uint64_t t_ack; };
static void *ct_open_thread(void *a)
{
	struct ct_op *o = a;
	o->rc = mtld_slot_open(L, &o->so);
	o->t_ack = now_ns();
	return NULL;
}

static int ct_test8(int lost)
{
	ct6_window();
	struct ct_op o = { .so = ct6_so(CT7_SLOT) };
	pid_t pid = ct_helper_pid();
	pthread_t th;
	uint64_t t0 = now_ns();
	pthread_create(&th, NULL, ct_open_thread, &o);
	usleep(150 * 1000);
	int ex = -1, closed = 0;
	uint64_t e0 = now_ns(), e1;
	if (!lost) {
		ex = mtld_shutdown(L);
		e1 = now_ns();
		L = NULL;
		pthread_join(th, NULL);
	} else {
		DIR *d = opendir("/proc/self/fd");
		struct dirent *e;
		while (d && (e = readdir(d))) {
			char p[300], lk[64] = "";
			snprintf(p, sizeof(p), "/proc/self/fd/%s", e->d_name);
			ssize_t k = readlink(p, lk, sizeof(lk) - 1);
			if (k > 0 && !strncmp(lk, "socket:", 7) && !shutdown(atoi(e->d_name), SHUT_RDWR))
				closed++;
		}
		if (d)
			closedir(d);
		pthread_join(th, NULL);
		char sp[64], sv[256] = "";
		snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)pid);
		for (int i = 0; i < 400; i++) {
			FILE *f = fopen(sp, "r");
			sv[0] = 0;
			if (f) {
				if (!fgets(sv, sizeof(sv), f))
					sv[0] = 0;
				fclose(f);
			}
			char *q = strrchr(sv, ')');
			if (!f || (q && q[1] == ' ' && q[2] == 'Z'))
				break;
			usleep(50 * 1000);
		}
		e1 = now_ns();
		ex = mtld_shutdown(L);
		L = NULL;
	}
	printf("ctl8: %s %.0f ms into a 600 ms open: the open rc %d after %.0f ms, helper gone after %.0f ms, exit status "
	       "%#x%s\n", lost ? "launcher connection lost" : "SHUTDOWN", ct_ms(t0, e0), o.rc, ct_ms(t0, o.t_ack),
	       ct_ms(e0, e1), ex, lost ? (closed ? "" : " (no socket found)") : "");
	if (lost)
		CHECK(o.rc == -EIO && closed > 0, "ctl8 lost: open rc %d, %d sockets", o.rc, closed);
	else
		CHECK(o.rc == 0 && ex == 0, "ctl8 shutdown: open rc %d, exit %#x", o.rc, ex);
	CHECK(ct_ms(e0, e1) < 15000.0, "ctl8: helper took %.0f ms to go", ct_ms(e0, e1));
	return ex;
}

/* XNU_UM_TEST_CTL=hooks | hookslost, with xnu-um-metald-open: 7a, 7b, then 8 (the end) */
static void ct_hooks(const char *mode)
{
	CHECK(ct_import(0, CT_MEMC, 24ull << 20, 16ull << 20) == 0, "ctl: import C");
	ct_buffers();
	ct_calibrate();
	ct_test7();
	ct_test8(!strcmp(mode, "hookslost"));
}

/* (4) the end with a forwarded message pending: SHUTDOWN (lost = 0) or the launcher's end closing (lost = 1).
   Returns the helper's exit status; no hang is the check (bounded by the launcher's 30 s ACK wait). */
static int ct_test4(int lost)
{
	uint8_t rec[1024];
	int rl;
	if (sp_open(rec, sizeof(rec), &rl))
		return -1;
	CHECK(ct_import(1, CT_MEMC, 24ull << 20, 16ull << 20) == 0 && ct_import(1, CT_MEMZ, 40ull << 20, 4ull << 20) == 0,
	      "ctl4: imports on slot 1");
	ct_buffers();
	uint64_t t0 = now_ns();
	uint64_t v = ct_long_cb(ct_copies, 1);
	usleep(100 * 1000);
	struct ct_rel r = { .slot = 1, .id = CT_MEMZ, .v = v };
	pthread_t th;
	uint64_t r0 = now_ns();
	pthread_create(&th, NULL, ct_rel_thread, &r);
	usleep(50 * 1000);
	pid_t pid = ct_helper_pid();
	int ex = -1;
	uint64_t e0 = now_ns(), e1 = 0;
	if (!lost) {
		ex = mtld_shutdown(L);
		e1 = now_ns();
		L = NULL;
		pthread_join(th, NULL);
	} else {
		int closed = 0;
		DIR *d = opendir("/proc/self/fd");
		struct dirent *e;
		while (d && (e = readdir(d))) {
			char p[300], lk[64] = "";
			snprintf(p, sizeof(p), "/proc/self/fd/%s", e->d_name);
			ssize_t k = readlink(p, lk, sizeof(lk) - 1);
			if (k > 0 && !strncmp(lk, "socket:", 7) && !shutdown(atoi(e->d_name), SHUT_RDWR))
				closed++;
		}
		if (d)
			closedir(d);
		pthread_join(th, NULL);      /* the release: its ACK cannot come; the launcher sees the helper exit */
		char sp[64], sv[256] = "";
		snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)pid);
		for (int i = 0; i < 400; i++) {   /* exited: gone or a zombie */
			FILE *f = fopen(sp, "r");
			sv[0] = 0;
			if (f) {
				if (!fgets(sv, sizeof(sv), f))
					sv[0] = 0;
				fclose(f);
			}
			char *q = strrchr(sv, ')');
			if (!f || (q && q[1] == ' ' && q[2] == 'Z'))
				break;
			usleep(50 * 1000);
		}
		e1 = now_ns();
		ex = mtld_shutdown(L);
		L = NULL;
		printf("ctl4: %d launcher socket(s) shut down with a release pending\n", closed);
	}
	printf("ctl4: %s with a forwarded release pending during a %.0f ms command buffer: helper gone after %.0f ms, exit "
	       "status %#x; the release: rc %d after %.0f ms\n", lost ? "launcher connection lost" : "SHUTDOWN",
	       ct_ms(t0, e1), ct_ms(e0, e1), ex, r.rc, ct_ms(r0, r.t_ack));
	if (lost)
		CHECK(r.rc == -EIO && ex == 0, "ctl4 lost: release rc %d, exit %#x", r.rc, ex);
	else
		CHECK(r.rc == 0 && ex == 0, "ctl4 shutdown: release rc %d, exit %#x", r.rc, ex);
	CHECK(ct_ms(e0, e1) < 15000.0, "ctl4: helper took %.0f ms to go", ct_ms(e0, e1));
	return ex;
}

/* after relwait, slot 0 healthy: tests 1, 2 (and 3, 5 with mode 1) */
/* (9) P-MTL-KA: the close of an idle slot while another slot's long command buffer runs answers at once: the
   teardown waits for its own slot's submits only (fl1 e: 7.45 s and 5.1 s for slots with nothing in flight, behind
   another program's buffers). XNU_UM_METALD_REL_WIDE=1 (the old device-wide wait) makes this case fail */
static void ct_test9(void)
{
	struct umgpu_slot_status *st0 = st;
	const uint64_t v = ct_long_cb(ct_copies, 0);   /* slot 0 */
	usleep(100 * 1000);
	uint8_t rec[1024];
	int rl;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	/* a texture of slot 1 made and destroyed while slot 0's buffer runs: its garbage waits for that buffer (it is
	   stamped with the device's last submit), so it outlives slot 1; it must not go back into slot 1's freed pool
	   when slot 0's buffer ends (ASan: the san run) */
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = 990; tc.type = UMTL_TEX_2D; tc.pixel_format = 260; tc.width = 256; tc.height = 256; tc.depth = 1;
	tc.mip_levels = 1; tc.array_length = 1; tc.sample_count = 1; tc.usage = UMTL_USAGE_RENDER_TARGET;
	tc.storage = UMTL_STORAGE_PRIVATE;
	put(&tc);
	struct umtl_destroy td = { { UMTL_OP_DESTROY, 0, sizeof(td) }, 990, 0 };
	put(&td);
	const int tex_ok = sp_sync(0x7e9) && !st->error;
	CHECK(tex_ok, "ctl9: texture on slot 1 (error %d)", st->error);
	const int running_open = __atomic_load_n(&st0->timeline[0], __ATOMIC_SEQ_CST) < v;
	const uint64_t c0 = now_ns();
	const int rc = mtld_slot_close(L, 1);
	const uint64_t c1 = now_ns();
	const int running_ack = __atomic_load_n(&st0->timeline[0], __ATOMIC_SEQ_CST) < v;
	sp_is_open = 0;   /* closed here, not by sp_close: slot 0's state back */
	st = sp_saved.st; cmd = sp_saved.cmd; resp = sp_saved.resp;
	head = sp_saved.head; resp_tail = sp_saved.resp_tail; resp_sz = sp_saved.resp_sz;
	cur_slot = 0;
	const uint64_t f0 = now_ns();
	const int done = ct_finish(v);
	printf("ctl9: idle slot 1 closed during slot 0's command buffer: rc %d after %.1f ms; slot 0's buffer running at "
	       "the close %d and at its ACK %d, done %.0f ms later (ok %d)\n", rc, ct_ms(c0, c1), running_open, running_ack,
	       ct_ms(f0, now_ns()), done);
	CHECK(rc == 0, "ctl9: close rc %d", rc);
	CHECK(!running_open || running_ack, "ctl9: the close waited for slot 0's command buffer (%.0f ms)", ct_ms(c0, c1));
	CHECK(running_open, "ctl9: slot 0's buffer had ended before the close (not a test of the wait)");
}

/* (10) P-MTL-KA fix 2, XNU_UM_TEST_CTL=bidx (XNU_UM_TEST_CTL_ROUNDS, default 40). prom24 k1 (ed50abae): SIGSEGV in
   uvki_bidx_free after "slot N closed": set-1 garbage of a slot that closed while it waited for another slot's later
   submit reached into the freed slot at the next collect. Each round: slot 1 opens and binds CT10_T sampled textures
   in a compute pass that completes, and makes CT10_S samplers (each takes a set-1 element); slot 0 starts a command
   buffer of about 0.4 s; slot 1 destroys them all (their elements are stamped with slot 0's submit) and closes at
   once (its own work is done, so the close does not wait); slot 0's buffer ends, metald collects. A STATS before the
   first round and after each one: UMTL_TEST_LIVE builds print the live samplers and views, which the run script
   compares with the start (back to it after every round: nothing of the closed slot leaks). Run under ASan. */
#define CT10_T 4
#define CT10_S 4
static struct { struct umgpu_slot_status *st; struct umgpu_ring_hdr *cmd, *resp; uint32_t head, resp_tail, resp_sz; }
	ct_s1;
static void ct_use0(void)   /* slot 1 open: work on slot 0 (slot 1's ring state aside) */
{
	ct_s1.st = st; ct_s1.cmd = cmd; ct_s1.resp = resp;
	ct_s1.head = head; ct_s1.resp_tail = resp_tail; ct_s1.resp_sz = resp_sz;
	st = sp_saved.st; cmd = sp_saved.cmd; resp = sp_saved.resp;
	head = sp_saved.head; resp_tail = sp_saved.resp_tail; resp_sz = sp_saved.resp_sz;
	cur_slot = 0;
}
static void ct_use1(void)   /* back to slot 1 */
{
	sp_saved.st = st; sp_saved.cmd = cmd; sp_saved.resp = resp;
	sp_saved.head = head; sp_saved.resp_tail = resp_tail; sp_saved.resp_sz = resp_sz;
	st = ct_s1.st; cmd = ct_s1.cmd; resp = ct_s1.resp;
	head = ct_s1.head; resp_tail = ct_s1.resp_tail; resp_sz = ct_s1.resp_sz;
	cur_slot = 1;
}

static void ct_test10(void)
{
	const char *re = getenv("XNU_UM_TEST_CTL_ROUNDS");
	const int rounds = re && atoi(re) > 0 ? atoi(re) : 40;
	const uint32_t n = ct_copies / 6 < 8 ? 8 : ct_copies / 6;
	const uint32_t gen0 = mtld_generation(L);
	struct mtld_stats_reply sr;
	printf("ctl10: start\n");
	fflush(stdout);
	CHECK(mtld_stats(L, &sr) == 0, "ctl10: stats at the start");
	int eff = 0, bad = 0;
	uint32_t hnd = 12000;
	for (int r = 0; r < rounds && !bad; r++) {
		uint8_t rec[1024];
		int rl;
		if (sp_open(rec, sizeof(rec), &rl)) {
			bad = 1;
			break;
		}
		uint32_t tex[CT10_T], smp[CT10_S];
		for (int i = 0; i < CT10_T; i++) {
			tex[i] = hnd++;
			pf_tex(tex[i], 70, 16, 16, UMTL_USAGE_SHADER_READ);
		}
		for (int i = 0; i < CT10_S; i++) {
			struct umtl_sampler_create sc;
			memset(&sc, 0, sizeof(sc));
			sc.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(sc) };
			sc.handle = smp[i] = hnd++;
			sc.max_anisotropy = 1;
			sc.normalized = 1;
			sc.min_filter = (uint8_t)(i & 1);
			sc.lod_max = 1000.0f;
			put(&sc);
		}
		const uint64_t v1 = __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) + 1;
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, ct_cbid++, 0 };
		put(&cb);
		struct umgpu_rec_hdr cbg = { UMTL_OP_COMPUTE_BEGIN, 0, 8 };
		put(&cbg);
		for (int i = 0; i < CT10_T; i++) {   /* the first binding makes the texture's set-1 element and view */
			struct umtl_set_texture stx = { { UMTL_OP_SET_TEXTURE, 0, sizeof(stx) }, UMTL_STAGE_COMPUTE,
			                                (uint32_t)i, tex[i], 0 };
			put(&stx);
		}
		struct umgpu_rec_hdr ce = { UMTL_OP_COMPUTE_END, 0, 8 };
		put(&ce);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, cb.cb, 0, v1 };
		put(&cm);
		kick();
		uint64_t w = 0;
		const int ok1 = wait_fence(0, v1, &w) && !st->error;
		CHECK(ok1, "ctl10 round %d: slot 1's binding buffer (error %d op %#x)", r, st->error, st->error_op);
		ct_use0();
		const uint64_t v = ct_long_cb(n, 0);
		ct_use1();
		for (int i = 0; i < CT10_T; i++) {
			struct umtl_destroy td = { { UMTL_OP_DESTROY, 0, sizeof(td) }, tex[i], 0 };
			put(&td);
		}
		for (int i = 0; i < CT10_S; i++) {
			struct umtl_destroy td = { { UMTL_OP_DESTROY, 0, sizeof(td) }, smp[i], 0 };
			put(&td);
		}
		const int ok2 = sp_sync(0x7ea) && !st->error;
		CHECK(ok2, "ctl10 round %d: destroys on slot 1 (error %d)", r, st->error);
		const int running = ct_inflight_on(sp_saved.st, v);
		const int rc = mtld_slot_close(L, 1);
		const int running_ack = ct_inflight_on(sp_saved.st, v);
		sp_is_open = 0;   /* closed here: slot 0's state back */
		st = sp_saved.st; cmd = sp_saved.cmd; resp = sp_saved.resp;
		head = sp_saved.head; resp_tail = sp_saved.resp_tail; resp_sz = sp_saved.resp_sz;
		cur_slot = 0;
		const int done = ct_finish(v);
		usleep(20 * 1000);   /* the main loop collects on the completion */
		const int rs = mtld_stats(L, &sr);
		fflush(stdout);
		eff += running && running_ack;
		const int gen_ok = mtld_generation(L) == gen0;
		CHECK(rc == 0 && done && rs == 0 && gen_ok && !st->error,
		      "ctl10 round %d: close rc %d, slot 0's buffer done %d, stats rc %d, helper generation %u (start %u), "
		      "slot 0 error %d", r, rc, done, rs, mtld_generation(L), gen0, st->error);
		bad = !(rc == 0 && done && rs == 0 && gen_ok && !st->error && ok1 && ok2);
		printf("ctl10: round %d: slot 1 closed with set-1 garbage pending (slot 0's buffer running at the close %d, "
		       "at its ACK %d)%s\n", r, running, running_ack, bad ? ": FAILED" : "");
	}
	printf("ctl10: %d rounds, %d with slot 0's buffer running across the close (the case of the crash)\n",
	       rounds, eff);
	CHECK(!bad && eff >= rounds / 2, "ctl10: %d of %d rounds tested the case", eff, rounds);
	printf("ctl10: end\n");
}

/* (r) P-MTL-KA, XNU_UM_TEST_CTL=refuse with xnu-um-metald-refuse: packet 2 of a 3-packet import is refused (as metald's
   order guard does). The import fails, and only after the packets before it were released: nothing of it stays
   mapped (stats), a buffer naming the id fails the slot cleanly (the decoder resolves no
   memory by it: ERANGE, UMTL_E_MEM, before any Vulkan object; the helper goes on), its release answers
   ENOENT, and the id imports again, works and releases. On spare slot 1. */
#define CT_MEMR 0x800000a1u     /* [52M, 52M + 600 pages): 3 packets */
static int ct_import_r(uint32_t slot)
{
	static struct mtld_seg segs[600];
	for (uint32_t k = 0; k < 600; k++)
		segs[k] = (struct mtld_seg){ (52ull << 20) + (uint64_t)k * 4096u, 4096u };
	return mtld_mem_import(L, slot, CT_MEMR, MTLD_MEMF_COHERENT, segs, 600);
}
static uint64_t ct_mapped(void)
{
	struct mtld_stats_reply sr;
	return mtld_stats(L, &sr) == 0 ? sr.mapped_bytes : ~0ull;
}
static void ct_refuse(void)
{
	CHECK(600 > 2 * MTLD_MAX_SEGS && 600 <= 3 * MTLD_MAX_SEGS, "ctlr: 600 segments are 3 packets");
	uint8_t rec[1024];
	int rl;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	const uint64_t m0 = ct_mapped();
	const uint64_t t0 = now_ns();
	const int rc = ct_import_r(1);
	const double ms = ct_ms(t0, now_ns());
	const uint64_t m1 = ct_mapped();
	struct umtl_buffer_create bc = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(bc) }, 980, CT_MEMR, 0, 600u * 4096u,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&bc);
	const int answered = sp_sync(0x7e1);
	const int use_err = st->error, use_errno = got_err ? last_err.err : 0;   /* ERANGE, UMTL_E_MEM: resolve() finds none */
	const int alive = ct_mapped() != ~0ull;
	const int rel = mtld_mem_release(L, 1, CT_MEMR);
	printf("ctlr: import with packet 2 of 3 refused: rc %d after %.1f ms; mapped bytes %llu -> %llu; a buffer on it: "
	       "slot error %d (errno %d, answered %d), helper answers %d; its release rc %d\n", rc, ms,
	       (unsigned long long)m0, (unsigned long long)m1, use_err, use_errno, answered, alive, rel);
	CHECK(rc == -EBUSY, "ctlr: import rc %d", rc);
	CHECK(m0 != ~0ull && m1 == m0, "ctlr: mapped bytes %llu -> %llu (packet 1 left mapped)", (unsigned long long)m0,
	      (unsigned long long)m1);
	CHECK(use_err && use_errno == -34 && last_err.detail == UMTL_E_MEM, "ctlr: use of the failed id: slot error %d, "
	      "errno %d, detail %u (the decoder resolves no memory by that id)", use_err, use_errno, last_err.detail);
	CHECK(alive, "ctlr: the helper answers after the use");
	CHECK(rel == -2, "ctlr: release of the failed id: %d", rel);
	/* the slot failed (as a guest naming an unknown id makes it fail): a new one, the id again */
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	const int rc2 = ct_import_r(1);
	const uint64_t m2 = ct_mapped();
	bc.handle = 981;
	put(&bc);
	const int ok2 = sp_sync(0x7e2);
	const int err2 = st->error;
	struct umtl_destroy d = { { UMTL_OP_DESTROY, 0, sizeof(d) }, 981, 0 };
	put(&d);
	const int ok3 = sp_sync(0x7e3);
	const int rel2 = mtld_mem_release(L, 1, CT_MEMR);
	const uint64_t m3 = ct_mapped();
	printf("ctlr: the id again: import rc %d, mapped %llu (+%llu), a buffer on it: answered %d, slot error %d; "
	       "release rc %d, mapped %llu\n", rc2, (unsigned long long)m2, (unsigned long long)(m2 - m0), ok2, err2, rel2,
	       (unsigned long long)m3);
	CHECK(rc2 == 0 && m2 == m0 + 600ull * 4096u, "ctlr: reimport rc %d, mapped +%llu", rc2,
	      (unsigned long long)(m2 - m0));
	CHECK(ok2 && ok3 && !err2, "ctlr: buffer on the reimported id: %d %d error %d", ok2, ok3, err2);
	CHECK(rel2 == 0 && m3 == m0, "ctlr: release rc %d, mapped %llu", rel2, (unsigned long long)m3);
	sp_close();
	const int ex = mtld_shutdown(L);
	L = NULL;
	CHECK(ex == 0, "ctlr: helper exit status %#x", ex);
}

static void ctl_tests(const char *mode)
{
	if (!strcmp(mode, "refuse")) {   /* xnu-um-metald-refuse only */
		ct_refuse();
		return;
	}
	const char *ex = getenv("XNU_UM_TEST_CTL_EXPECT");
	ct_single = ex && !strcmp(ex, "single");
	CHECK(ct_import(0, CT_MEMC, 24ull << 20, 16ull << 20) == 0, "ctl: import C");
	ct_buffers();
	ct_calibrate();
	if (!strcmp(mode, "bidx")) {   /* (10) alone, many rounds */
		ct_test10();
		ct_buffers_drop();
		CHECK(mtld_mem_release(L, 0, CT_MEMC) == 0, "ctl10: release C");
		return;
	}
	ct_test1();
	if (strcmp(mode, "lost")) {
		ct_test2();
		ct_buffers_drop();
		CHECK(mtld_mem_release(L, 0, CT_MEMZ) == 0, "ctl: release Z");
		CHECK(mtld_mem_release(L, 0, CT_MEMC) == 0, "ctl: release C");
		ct_test3();
		ct_test5();
		ct_buffers();
		CHECK(ct_import(0, CT_MEMC, 24ull << 20, 16ull << 20) == 0, "ctl6: import C");
		ct_test6();
		ct_test9();
		ct_buffers_drop();
		CHECK(mtld_mem_release(L, 0, CT_MEMC) == 0, "ctl6: release C");
	} else {
		ct_buffers_drop();
		CHECK(mtld_mem_release(L, 0, CT_MEMD) == 0 && mtld_mem_release(L, 0, CT_MEMZ) == 0 &&
		      mtld_mem_release(L, 0, CT_MEMC) == 0, "ctl: releases");
	}
}
