/*
 * End-to-end host test of xnu-um-metald on the host Vulkan device (lavapipe here): this program is both the
 * launcher (spawn, CONFIG, SLOT_OPEN, MEM_IMPORT ...) and a fake guest producing UMTL records into a slot ring in a
 * memfd "guest RAM", exactly as the bundle will (doorbell only if consumer_sleeping, wait on timeline + irq).
 * Checks pixels and memory, and prints per-frame overhead: doorbells, guest wait time, bytes copied.
 *
 *   test_metald <path to xnu-um-metald> [frames]     (XNU_UM_TEST_REQUIRE_NS=1: fail without namespaces)
 *   XNU_UM_TEST_METALLIB=<SkyLightShaders.air64.metallib>: also draw a triangle with SimpleColorVertex/Fragment
 *   (M3: AIR -> SPIR-V through the translator in $XNU_UM_M2V_DIR) and check its pixels; XNU_UM_TEST_PPM=<file>
 *   writes the last frame.
 *   XNU_UM_TEST_KERNEL_LIB=<MPSImage default.metallib>: also run the kernel clear_histogram_buffer (0.5 compute) and
 *   check the buffer it writes; XNU_UM_TEST_KERNEL_LIB2=<MPSCore default.metallib>: also copy_uint (textures).
 *   With XNU_UM_TEST_KERNEL_LIB also (h8) MPSImageMath_Arithmetic_uint with 241 indexed function constants, two of
 *   them its own (VideoToolbox's VTMetalTransfer sends that many).
 *   XNU_UM_TEST_LINK_LIB=<RenderBox default.metallib>: also (0.6) a render pipeline linking a custom_fn function,
 *   and (h9) RenderBox's path_exterior and path_interior filling a rounded rect (restart-separated strips).
 *   XNU_UM_TEST_STITCH_DIR=<CoreImage.framework/Versions/A/Resources>: also (0.7) a stitched library over
 *   ci_stdlib_stitchable.metallib (a Core Image style kernel) and the texture it writes, checked on the CPU.
 *   XNU_UM_TEST_TRIM=<age ms> (h10, with XNU_UM_TEST_METALLIB; the helper run with XNU_UM_METALD_PSO_AGE_MS the same):
 *   instead of the triangle, build 34 pipelines, drop them with the slot open, and check that the cap (32 unused)
 *   and then the age free them and that they come back from the disk cache.
 *   XNU_UM_TEST_EXPECT_SEED=1 (h10): the first pipeline must come from the read-only seed ($XNU_UM_METAL_SEED).
 *   XNU_UM_TEST_INT_LIB (h12): AIR bitcode of tests/int_rt.ll (make e2e builds it): integer-format pipelines.
 * The helper is spawned and sandboxed by the runtime's own code (host/runtime/helper.c + sandbox.c), as in a VM.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "../umtl_launch.h"
#include "../../../../drivers/UMMetal/wire/umtl.h"

#define RAM_SIZE   (64ull << 20)
#define WIN_OFF    (1ull << 20)
#define CMD_OFF    16384u
#define CMD_SIZE   (512u * 1024)
#define RESP_OFF   (CMD_OFF + 16384u + CMD_SIZE)     /* = 557056, like the gpu backend's geometry */
#define RESP_SIZE  (64u * 1024)
#define WIN_LEN    (RESP_OFF + 16384u + RESP_SIZE)
#define MEM_ID     0x80000001u
#define SEG_A      (16ull << 20)   /* object bytes [0, 2M) */
#define SEG_B      (8ull << 20)    /* object bytes [2M, 4M): out of order on purpose */

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t *ram;
static struct mtld_launcher *L;
static struct umgpu_slot_status *st;
static struct umgpu_ring_hdr *cmd, *resp;
static uint32_t head, resp_tail, resp_sz = RESP_SIZE;   /* resp_sz: h13, the spare slot's ring is smaller */
static uint64_t guest_doorbells;
static int girq = -1;            /* the guest's irq line: what the launcher's on_irq raises */
static uint64_t irq_bits;

void um_log(const char *fmt, ...);   /* runtime/helper.c logs through this (runtime.h) */
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "xnu-um: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

/* runtime side of an irq: OR into irq_slots and raise the line (here: a counter and an eventfd) */
static void on_irq(void *ctx, uint64_t bits)
{
	(void)ctx;
	__atomic_fetch_or(&irq_bits, bits, __ATOMIC_SEQ_CST);
	uint64_t one = 1;
	if (write(girq, &one, 8) < 0) { /* saturated */ }
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint8_t *obj(uint64_t off)   /* host view of memory-object offset off (as the guest sees its buffer) */
{
	return ram + (off < (2u << 20) ? SEG_A + off : SEG_B + off - (2u << 20));
}

static void put(const void *rec)
{
	struct umgpu_rec_hdr h;
	memcpy(&h, rec, 8);
	uint8_t *data = (uint8_t *)cmd + 256;
	for (;;) {
		uint32_t tail = __atomic_load_n(&cmd->tail, __ATOMIC_ACQUIRE);
		uint32_t off = head & (CMD_SIZE - 1), pad = off + h.size > CMD_SIZE ? CMD_SIZE - off : 0;
		if (CMD_SIZE - (head - tail) >= pad + h.size) {
			if (pad) {
				struct umgpu_rec_hdr p = { UMGPU_OP_PAD, 0, pad };
				memcpy(data + off, &p, 8);
				head += pad;
				off = 0;
			}
			memcpy(data + off, rec, h.size);
			head += h.size;
			return;
		}
		usleep(10);   /* ring full: the helper drains it */
	}
}

static uint32_t cur_slot;        /* h12: the slot put/kick/wait_fence work on (1: the refusal test's) */
static void kick(void)
{
	__atomic_store_n(&cmd->head, head, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&cmd->consumer_sleeping, __ATOMIC_SEQ_CST)) {
		mtld_doorbell(L, cur_slot);
		guest_doorbells++;
	}
}

/* what kUMGPUMethodWaitTimeline does: waiters++, recheck, sleep on the irq */
static int wait_fence(uint32_t idx, uint64_t v, uint64_t *waited_ns)
{
	uint64_t t0 = now_ns();
	__atomic_add_fetch(&st->waiters, 1, __ATOMIC_SEQ_CST);
	int ok = 1;
	while (__atomic_load_n(&st->timeline[idx], __ATOMIC_SEQ_CST) < v && !st->error) {
		struct pollfd p = { girq, POLLIN, 0 };
		if (poll(&p, 1, 5000) <= 0) {
			ok = 0;
			break;
		}
		uint64_t c;
		if (read(girq, &c, 8) < 0) { /* raced with another reader */ }
		__atomic_exchange_n(&irq_bits, 0, __ATOMIC_SEQ_CST);
	}
	__atomic_sub_fetch(&st->waiters, 1, __ATOMIC_SEQ_CST);
	*waited_ns += now_ns() - t0;
	return ok && !st->error;
}

static int read_resp(void *out, uint32_t cap)
{
	uint8_t *data = (uint8_t *)resp + 256;
	for (;;) {
		uint32_t h = __atomic_load_n(&resp->head, __ATOMIC_ACQUIRE);
		if (h == resp_tail)
			return 0;
		struct umgpu_rec_hdr r;
		memcpy(&r, data + (resp_tail & (resp_sz - 1)), 8);
		if (r.op == UMGPU_OP_PAD) {
			resp_tail += r.size;
			continue;
		}
		memcpy(out, data + (resp_tail & (resp_sz - 1)), r.size < cap ? r.size : cap);
		resp_tail += r.size;
		__atomic_store_n(&resp->tail, resp_tail, __ATOMIC_RELEASE);
		return (int)r.size;
	}
}

static void stats_query(uint32_t cookie, struct umtl_stats *out)
{
	struct umtl_stats_query q = { { UMTL_OP_STATS_QUERY, 0, sizeof(q) }, cookie, 0 };
	put(&q);
	kick();
	struct umtl_resp_stats rs;
	uint64_t t0 = now_ns();
	memset(out, 0, sizeof(*out));
	while (now_ns() - t0 < 5000000000ull) {
		if (read_resp(&rs, sizeof(rs)) && rs.h.op == UMTL_RESP_STATS && rs.cookie == cookie) {
			*out = rs.s;
			return;
		}
		usleep(50);
	}
	CHECK(0, "no STATS response");
}


/* ------------------------------------------------------------------ M3: a triangle through AIR -> SPIR-V */
static void put_fn(uint32_t handle, uint32_t lib, const char *name)
{
	uint8_t rec[8 + 16 + 264];
	memset(rec, 0, sizeof(rec));
	uint32_t nl = (uint32_t)strlen(name), sz = (uint32_t)((sizeof(struct umtl_function_create) + nl + 7) & ~7u);
	struct umtl_function_create f = { { UMTL_OP_FUNCTION_CREATE, 0, sz }, handle, lib, nl, 0, 0 };
	memcpy(rec, &f, sizeof(f));
	memcpy(rec + sizeof(f), name, nl);
	put(rec);
}

/* the PSO answer with this cookie; *stats_seen (if given) is set when a STATS answer with stats_cookie came first */
/* h15: answers come in completion order (several pipeline workers), like the guest's mailbox: one for another
   cookie is kept until it is asked for */
#define PSO_STASH 32
static struct umtl_resp_pso pso_stash[PSO_STASH];
static int pso_nstash;

static int wait_pso2(uint32_t cookie, struct umtl_resp_pso *out, uint32_t stats_cookie, int *stats_seen)
{
	for (int i = 0; i < pso_nstash; i++)
		if (pso_stash[i].cookie == cookie) {
			*out = pso_stash[i];
			pso_stash[i] = pso_stash[--pso_nstash];
			return 1;
		}
	uint64_t t0 = now_ns();
	uint8_t buf[512];
	while (now_ns() - t0 < 60000000000ull) {
		int n = read_resp(buf, sizeof(buf));
		if (n > 0) {
			struct umgpu_rec_hdr h;
			memcpy(&h, buf, 8);
			if (h.op == UMTL_RESP_PSO) {
				memcpy(out, buf, sizeof(*out));
				if (out->cookie == cookie)
					return 1;
				if (pso_nstash < PSO_STASH)
					pso_stash[pso_nstash++] = *out;
			} else if (h.op == UMTL_RESP_STATS && stats_seen) {
				uint32_t c;
				memcpy(&c, buf + 8, 4);
				if (c == stats_cookie)
					*stats_seen = 1;
			}
			continue;
		}
		if (st->error)
			return 0;
		usleep(100);
	}
	return 0;
}

static int wait_pso(uint32_t cookie, struct umtl_resp_pso *out) { return wait_pso2(cookie, out, 0, NULL); }

static void pso_rec(struct umtl_render_pso_create *pc, uint32_t handle, uint32_t cookie)
{
	memset(pc, 0, sizeof(*pc));
	pc->h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_PSO_CREATE, 0, sizeof(*pc) };
	pc->handle = handle;
	pc->cookie = cookie;
	pc->vertex_fn = 11;
	pc->fragment_fn = 12;
	pc->ncolor = 1;
	pc->color[0].pixel_format = 80;          /* BGRA8Unorm */
	pc->color[0].write_mask = 0xf;
	pc->sample_count = 1;
	pc->flags = UMTL_PSO_VERTEX_DESC;
	pc->nlayouts = 1;
	pc->layout[0] = (struct umtl_vtx_layout){ 0, 32, 1, 1 };          /* buffer 0, stride 32, PerVertex */
	pc->nattrs = 2;
	pc->attr[0] = (struct umtl_vtx_attr){ 0, 31, 0, 0 };              /* color: Float4 @0 */
	pc->attr[1] = (struct umtl_vtx_attr){ 1, 29, 16, 0 };             /* position: Float2 @16 */
}

/* expected BGRA of pixel (x, y) of the 256x256 target for the triangle shifted by tx; -1: on an edge (not checked) */
static int expect_px(int x, int y, float tx, uint8_t out[4])
{
	float px = (x + 0.5f) / 128.0f - 1.0f, py = 1.0f - (y + 0.5f) / 128.0f;
	const float ax = -0.5f + tx, ay = -0.5f, bx = 0.5f + tx, by = -0.5f, cx = tx, cy = 0.5f;
	float den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
	float l0 = ((by - cy) * (px - cx) + (cx - bx) * (py - cy)) / den;
	float l1 = ((cy - ay) * (px - cx) + (ax - cx) * (py - cy)) / den;
	float l2 = 1.0f - l0 - l1;
	float m = l0 < l1 ? (l0 < l2 ? l0 : l2) : (l1 < l2 ? l1 : l2);
	if (m > -0.02f && m < 0.02f)
		return -1;
	if (m < 0) {
		out[0] = out[1] = out[2] = 0;
		out[3] = 255;
		return 0;
	}
	out[0] = (uint8_t)(l2 * 255.0f + 0.5f);   /* B: vertex 2 is blue */
	out[1] = (uint8_t)(l1 * 255.0f + 0.5f);   /* G */
	out[2] = (uint8_t)(l0 * 255.0f + 0.5f);   /* R */
	out[3] = 255;
	return 1;
}

static void textured(int frames);
static void trim_test(const char *metallib, int age_ms);
static void depth_stencil(int frames);
static void compute(const char *lib, const char *lib2);
static void fconsts(const char *lib);
static void linked(const char *lib);
static void rbpath(const char *lib);
static void stitched(const char *dir);
/* ------------------------------------------------------------------ h10: unused pipelines freed with the slot open */
#define TRIM_N 34u                   /* more than metald's PSO_MAX_UNREF (32) */

static void trim_pso(uint32_t k, uint32_t handle)
{
	struct umtl_render_pso_create pc;
	pso_rec(&pc, handle, handle);
	pc.color[0].write_mask = (uint8_t)(k & 15);   /* distinct pipelines, one translation (the mask is not its key) */
	pc.color[0].blend = (uint8_t)((k >> 4) & 1);
	if (k >= 32)
		pc.color[0].pixel_format = 70;            /* RGBA8Unorm: another translation */
	put(&pc);
}

/* the answers for cookies [c0, c0 + n), in any order */
static int trim_wait(uint32_t c0, uint32_t n, struct umtl_resp_pso *out)
{
	uint32_t got = 0;
	uint8_t seen[TRIM_N];
	memset(seen, 0, sizeof(seen));
	uint8_t buf[512];
	uint64_t t0 = now_ns();
	while (got < n && now_ns() - t0 < 60000000000ull && !st->error) {
		int r = read_resp(buf, sizeof(buf));
		if (r <= 0) {
			usleep(100);
			continue;
		}
		struct umtl_resp_pso rp;
		memcpy(&rp, buf, sizeof(rp));
		if (rp.h.op != UMTL_RESP_PSO || rp.cookie < c0 || rp.cookie - c0 >= n || seen[rp.cookie - c0])
			continue;
		seen[rp.cookie - c0] = 1;
		out[rp.cookie - c0] = rp;
		got++;
	}
	return got == n;
}

static void trim_drop(uint32_t h0, uint32_t n, uint32_t cb)
{
	for (uint32_t k = 0; k < n; k++) {
		struct umtl_destroy d = { { UMTL_OP_DESTROY, 0, sizeof(d) }, h0 + k, 0 };
		put(&d);
	}
	/* an empty command buffer behind them: its completion is what lets the helper collect the dropped objects */
	struct umtl_cb_begin b = { { UMTL_OP_CB_BEGIN, 0, sizeof(b) }, cb, 0 };
	put(&b);
	struct umtl_cb_commit c = { { UMTL_OP_CB_COMMIT, 0, sizeof(c) }, cb, 2, cb };
	put(&c);
	kick();
	uint64_t w = 0;
	CHECK(wait_fence(2, cb, &w), "trim: fence after the drop");
}

static void trim_test(const char *metallib, int age_ms)
{
	FILE *f = fopen(metallib, "rb");
	CHECK(f != NULL, "open %s", metallib);
	if (!f)
		return;
	uint8_t *lib = obj(1u << 20);
	size_t len = fread(lib, 1, 1u << 20, f);
	fclose(f);
	struct umtl_library_create lc = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc) }, 10, MEM_ID, 1u << 20, len };
	put(&lc);
	put_fn(11, 10, "SimpleColorVertex");
	put_fn(12, 10, "SimpleColorFragment");
	static struct umtl_resp_pso r[TRIM_N];
	/* 1: TRIM_N pipelines, k = 0 first: after the drop the least recently used are k = 0, 1 */
	for (uint32_t k = 0; k < TRIM_N; k++) {
		trim_pso(k, 300 + k);
		if (k < 2) {             /* answered before the next request: a defined LRU order */
			kick();
			CHECK(trim_wait(300 + k, 1, &r[k]), "trim: pipeline %u", k);
		}
	}
	kick();
	int ok = trim_wait(302, TRIM_N - 2, r + 2);
	CHECK(ok, "trim: %u pipelines answered", TRIM_N);
	uint32_t bad = 0;
	for (uint32_t k = 0; k < TRIM_N && ok; k++)
		bad += r[k].status != 0 || r[k].cached == 1;
	CHECK(ok && !bad, "trim: %u of %u pipelines failed or were already in memory", bad, TRIM_N);
	/* 2: drop them all (slot open): the cap frees the two least recently used at once, the rest stay for now */
	trim_drop(300, TRIM_N, 31001);
	usleep(300 * 1000);
	trim_pso(0, 400);
	trim_pso(1, 401);
	trim_pso(TRIM_N - 1, 402);
	kick();
	ok = trim_wait(400, 3, r);
	CHECK(ok && r[0].status == 0 && r[0].cached == 2 && r[1].status == 0 && r[1].cached == 2,
	      "trim: beyond the cap of 32 unused, the 2 least recently used come back from disk: cached %u %u", r[0].cached,
	      r[1].cached);
	CHECK(ok && r[2].status == 0 && r[2].cached == 1, "trim: an unused pipeline younger than %d ms stays: cached %u",
	      age_ms, r[2].cached);
	printf("trim (cap): rebuilt from disk in %.2f and %.2f ms; kept one answered from memory\n",
	       r[0].translate_ns / 1e6, r[1].translate_ns / 1e6);
	trim_drop(400, 3, 31002);
	/* 3: past the age every unused one is freed, the slot still open; the next request rebuilds from disk (k = 2, 3
	   went beyond the cap again when the three above were dropped: ask for k = 4 .. 7, which only the age frees) */
	usleep((useconds_t)(age_ms + 1500) * 1000);
	for (uint32_t k = 0; k < 4; k++)
		trim_pso(k + 4, 410 + k);
	trim_pso(TRIM_N - 1, 414);
	kick();
	ok = trim_wait(410, 5, r);
	bad = 0;
	double ms = 0;
	for (uint32_t k = 0; k < 5 && ok; k++) {
		bad += r[k].status != 0 || r[k].cached != 2;
		ms += r[k].translate_ns / 1e6;
	}
	CHECK(ok && !bad, "trim: after %d ms unused, %u of 5 pipelines were not rebuilt from disk", age_ms, bad);
	printf("trim (age %d ms): 5 pipelines rebuilt from disk, %.2f ms each on average\n", age_ms, ms / 5);
	trim_drop(410, 5, 31003);
}

static void triangle(const char *metallib, int frames)
{
	FILE *f = fopen(metallib, "rb");
	CHECK(f != NULL, "open %s", metallib);
	if (!f)
		return;
	uint8_t *lib = obj(1u << 20);              /* library bytes at object offset 1 MiB (read in place, not kept) */
	size_t len = fread(lib, 1, 1u << 20, f);
	fclose(f);
	CHECK(len > 0 && len < (1u << 20), "metallib size %zu", len);
	struct umtl_stats s0;
	stats_query(3, &s0);
	struct umtl_library_create lc = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc) }, 10, MEM_ID, 1u << 20, len };
	put(&lc);
	put_fn(11, 10, "SimpleColorVertex");
	put_fn(12, 10, "SimpleColorFragment");
	struct umtl_render_pso_create pc;
	pso_rec(&pc, 13, 77);
	put(&pc);
	/* asynchronous pipelines: a STATS query right behind the new pipeline is answered before it (the helper's main
	   thread goes on with the ring while the worker translates and builds) */
	struct umtl_stats_query sq = { { UMTL_OP_STATS_QUERY, 0, sizeof(sq) }, 9, 0 };
	put(&sq);
	uint64_t tp = now_ns();
	kick();
	struct umtl_resp_pso rp;
	int stats_first = 0;
	int got = wait_pso2(77, &rp, 9, &stats_first);
	tp = now_ns() - tp;
	CHECK(got && rp.status == 0, "pipeline: got %d status %d: %.200s", got, got ? rp.status : 0, got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("triangle pipeline: %.2f ms round trip, %.2f ms host translate+build (cached %u%s), stats answered %s: "
	       "%s\n", tp / 1e6, rp.translate_ns / 1e6, rp.cached, rp.cached == 2 ? ": disk cache" : "",
	       stats_first ? "first (async)" : "after it", rp.msg);
	CHECK(stats_first, "the STATS query behind a new pipeline waited for the pipeline (not asynchronous)");
	const char *exp = getenv("XNU_UM_TEST_EXPECT_CACHE");   /* 0: translated now, 2: from the disk cache */
	if (exp && *exp)
		CHECK(rp.cached == (uint32_t)atoi(exp), "first pipeline cached %u, expected %s", rp.cached, exp);
	const char *es = getenv("XNU_UM_TEST_EXPECT_SEED");
	if (es && *es == '1')
		CHECK(rp.cached == 2 && strstr(rp.msg, "ok (seed "), "first pipeline not from the seed: cached %u: %.120s",
		      rp.cached, rp.msg);
	/* the same descriptor again: the per-VM cache answers */
	pso_rec(&pc, 15, 78);
	put(&pc);
	kick();
	got = wait_pso(78, &rp);
	CHECK(got && rp.status == 0 && rp.cached == 1, "cached pipeline: got %d status %d cached %u", got,
	      got ? rp.status : 0, got ? rp.cached : 0);
	/* vertex buffer: object offset 3.5 MiB */
	struct umtl_buffer_create vb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(vb) }, 14, MEM_ID, (3u << 20) + (512u << 10), 4096,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&vb);
	float *v = (float *)(void *)obj((3u << 20) + (512u << 10));
	const float verts[3][8] = { { 1, 0, 0, 1, -0.5f, -0.5f, 0, 0 }, { 0, 1, 0, 1, 0.5f, -0.5f, 0, 0 },
	                            { 0, 0, 1, 1, 0.0f, 0.5f, 0, 0 } };
	memcpy(v, verts, sizeof(verts));
	uint64_t wait_ns = 0, t0 = now_ns();
	int bad = 0, checked = 0;
	float tx = 0;
	for (int fr = 0; fr < frames; fr++) {
		tx = (float)((fr % 9) - 4) / 32.0f;
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 20000u + (uint32_t)fr, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 1;
		rb.color[0] = (struct umtl_color_att){ 2, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 1 } };
		put(&rb);
		struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, fr & 1 ? 15 : 13, 0 };
		put(&sp);
		struct umtl_set_buffer sb = { { UMTL_OP_SET_BUFFER, 0, sizeof(sb) }, UMTL_STAGE_VERTEX, 0, 14, 0, 0 };
		put(&sb);
		struct { struct umtl_set_bytes h; float m[16]; } sy;
		memset(&sy, 0, sizeof(sy));
		sy.h = (struct umtl_set_bytes){ { UMTL_OP_SET_BYTES, 0, sizeof(sy) }, UMTL_STAGE_VERTEX, 1, 64, 0 };
		sy.m[0] = 1; sy.m[5] = 1; sy.m[10] = 1; sy.m[15] = 1; sy.m[12] = tx;   /* column-major, column 3 = (tx,0,0,1) */
		put(&sy);
		struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE, 0, 3, 1, 0, 0 };
		put(&dr);
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		struct umtl_copy_tex_buf ct;
		memset(&ct, 0, sizeof(ct));
		ct.h = (struct umgpu_rec_hdr){ UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(ct) };
		ct.texture = 2; ct.buffer = 1; ct.w = 256; ct.hgt = 256; ct.d = 1; ct.bytes_per_row = 1024;
		put(&ct);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 20000u + (uint32_t)fr, 1, (uint64_t)fr + 1 };
		put(&cm);
		kick();
		if (!wait_fence(1, (uint64_t)fr + 1, &wait_ns)) {
			CHECK(0, "triangle frame %d: fence wait failed (error %d op %#x)", fr, st->error, st->error_op);
			return;
		}
		const uint8_t *px = obj(0);
		for (int y = 0; y < 256; y += 3)
			for (int x = 0; x < 256; x += 3) {
				uint8_t e[4];
				if (expect_px(x, y, tx, e) < 0)
					continue;
				checked++;
				const uint8_t *p = px + 4 * (y * 256 + x);
				for (int c = 0; c < 4; c++)
					if (abs((int)p[c] - (int)e[c]) > 3) {
						if (bad < 4)
							printf("  frame %d px (%d,%d): got %u,%u,%u,%u want %u,%u,%u,%u\n", fr, x, y, p[0], p[1],
							       p[2], p[3], e[0], e[1], e[2], e[3]);
						bad++;
						break;
					}
			}
	}
	uint64_t t_total = now_ns() - t0;
	CHECK(bad == 0 && checked > 0, "triangle pixels: %d of %d wrong", bad, checked);
	const char *ppm = getenv("XNU_UM_TEST_PPM");
	if (ppm && *ppm) {
		FILE *o = fopen(ppm, "wb");
		if (o) {
			fprintf(o, "P6\n256 256\n255\n");
			const uint8_t *px = obj(0);
			for (int i = 0; i < 256 * 256; i++) {
				uint8_t rgb[3] = { px[4 * i + 2], px[4 * i + 1], px[4 * i] };
				fwrite(rgb, 1, 3, o);
			}
			fclose(o);
		}
	}
	struct umtl_stats s1;
	stats_query(4, &s1);
	double n = frames;
	printf("triangle: %d frames in %.1f ms (%.3f ms/frame, guest wait %.3f ms/frame), %d pixels checked/frame avg %.0f\n",
	       frames, t_total / 1e6, t_total / 1e6 / n, wait_ns / 1e6 / n, checked, checked / n);
	printf("triangle per frame: draws %.2f skipped %.2f, inline bytes %.0f, host CPU copies %.0f bytes, GPU shadow "
	       "copies %.0f bytes, records %.1f (%.0f bytes); translations %llu (%.1f ms), library copy %llu bytes once\n",
	       (s1.draws - s0.draws) / n, (s1.draws_skipped - s0.draws_skipped) / n, (s1.inline_bytes - s0.inline_bytes) / n,
	       0.0, (s1.gpu_copy_bytes - s0.gpu_copy_bytes) / n, (s1.records - s0.records) / n,
	       (s1.record_bytes - s0.record_bytes) / n, (unsigned long long)(s1.xlat_count - s0.xlat_count),
	       (s1.xlat_ns - s0.xlat_ns) / 1e6, (unsigned long long)(s1.host_copy_bytes - s0.host_copy_bytes));
	CHECK(s1.draws - s0.draws == (uint64_t)frames && s1.draws_skipped == s0.draws_skipped, "draws %llu skipped %llu",
	      (unsigned long long)(s1.draws - s0.draws), (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	CHECK(s1.xlat_count - s0.xlat_count == 1, "translations %llu", (unsigned long long)(s1.xlat_count - s0.xlat_count));
	CHECK(s1.host_copy_bytes - s0.host_copy_bytes == len, "host copies %llu (library %zu)",
	      (unsigned long long)(s1.host_copy_bytes - s0.host_copy_bytes), len);
	/* a draw with a matrix buffer too small for the shader's 64-byte window is skipped, not run */
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 29999, 0 };
	put(&cb);
	struct umtl_render_begin rb;
	memset(&rb, 0, sizeof(rb));
	rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
	rb.ncolor = 1;
	rb.color[0] = (struct umtl_color_att){ 2, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 1 } };
	put(&rb);
	struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, 13, 0 };
	put(&sp);
	struct umtl_set_buffer sb = { { UMTL_OP_SET_BUFFER, 0, sizeof(sb) }, UMTL_STAGE_VERTEX, 0, 14, 0, 0 };
	put(&sb);
	struct umtl_set_buffer sm = { { UMTL_OP_SET_BUFFER, 0, sizeof(sm) }, UMTL_STAGE_VERTEX, 1, 14, 0, 4096 - 32 };
	put(&sm);
	struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE, 0, 3, 1, 0, 0 };
	put(&dr);
	struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
	put(&re);
	struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 29999, 1, (uint64_t)frames + 1 };
	put(&cm);
	kick();
	CHECK(wait_fence(1, (uint64_t)frames + 1, &wait_ns), "short-window frame");
	struct umtl_stats s2;
	stats_query(5, &s2);
	CHECK(s2.draws_skipped - s1.draws_skipped == 1, "short window: skipped %llu",
	      (unsigned long long)(s2.draws_skipped - s1.draws_skipped));
	textured(frames);
	depth_stencil(frames);
	const char *kl = getenv("XNU_UM_TEST_KERNEL_LIB");
	if (kl && *kl)
	{
		compute(kl, getenv("XNU_UM_TEST_KERNEL_LIB2"));
		fconsts(kl);
	} else
		printf("compute: skipped (XNU_UM_TEST_KERNEL_LIB unset)\n");
	const char *ll = getenv("XNU_UM_TEST_LINK_LIB");
	if (ll && *ll) {
		linked(ll);
		rbpath(ll);
	} else
		printf("linked, rbpath: skipped (XNU_UM_TEST_LINK_LIB unset)\n");
	const char *sd = getenv("XNU_UM_TEST_STITCH_DIR");
	if (sd && *sd)
		stitched(sd);
	else
		printf("stitched: skipped (XNU_UM_TEST_STITCH_DIR unset)\n");
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 13, 0 };
	put(&d1);
	d1.handle = 15; put(&d1);
	d1.handle = 11; put(&d1);
	d1.handle = 12; put(&d1);
	d1.handle = 10; put(&d1);
	d1.handle = 14; put(&d1);
	kick();
	struct umtl_stats s3;
	stats_query(6, &s3);
	CHECK(!st->error, "teardown error %d op %#x", st->error, st->error_op);
}

/* 0.4: depth and stencil. The SimpleColor pipeline with a Depth32Float_Stencil8 attachment (the translator needs
   the device profile for it). Per frame, into a cleared target (depth 1, stencil 0): triangle A at tx 0, z 0.5,
   depth less + write, stencil always/replace ref 1; then triangle B at tx 0.25 with stencil equal 1 (keep), depth
   less, at z 0.25 (passes: B shows where it overlaps A) or z 0.75 (fails: A stays). Outside A, B fails stencil. */
static void depth_stencil(int frames)
{
	struct umtl_render_pso_create pc;
	pso_rec(&pc, 40, 90);
	pc.depth_format = 260;
	pc.stencil_format = 260;
	put(&pc);
	kick();
	struct umtl_resp_pso rp;
	int got = wait_pso(90, &rp);
	CHECK(got && rp.status == 0, "depth/stencil pipeline: got %d status %d: %.200s", got, got ? rp.status : 0,
	      got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("depth/stencil pipeline: %.2f ms host translate+build (cached %u): %s\n", rp.translate_ns / 1e6, rp.cached,
	       rp.msg);
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = 41; tc.type = UMTL_TEX_2D; tc.pixel_format = 260; tc.width = 256; tc.height = 256; tc.depth = 1;
	tc.mip_levels = 1; tc.array_length = 1; tc.sample_count = 1; tc.usage = UMTL_USAGE_RENDER_TARGET;
	tc.storage = UMTL_STORAGE_PRIVATE;
	put(&tc);
	struct umtl_stats s0;
	stats_query(7, &s0);
	const uint64_t fbase = (uint64_t)frames * 3 + 1000;
	uint64_t wait_ns = 0;
	int bad = 0, checked = 0, n = frames < 20 ? frames : 20;
	for (int fr = 0; fr < n; fr++) {
		int near = fr & 1;
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 40000u + (uint32_t)fr, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 1;
		rb.color[0] = (struct umtl_color_att){ 2, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 1 } };
		rb.depth = (struct umtl_ds_att){ 41, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_DONTCARE, 0, 1.0f, 0, 0 };
		rb.stencil = (struct umtl_ds_att){ 41, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_DONTCARE, 0, 0.0f, 0, 0 };
		put(&rb);
		struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, 40, 0 };
		put(&sp);
		struct umtl_set_buffer sb = { { UMTL_OP_SET_BUFFER, 0, sizeof(sb) }, UMTL_STAGE_VERTEX, 0, 14, 0, 0 };
		put(&sb);
		for (int t = 0; t < 2; t++) {
			struct umtl_set_depth_stencil ds;
			memset(&ds, 0, sizeof(ds));
			ds.h = (struct umgpu_rec_hdr){ UMTL_OP_SET_DEPTH_STENCIL, 0, sizeof(ds) };
			ds.depth_compare = 1;                       /* less */
			ds.depth_write = t == 0;
			ds.ref_front = ds.ref_back = 1;
			struct umtl_stencil_face f = { t ? 2 : 7, 0, 0, t ? 0 : 2, 0xff, 0xff, 1, 0 };   /* equal/keep, always/replace */
			ds.front = ds.back = f;
			put(&ds);
			struct { struct umtl_set_bytes h; float m[16]; } sy;
			memset(&sy, 0, sizeof(sy));
			sy.h = (struct umtl_set_bytes){ { UMTL_OP_SET_BYTES, 0, sizeof(sy) }, UMTL_STAGE_VERTEX, 1, 64, 0 };
			sy.m[0] = 1; sy.m[5] = 1; sy.m[10] = 1; sy.m[15] = 1;
			sy.m[12] = t ? 0.25f : 0.0f;
			sy.m[14] = t ? (near ? 0.25f : 0.75f) : 0.5f;
			put(&sy);
			struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE, 0, 3, 1, 0, 0 };
			put(&dr);
		}
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		struct umtl_copy_tex_buf ct;
		memset(&ct, 0, sizeof(ct));
		ct.h = (struct umgpu_rec_hdr){ UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(ct) };
		ct.texture = 2; ct.buffer = 1; ct.w = 256; ct.hgt = 256; ct.d = 1; ct.bytes_per_row = 1024;
		put(&ct);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 40000u + (uint32_t)fr, 1,
		                             fbase + (uint64_t)fr };
		put(&cm);
		kick();
		if (!wait_fence(1, fbase + (uint64_t)fr, &wait_ns)) {
			CHECK(0, "depth/stencil frame %d: fence wait failed (error %d op %#x)", fr, st->error, st->error_op);
			return;
		}
		const uint8_t *px = obj(0);
		for (int y = 0; y < 256; y += 3)
			for (int x = 0; x < 256; x += 3) {
				uint8_t ea[4], eb[4];
				int ia = expect_px(x, y, 0.0f, ea), ib = expect_px(x, y, 0.25f, eb);
				if (ia < 0 || ib < 0)
					continue;
				const uint8_t *e = ia && ib && near ? eb : ea;   /* outside A: ea is black */
				checked++;
				const uint8_t *p = px + 4 * (y * 256 + x);
				for (int c = 0; c < 4; c++)
					if (abs((int)p[c] - (int)e[c]) > 3) {
						if (bad < 4)
							printf("  depth/stencil frame %d px (%d,%d): got %u,%u,%u,%u want %u,%u,%u,%u\n", fr, x, y,
							       p[0], p[1], p[2], p[3], e[0], e[1], e[2], e[3]);
						bad++;
						break;
					}
			}
	}
	struct umtl_stats s1;
	stats_query(8, &s1);
	printf("depth/stencil: %d frames, %d pixels checked, %d wrong; draws %llu skipped %llu\n", n, checked, bad,
	       (unsigned long long)(s1.draws - s0.draws), (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	CHECK(bad == 0 && checked > 0, "depth/stencil pixels: %d of %d wrong", bad, checked);
	CHECK(s1.draws - s0.draws == 2u * (uint64_t)n && s1.draws_skipped == s0.draws_skipped,
	      "depth/stencil draws %llu skipped %llu", (unsigned long long)(s1.draws - s0.draws),
	      (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 40, 0 };
	put(&d1);
	d1.handle = 41; put(&d1);
	kick();
}

/* 0.3: a textured quad (SimpleVertex + SimpleTextureFragment) as an indexed draw: a 4x4 shared BGRA8 texture of
   distinct texels through a nearest sampler, the quad covering the whole 256x256 target, so every 64x64 block reads
   one texel. Then the texture is rewritten by the guest and drawn again (the per-CB upload), and destroyed. */
static void textured(int frames)
{
	struct umtl_stats s0;
	stats_query(30, &s0);
	put_fn(31, 10, "SimpleVertex");
	put_fn(32, 10, "SimpleTextureFragment");
	struct umtl_render_pso_create pc;
	pso_rec(&pc, 33, 90);
	pc.vertex_fn = 31;
	pc.fragment_fn = 32;
	pc.layout[0] = (struct umtl_vtx_layout){ 0, 16, 1, 1 };          /* buffer 0, stride 16, PerVertex */
	pc.attr[0] = (struct umtl_vtx_attr){ 0, 29, 0, 0 };               /* position: Float2 @0 */
	pc.attr[1] = (struct umtl_vtx_attr){ 1, 29, 8, 0 };               /* texture coordinate: Float2 @8 */
	put(&pc);
	kick();
	struct umtl_resp_pso rp;
	int got = wait_pso(90, &rp);
	CHECK(got && rp.status == 0, "textured pipeline: got %d status %d: %.200s", got, got ? rp.status : 0,
	      got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("textured pipeline: %.2f ms host translate+build (cached %u): %s\n", rp.translate_ns / 1e6, rp.cached,
	       rp.msg);
	const uint64_t TEXO = (3u << 20) + (256u << 10), VBO = (3u << 20) + (320u << 10), IBO = (3u << 20) + (384u << 10);
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = 34; tc.mem = MEM_ID; tc.offset = TEXO; tc.bytes_per_row = 256; tc.type = UMTL_TEX_2D;
	tc.pixel_format = 80; tc.width = 4; tc.height = 4; tc.depth = 1; tc.mip_levels = 1; tc.array_length = 1;
	tc.sample_count = 1; tc.usage = UMTL_USAGE_SHADER_READ; tc.storage = UMTL_STORAGE_SHARED;
	put(&tc);
	struct umtl_sampler_create sc;
	memset(&sc, 0, sizeof(sc));
	sc.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(sc) };
	sc.handle = 35; sc.max_anisotropy = 1; sc.normalized = 1; sc.lod_max = 1000.0f;
	put(&sc);
	struct umtl_buffer_create vb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(vb) }, 36, MEM_ID, VBO, 4096,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&vb);
	struct umtl_buffer_create ib = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(ib) }, 37, MEM_ID, IBO, 4096,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&ib);
	/* clip-space corners; texture coordinates with v down (row 0 at the top) */
	const float quad[4][4] = { { -1, 1, 0, 0 }, { 1, 1, 1, 0 }, { 1, -1, 1, 1 }, { -1, -1, 0, 1 } };
	memcpy(obj(VBO), quad, sizeof(quad));
	const uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };
	memcpy(obj(IBO + 64), idx, sizeof(idx));                  /* at an offset: index_offset is honored */
	kick();
	CHECK(!st->error, "textured setup error %d op %#x obj %#x", st->error, st->error_op, st->error_obj);
	uint64_t wait_ns = 0;
	int bad = 0, checked = 0;
	const uint64_t fbase = (uint64_t)frames + 100;   /* fence 1 values after the triangle's */
	if (frames > 8)
		frames = 8;
	for (int fr = 0; fr < frames; fr++) {
		uint8_t *t = obj(TEXO);
		for (int y = 0; y < 4; y++)
			for (int x = 0; x < 4; x++) {
				uint8_t *p = t + y * 256 + x * 4;
				p[0] = (uint8_t)(x * 60 + fr); p[1] = (uint8_t)(y * 60); p[2] = (uint8_t)(200 - fr * 10); p[3] = 255;
			}
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 31000u + (uint32_t)fr, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 1;
		rb.color[0] = (struct umtl_color_att){ 2, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 1 } };
		put(&rb);
		struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, 33, 0 };
		put(&sp);
		struct umtl_set_buffer sb = { { UMTL_OP_SET_BUFFER, 0, sizeof(sb) }, UMTL_STAGE_VERTEX, 0, 36, 0, 0 };
		put(&sb);
		struct { struct umtl_set_bytes h; float m[16]; } sy;
		memset(&sy, 0, sizeof(sy));
		sy.h = (struct umtl_set_bytes){ { UMTL_OP_SET_BYTES, 0, sizeof(sy) }, UMTL_STAGE_VERTEX, 1, 64, 0 };
		sy.m[0] = 1; sy.m[5] = 1; sy.m[10] = 1; sy.m[15] = 1;
		put(&sy);
		struct umtl_set_texture stx = { { UMTL_OP_SET_TEXTURE, 0, sizeof(stx) }, UMTL_STAGE_FRAGMENT, 0, 34, 0 };
		put(&stx);
		struct umtl_set_texture ssm = { { UMTL_OP_SET_SAMPLER, 0, sizeof(ssm) }, UMTL_STAGE_FRAGMENT, 0, 35, 0 };
		put(&ssm);
		struct umtl_draw_indexed di;
		memset(&di, 0, sizeof(di));
		di.h = (struct umgpu_rec_hdr){ UMTL_OP_DRAW_INDEXED, 0, sizeof(di) };
		di.primitive = UMTL_PRIM_TRIANGLE; di.index_type = 0; di.index_buffer = 37; di.index_count = 6;
		di.index_offset = 64; di.instance_count = 1;
		put(&di);
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		struct umtl_copy_tex_buf ct;
		memset(&ct, 0, sizeof(ct));
		ct.h = (struct umgpu_rec_hdr){ UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(ct) };
		ct.texture = 2; ct.buffer = 1; ct.w = 256; ct.hgt = 256; ct.d = 1; ct.bytes_per_row = 1024;
		put(&ct);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 31000u + (uint32_t)fr, 1,
		                             fbase + (uint64_t)fr };
		put(&cm);
		kick();
		if (!wait_fence(1, fbase + (uint64_t)fr, &wait_ns)) {
			CHECK(0, "textured frame %d: fence wait failed (error %d op %#x)", fr, st->error, st->error_op);
			return;
		}
		const uint8_t *px = obj(0);
		for (int y = 2; y < 256; y += 5)
			for (int x = 2; x < 256; x += 5) {
				if (x % 64 < 2 || x % 64 > 61 || y % 64 < 2 || y % 64 > 61)
					continue;                    /* texel edges */
				const uint8_t *e = t + (y / 64) * 256 + (x / 64) * 4, *p = px + 4 * (y * 256 + x);
				checked++;
				for (int c = 0; c < 4; c++)
					if (abs((int)p[c] - (int)e[c]) > 1) {
						if (bad < 4)
							printf("  textured frame %d px (%d,%d): got %u,%u,%u,%u want %u,%u,%u,%u\n", fr, x, y,
							       p[0], p[1], p[2], p[3], e[0], e[1], e[2], e[3]);
						bad++;
						break;
					}
			}
	}
	CHECK(bad == 0 && checked > 0, "textured pixels: %d of %d wrong", bad, checked);
	struct umtl_stats s1;
	stats_query(38, &s1);
	printf("textured: %d frames, %d pixels checked, draws %llu skipped %llu, pass breaks %llu, GPU shadow copies "
	       "%llu bytes\n", frames, checked, (unsigned long long)(s1.draws - s0.draws),
	       (unsigned long long)(s1.draws_skipped - s0.draws_skipped),
	       (unsigned long long)(s1.pass_breaks - s0.pass_breaks),
	       (unsigned long long)(s1.gpu_copy_bytes - s0.gpu_copy_bytes));
	CHECK(s1.draws - s0.draws == (uint64_t)frames && s1.draws_skipped == s0.draws_skipped,
	      "textured draws %llu skipped %llu", (unsigned long long)(s1.draws - s0.draws),
	      (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	/* the uploads go into each CB's prologue: nothing in these CBs writes guest memory before the sampling draw */
	CHECK(s1.pass_breaks == s0.pass_breaks, "textured: %llu pass breaks, want 0 (prologue uploads)",
	      (unsigned long long)(s1.pass_breaks - s0.pass_breaks));
	/* indices past the buffer are a RANGE error of the decoder (test_umtl_decode); teardown: */
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 33, 0 };
	put(&d1);
	for (uint32_t h = 31; h <= 37; h++)
		if (h != 33) {
			d1.handle = h;
			put(&d1);
		}
	kick();
	struct umtl_stats s2;
	stats_query(39, &s2);
	CHECK(!st->error, "textured teardown error %d op %#x", st->error, st->error_op);
}

/* ------------------------------------------------------------------ 0.5: compute */
#define MEM2_ID   0x80000002u
#define SEG_K     (24ull << 20)    /* a second memory object: guest RAM [24M, 64M), for the MPS libraries */
#define SEG_K_LEN (40ull << 20)

/* a metallib into the second object at offset 0, as library handle; the STATS answer behind it means the record
   ran (the host copied the bytes then): the region can take the next library */
static size_t kernel_lib(const char *path, uint32_t handle)
{
	FILE *f = fopen(path, "rb");
	CHECK(f != NULL, "open %s", path);
	if (!f)
		return 0;
	size_t len = fread(ram + SEG_K, 1, SEG_K_LEN, f);
	fclose(f);
	CHECK(len > 0 && len < SEG_K_LEN, "kernel library size %zu", len);
	if (!len || len >= SEG_K_LEN)
		return 0;
	struct umtl_library_create lc = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc) }, handle, MEM2_ID, 0, len };
	put(&lc);
	struct umtl_stats sx;
	stats_query(1000 + handle, &sx);
	CHECK(!st->error, "library %u: error %d op %#x", handle, st->error, st->error_op);
	return st->error ? 0 : len;
}

static void cpso_rec(uint32_t handle, uint32_t cookie, uint32_t fn, uint32_t max_threads)
{
	struct umtl_compute_pso_create c = { { UMTL_OP_COMPUTE_PSO_CREATE, 0, sizeof(c) }, handle, cookie, fn,
	                                     max_threads, 0, 0 };
	put(&c);
}

/* one compute pass in its own command buffer on fence 2: pipeline, buffer 0 (+ offset), optional textures 0/1 and
   sampler 0, one dispatch (grid all 0: dispatchThreadgroups) */
static int compute_cb(uint32_t cookie, uint64_t fv, uint32_t pso, uint32_t buf, uint64_t off, const uint32_t tex[2],
                      uint32_t smp, const uint32_t groups[3], const uint32_t tg[3], const uint32_t grid[3])
{
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, cookie, 0 };
	put(&cb);
	struct umgpu_rec_hdr cbg = { UMTL_OP_COMPUTE_BEGIN, 0, 8 };
	put(&cbg);
	struct umtl_destroy sp = { { UMTL_OP_SET_COMPUTE_PSO, 0, sizeof(sp) }, pso, 0 };
	put(&sp);
	struct umtl_set_buffer sb = { { UMTL_OP_SET_BUFFER, 0, sizeof(sb) }, UMTL_STAGE_COMPUTE, 0, buf, 0, off };
	put(&sb);
	for (uint32_t i = 0; tex && i < 2; i++) {
		struct umtl_set_texture stx = { { UMTL_OP_SET_TEXTURE, 0, sizeof(stx) }, UMTL_STAGE_COMPUTE, i, tex[i], 0 };
		put(&stx);
	}
	if (smp) {
		struct umtl_set_texture ssm = { { UMTL_OP_SET_SAMPLER, 0, sizeof(ssm) }, UMTL_STAGE_COMPUTE, 0, smp, 0 };
		put(&ssm);
	}
	struct umtl_dispatch dp;
	memset(&dp, 0, sizeof(dp));
	dp.h = (struct umgpu_rec_hdr){ UMTL_OP_DISPATCH, 0, sizeof(dp) };
	memcpy(dp.groups, groups, sizeof(dp.groups));
	memcpy(dp.tg, tg, sizeof(dp.tg));
	memcpy(dp.grid, grid, sizeof(dp.grid));
	put(&dp);
	struct umgpu_rec_hdr ce = { UMTL_OP_COMPUTE_END, 0, 8 };
	put(&ce);
	struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, cookie, 2, fv };
	put(&cm);
	kick();
	uint64_t wait_ns = 0;
	int ok = wait_fence(2, fv, &wait_ns);
	CHECK(ok, "compute CB %u: fence wait failed (error %d op %#x obj %#x)", cookie, st->error, st->error_op,
	      st->error_obj);
	return ok;
}

/* copy_uint (MPSCore): dst[dst_origin + gid] = src.sample(src_origin + gid) for gid < size, the value clamped to
   the destination's integer width (TextureIntegerChannels); a 2D grid of four regions (13x14 threads, 8x8 groups) */
static void compute_copy(const char *lib2, uint64_t *fv)
{
	if (!kernel_lib(lib2, 60))
		return;
	put_fn(61, 60, "copy_uint");
	cpso_rec(62, 106, 61, 0);
	kick();
	struct umtl_resp_pso rp;
	int got = wait_pso(106, &rp);
	CHECK(got && rp.status == 0, "copy_uint pipeline: got %d status %d: %.200s", got, got ? rp.status : 0,
	      got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("copy_uint pipeline: %.2f ms host translate+build (cached %u): %s\n", rp.translate_ns / 1e6, rp.cached,
	       rp.msg);
	const uint64_t TS = (3u << 20) + (832u << 10), TD = (3u << 20) + (848u << 10), TA = (3u << 20) + (864u << 10);
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = 63; tc.mem = MEM_ID; tc.offset = TS; tc.bytes_per_row = 256; tc.type = UMTL_TEX_2D;
	tc.pixel_format = 53; tc.width = 16; tc.height = 16; tc.depth = 1; tc.mip_levels = 1; tc.array_length = 1;
	tc.sample_count = 1; tc.usage = UMTL_USAGE_SHADER_READ; tc.storage = UMTL_STORAGE_SHARED;   /* R32Uint */
	put(&tc);
	tc.handle = 64; tc.offset = TD; tc.pixel_format = 13; tc.usage = UMTL_USAGE_SHADER_WRITE;    /* R8Uint */
	put(&tc);
	struct umtl_sampler_create sc;
	memset(&sc, 0, sizeof(sc));
	sc.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(sc) };
	sc.handle = 65; sc.max_anisotropy = 1; sc.normalized = 0; sc.lod_max = 1000.0f;   /* nearest, pixel coordinates */
	put(&sc);
	struct umtl_buffer_create ab = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(ab) }, 66, MEM_ID, TA, 256,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&ab);
	uint32_t src[16][16];
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++) {
			src[y][x] = (uint32_t)(x * 7 + y * 11) + (x == 5 ? 0x10000u : 0);
			memcpy(obj(TS) + y * 256 + x * 4, &src[y][x], 4);
		}
	for (int y = 0; y < 16; y++)
		memset(obj(TD) + y * 256, 0xEE, 16);
	const uint16_t args[11] = { 1, 2, 0, 0, 3, 1, 0, 0, 12, 13, 1 };   /* src origin, dst origin, size (ushort3) */
	memset(obj(TA), 0, 256);
	memcpy(obj(TA), args, sizeof(args));
	const uint32_t tex[2] = { 63, 64 }, g[3] = { 2, 2, 1 }, t[3] = { 8, 8, 1 }, gr[3] = { 13, 14, 1 };
	if (!compute_cb(50100, ++*fv, 62, 66, 0, tex, 65, g, t, gr))
		return;
	int bad = 0, copied = 0;
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++) {
			int in = x >= 3 && x < 15 && y >= 1 && y < 14;
			uint32_t sv = in ? src[y - 1 + 2][x - 3 + 1] : 0;
			uint8_t want = in ? (uint8_t)(sv > 255 ? 255 : sv) : 0xEE, have = obj(TD)[y * 256 + x];
			copied += in;
			if (have != want) {
				if (bad < 6)
					printf("  copy_uint dst (%d,%d): got %u want %u\n", x, y, have, want);
				bad++;
			}
		}
	printf("compute copy_uint: R32Uint 16x16 -> R8Uint, %d texels copied (clamped to 255 where larger), %d wrong, "
	       "the rest untouched\n", copied, bad);
	CHECK(bad == 0, "copy_uint: %d texels wrong", bad);
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 62, 0 };
	put(&d1);
	for (uint32_t h = 60; h <= 66; h++)
		if (h != 62) {
			d1.handle = h;
			put(&d1);
		}
}

/* 0.5: clear_histogram_buffer (MPSImage) stores one zero uint4 at buffer0 + thread_position_in_grid.x * 16, with no
   bound check of its own but the buffer's: the three ways the guest test (umtltest compute) dispatches it, into a
   16 KiB shared buffer of 0xAB, each in its own command buffer; the second one (100 threads in groups of 32) is a
   non-uniform grid whose last group must stop at thread 100. Then refusals: a vertex function as a kernel, a kernel
   as a vertex function, a threadgroup over the pipeline's maximum. */
static void compute(const char *lib, const char *lib2)
{
	struct mtld_seg seg = { SEG_K, SEG_K_LEN };
	CHECK(mtld_mem_import(L, 0, MEM2_ID, MTLD_MEMF_COHERENT, &seg, 1) == 0, "mem import (kernel libraries)");
	struct umtl_stats s0;
	stats_query(1001, &s0);
	size_t len = kernel_lib(lib, 50);
	if (!len)
		return;
	put_fn(51, 50, "clear_histogram_buffer");
	cpso_rec(52, 101, 51, 0);
	uint64_t tp = now_ns();
	kick();
	struct umtl_resp_pso rp;
	int got = wait_pso(101, &rp);
	tp = now_ns() - tp;
	CHECK(got && rp.status == 0, "compute pipeline: got %d status %d: %.200s", got, got ? rp.status : 0,
	      got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("compute pipeline clear_histogram_buffer: %.2f ms round trip, %.2f ms host translate+build (cached %u%s): "
	       "%s\n", tp / 1e6, rp.translate_ns / 1e6, rp.cached, rp.cached == 2 ? ": disk cache" : "", rp.msg);
	const char *exp = getenv("XNU_UM_TEST_EXPECT_CACHE");
	if (exp && *exp)
		CHECK(rp.cached == (uint32_t)atoi(exp), "first compute pipeline cached %u, expected %s", rp.cached, exp);
	cpso_rec(54, 102, 51, 0);
	kick();
	got = wait_pso(102, &rp);
	CHECK(got && rp.status == 0 && rp.cached == 1, "cached compute pipeline: got %d status %d cached %u", got,
	      got ? rp.status : 0, got ? rp.cached : 0);
	const uint64_t HB = (3u << 20) + (768u << 10);
	struct umtl_buffer_create hb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(hb) }, 53, MEM_ID, HB, 16384,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&hb);
	const struct { uint64_t off; uint32_t groups, tg, grid; int lo, hi; const char *what; } cs[3] = {
		{ 0, 4, 64, 256, 0, 4096, "dispatchThreads 256, threadgroup 64, offset 0" },
		{ 512, 4, 32, 100, 512, 2112, "dispatchThreads 100, threadgroup 32, offset 512 (non-uniform)" },
		{ 4096, 3, 128, 0, 4096, 10240, "dispatchThreadgroups 3, threadgroup 128, offset 4096" } };
	uint64_t fv = 0;
	for (int i = 0; i < 3; i++) {
		memset(obj(HB), 0xAB, 16384);
		const uint32_t g[3] = { cs[i].groups, 1, 1 }, t[3] = { cs[i].tg, 1, 1 },
		               gr[3] = { cs[i].grid, cs[i].grid ? 1u : 0, cs[i].grid ? 1u : 0 };
		if (!compute_cb(50000u + (uint32_t)i, ++fv, i == 1 ? 54 : 52, 53, cs[i].off, NULL, 0, g, t, gr))
			return;
		int lo = -1, hi = -1, other = 0, bad = 0;
		const uint8_t *b = obj(HB);
		for (int k = 0; k < 16384; k++) {
			if (b[k] == 0) {
				if (lo < 0)
					lo = k;
				hi = k + 1;
			} else if (b[k] != 0xAB) {
				other++;
			}
			bad += b[k] != (k >= cs[i].lo && k < cs[i].hi ? 0 : 0xAB);
		}
		printf("compute clear case %d (%s): zeroed [%d, %d), expected [%d, %d), %d bytes wrong, %d bytes neither 0 "
		       "nor 0xAB\n", i + 1, cs[i].what, lo, hi, cs[i].lo, cs[i].hi, bad, other);
		CHECK(bad == 0, "clear case %d: %d bytes wrong", i + 1, bad);
	}
	struct umtl_stats s1;
	stats_query(1002, &s1);
	CHECK(s1.draws_skipped == s0.draws_skipped, "compute: %llu dispatches skipped",
	      (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	/* refusals: answers with a status, never a slot error; a dispatch through a refused pipeline is skipped */
	cpso_rec(55, 103, 11, 0);                    /* SimpleColorVertex (library 10) */
	kick();
	got = wait_pso(103, &rp);
	CHECK(got && rp.status != 0, "vertex function as a kernel: got %d status %d", got, got ? rp.status : 0);
	if (got)
		printf("compute refusal (vertex function as a kernel): status %d: %.200s\n", rp.status, rp.msg);
	struct umtl_render_pso_create pc;
	pso_rec(&pc, 56, 104);
	pc.vertex_fn = 51;                           /* the kernel as vertex and fragment function */
	pc.fragment_fn = 51;
	put(&pc);
	kick();
	got = wait_pso(104, &rp);
	CHECK(got && rp.status != 0, "kernel as render functions: got %d status %d", got, got ? rp.status : 0);
	if (got)
		printf("render refusal (kernel as vertex and fragment function): status %d: %.200s\n", rp.status, rp.msg);
	/* maxTotalThreadsPerThreadgroup 64: builds; a dispatch over it would be a slot error (the decoder's LIMIT) */
	cpso_rec(57, 105, 51, 64);
	kick();
	got = wait_pso(105, &rp);
	CHECK(got && rp.status == 0, "compute pipeline at 64 threads: got %d status %d: %.200s", got,
	      got ? rp.status : 0, got ? rp.msg : "");
	memset(obj(HB), 0xAB, 16384);
	const uint32_t g1[3] = { 1, 1, 1 }, t64[3] = { 64, 1, 1 }, z3[3] = { 0, 0, 0 };
	compute_cb(50010, ++fv, 55, 53, 0, NULL, 0, g1, t64, z3);   /* through the refused pipeline: skipped */
	int touched = 0;
	for (int k = 0; k < 16384; k++)
		touched += obj(HB)[k] != 0xAB;
	struct umtl_stats s2;
	stats_query(1003, &s2);
	printf("compute skips: %llu dispatch skipped (refused pipeline), %d bytes written\n",
	       (unsigned long long)(s2.draws_skipped - s1.draws_skipped), touched);
	CHECK(s2.draws_skipped - s1.draws_skipped == 1 && touched == 0, "skips %llu, bytes written %d",
	      (unsigned long long)(s2.draws_skipped - s1.draws_skipped), touched);
	compute_cb(50011, ++fv, 57, 53, 0, NULL, 0, g1, t64, z3);   /* at its maximum: runs */
	int zeroed = 0;
	for (int k = 0; k < 16384; k++)
		zeroed += obj(HB)[k] == 0;
	CHECK(zeroed == 64 * 16, "pipeline at 64 threads: %d bytes zeroed, want %d", zeroed, 64 * 16);
	CHECK(!st->error, "compute: slot error %d op %#x", st->error, st->error_op);
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 52, 0 };
	put(&d1);
	for (uint32_t h = 50; h <= 57; h++)
		if (h != 52) {
			d1.handle = h;
			put(&d1);
		}
	if (lib2 && *lib2)
		compute_copy(lib2, &fv);
	else
		printf("compute copy_uint: skipped (XNU_UM_TEST_KERNEL_LIB2 unset)\n");
	kick();
	struct umtl_stats s3;
	stats_query(1004, &s3);
	printf("compute: %llu dispatches recorded, %llu translations (%.1f ms), library copies %llu bytes\n",
	       (unsigned long long)(s3.draws - s0.draws), (unsigned long long)(s3.xlat_count - s0.xlat_count),
	       (s3.xlat_ns - s0.xlat_ns) / 1e6, (unsigned long long)(s3.host_copy_bytes - s0.host_copy_bytes));
	CHECK(!st->error, "compute teardown error %d op %#x", st->error, st->error_op);
	CHECK(mtld_mem_release(L, 0, MEM2_ID) == 0, "mem release (kernel libraries)");
}

/* ------------------------------------------------------------------ h8: 241 function constants */
/* FUNCTION_CREATE of name in lib with 241 indexed constants: isTexture2D (0, Bool) = 1 and opType (2, UShort) = op,
   the function's own two, and 239 UInt it does not declare (1, 3 .. 240; Metal ignores those) */
static void put_fn_241(uint32_t handle, uint32_t lib, const char *name, uint16_t op)
{
	static uint8_t rec[UMTL_MAX_RECORD];
	memset(rec, 0, sizeof(rec));
	uint32_t nl = (uint32_t)strlen(name), at = (uint32_t)((sizeof(struct umtl_function_create) + nl + 7) & ~7u);
	memcpy(rec + sizeof(struct umtl_function_create), name, nl);
	for (uint32_t i = 0; i <= 240; i++, at += (uint32_t)sizeof(struct umtl_fconst)) {
		struct umtl_fconst c;
		memset(&c, 0, sizeof(c));
		c.index = (uint16_t)i;
		c.type = i == 0 ? 53 : i == 2 ? 41 : 33;    /* Bool, UShort, UInt */
		uint32_t v = i == 0 ? 1 : i == 2 ? op : 0x5a5a0000u + i;
		memcpy(c.value, &v, i == 0 ? 1 : i == 2 ? 2 : 4);
		memcpy(rec + at, &c, sizeof(c));
	}
	struct umtl_function_create f = { { UMTL_OP_FUNCTION_CREATE, 0, at }, handle, lib, nl, 241, 0 };
	memcpy(rec, &f, sizeof(f));
	put(rec);
}

/* MPSImageMath_Arithmetic_uint (MPSImage): dst = op(srcA, srcB) at gid for gid < clipRectSize, sampling at
   gid * stride + offset (pixel coordinates); op 0: scaleA * A + scaleB * B + bias, op 3: uint(ADivB) * A / B + bias
   (params: scaleABbias at 0, clampMinMax 16 (x != 1: none), AMulB 32, ADivB 36, numValidFeatureChannels 40,
   offsets 48/56/64 (short3), clipRectSize 80, strides 96/112). Two functions of 241 constants each (opType 0 and 3)
   into 8x4 R32Uint targets with the clip at 6x3; a third function made like the first must find its pipeline
   cached. */
static void fconsts(const char *lib)
{
	struct mtld_seg seg = { SEG_K, SEG_K_LEN };
	CHECK(mtld_mem_import(L, 0, MEM2_ID, MTLD_MEMF_COHERENT, &seg, 1) == 0, "mem import (constants)");
	if (!kernel_lib(lib, 140))
		return;
	const uint16_t ops[2] = { 0, 3 };
	struct umtl_resp_pso rp;
	for (uint32_t i = 0; i < 2; i++) {
		put_fn_241(141 + i, 140, "MPSImageMath_Arithmetic_uint", ops[i]);
		cpso_rec(144 + i, 301 + i, 141 + i, 0);
		kick();
		int got = wait_pso(301 + i, &rp);
		CHECK(got && rp.status == 0, "241-constant pipeline (opType %u): got %d status %d: %.200s", ops[i], got,
		      got ? rp.status : 0, got ? rp.msg : "");
		if (!got || rp.status)
			return;
		printf("241-constant pipeline MPSImageMath_Arithmetic_uint opType %u: %.2f ms host translate+build "
		       "(cached %u): %s\n", ops[i], rp.translate_ns / 1e6, rp.cached, rp.msg);
	}
	put_fn_241(143, 140, "MPSImageMath_Arithmetic_uint", 0);
	cpso_rec(146, 303, 143, 0);
	kick();
	int got = wait_pso(303, &rp);
	CHECK(got && rp.status == 0 && rp.cached == 1, "241-constant pipeline again: got %d status %d cached %u", got,
	      got ? rp.status : 0, got ? rp.cached : 0);
	const uint64_t TA = (3u << 20) + (904u << 10), TB = (3u << 20) + (908u << 10), TD = (3u << 20) + (912u << 10),
	               TP = (3u << 20) + (920u << 10);
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = 150; tc.mem = MEM_ID; tc.offset = TA; tc.bytes_per_row = 256; tc.type = UMTL_TEX_2D;
	tc.pixel_format = 53; tc.width = 8; tc.height = 4; tc.depth = 1; tc.mip_levels = 1; tc.array_length = 1;
	tc.sample_count = 1; tc.usage = UMTL_USAGE_SHADER_READ; tc.storage = UMTL_STORAGE_SHARED;   /* R32Uint */
	put(&tc);
	tc.handle = 151; tc.offset = TB;
	put(&tc);
	tc.handle = 152; tc.offset = TD; tc.usage = UMTL_USAGE_SHADER_WRITE;
	put(&tc);
	struct umtl_sampler_create sc;
	memset(&sc, 0, sizeof(sc));
	sc.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(sc) };
	sc.handle = 153; sc.max_anisotropy = 1; sc.normalized = 0; sc.lod_max = 1000.0f;   /* nearest, pixel coordinates */
	put(&sc);
	struct umtl_buffer_create pb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(pb) }, 154, MEM_ID, TP, 256,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&pb);
	uint32_t A[4][8], B[4][8];
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 8; x++) {
			A[y][x] = (uint32_t)(x + 1 + 10 * y);
			B[y][x] = (uint32_t)(y + 2 + (x & 1));
			memcpy(obj(TA) + y * 256 + x * 4, &A[y][x], 4);
			memcpy(obj(TB) + y * 256 + x * 4, &B[y][x], 4);
		}
	uint8_t prm[128];
	memset(prm, 0, sizeof(prm));
	const float sab[3] = { 2, 5, 1 }, mul = 3, dv = 7, one3[3] = { 1, 1, 1 };
	const int16_t clip[3] = { 6, 3, 1 };
	memcpy(prm + 0, sab, 12);
	memcpy(prm + 32, &mul, 4);
	memcpy(prm + 36, &dv, 4);
	memcpy(prm + 80, clip, 6);
	memcpy(prm + 96, one3, 12);
	memcpy(prm + 112, one3, 12);
	memset(obj(TP), 0, 256);
	memcpy(obj(TP), prm, sizeof(prm));
	for (uint32_t i = 0; i < 2; i++) {
		for (int y = 0; y < 4; y++)
			memset(obj(TD) + y * 256, 0xEE, 32);
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 50300 + i, 0 };
		put(&cb);
		struct umgpu_rec_hdr cbg = { UMTL_OP_COMPUTE_BEGIN, 0, 8 };
		put(&cbg);
		struct umtl_destroy sp = { { UMTL_OP_SET_COMPUTE_PSO, 0, sizeof(sp) }, 144 + i, 0 };
		put(&sp);
		struct umtl_set_buffer sb = { { UMTL_OP_SET_BUFFER, 0, sizeof(sb) }, UMTL_STAGE_COMPUTE, 0, 154, 0, 0 };
		put(&sb);
		for (uint32_t t = 0; t < 3; t++) {
			struct umtl_set_texture stx = { { UMTL_OP_SET_TEXTURE, 0, sizeof(stx) }, UMTL_STAGE_COMPUTE, t, 150 + t, 0 };
			put(&stx);
		}
		for (uint32_t k = 0; k < 2; k++) {
			struct umtl_set_texture ssm = { { UMTL_OP_SET_SAMPLER, 0, sizeof(ssm) }, UMTL_STAGE_COMPUTE, k, 153, 0 };
			put(&ssm);
		}
		struct umtl_dispatch dp;
		memset(&dp, 0, sizeof(dp));
		dp.h = (struct umgpu_rec_hdr){ UMTL_OP_DISPATCH, 0, sizeof(dp) };
		dp.groups[0] = dp.groups[1] = dp.groups[2] = 1;
		dp.tg[0] = 8; dp.tg[1] = 4; dp.tg[2] = 1;
		put(&dp);
		struct umgpu_rec_hdr ce = { UMTL_OP_COMPUTE_END, 0, 8 };
		put(&ce);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 50300 + i, 2, 500 + i };   /* fence 2 */
		put(&cm);
		kick();
		uint64_t wait_ns = 0;
		if (!wait_fence(2, 500 + i, &wait_ns)) {
			CHECK(0, "241-constant dispatch %u: fence wait failed (error %d op %#x)", i, st->error, st->error_op);
			return;
		}
		int bad = 0, written = 0;
		for (int y = 0; y < 4; y++)
			for (int x = 0; x < 8; x++) {
				int in = x < 6 && y < 3;
				uint32_t want = !in ? 0xEEEEEEEEu : ops[i] == 0 ? 2 * A[y][x] + 5 * B[y][x] + 1 :
				                7 * A[y][x] / B[y][x] + 1, have;
				memcpy(&have, obj(TD) + y * 256 + x * 4, 4);
				written += in;
				if (have != want) {
					if (bad < 6)
						printf("  opType %u dst (%d,%d): got %u want %u\n", ops[i], x, y, have, want);
					bad++;
				}
			}
		printf("241-constant dispatch opType %u (%s): %d texels written, %d wrong, the clipped rest untouched\n",
		       ops[i], ops[i] ? "7 * A / B + 1" : "2A + 5B + 1", written, bad);
		CHECK(bad == 0, "241-constant dispatch opType %u: %d texels wrong", ops[i], bad);
	}
	CHECK(!st->error, "constants: slot error %d op %#x", st->error, st->error_op);
	static const uint32_t hs[] = { 144, 145, 146, 141, 142, 143, 140, 150, 151, 152, 153, 154 };
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 0, 0 };
	for (unsigned i = 0; i < sizeof(hs) / sizeof(hs[0]); i++) {
		d1.handle = hs[i];
		put(&d1);
	}
	kick();
	struct umtl_stats sx;
	stats_query(1301, &sx);
	CHECK(!st->error, "constants teardown error %d op %#x", st->error, st->error_op);
	CHECK(mtld_mem_release(L, 0, MEM2_ID) == 0, "mem release (constants)");
}

/* ------------------------------------------------------------------ 0.6: linked functions */
#define MEM3_ID 0x80000003u              /* guest RAM [24M, 32M) after compute's object is gone: the RenderBox copies */

/* FUNCTION_CREATE with a specializedName (UMTL_FN_AS_NAME) */
static void put_fn_as(uint32_t handle, uint32_t lib, const char *name, const char *as)
{
	uint8_t rec[8 + 16 + 2 * 264 + 16];
	memset(rec, 0, sizeof(rec));
	uint32_t nl = (uint32_t)strlen(name), al = (uint32_t)strlen(as);
	uint32_t at = (uint32_t)((sizeof(struct umtl_function_create) + nl + 7) & ~7u), sz = at + ((8 + al + 7) & ~7u);
	struct umtl_function_create f = { { UMTL_OP_FUNCTION_CREATE, 0, sz }, handle, lib, nl, 0, UMTL_FN_AS_NAME };
	memcpy(rec, &f, sizeof(f));
	memcpy(rec + sizeof(f), name, nl);
	memcpy(rec + at, &al, 4);
	memcpy(rec + at + 8, as, al);
	put(rec);
}

static void put_links(uint32_t pso, uint32_t fn, uint32_t stage, uint32_t list)
{
	struct { struct umtl_pso_links h; struct umtl_link e; } r = {
		{ { UMTL_OP_PSO_LINKS, 0, sizeof(r) }, pso, 1 }, { fn, (uint8_t)stage, (uint8_t)list, 0 } };
	put(&r);
}

static void link_pso(struct umtl_render_pso_create *pc, uint32_t handle, uint32_t cookie)
{
	pso_rec(pc, handle, cookie);
	pc->vertex_fn = 71;
	pc->fragment_fn = 72;
	pc->flags = 0;                     /* RenderBox's custom effect pulls its quad from buffer 0: no vertex descriptor */
	pc->nlayouts = pc->nattrs = 0;
	memset(pc->layout, 0, sizeof(pc->layout));
	memset(pc->attr, 0, sizeof(pc->attr));
}

/* RenderBox's custom_effect_vertex / custom_effect_fragment call custom_fn, a visible function the app links (here
   distanceGradient_v1 named custom_fn, as RenderBox does): refused without the link, built with it (from the
   pipeline's own library, then from a second library with other bytes: the broker's copy), drawn without a skip */
static void linked(const char *path)
{
	FILE *f = fopen(path, "rb");
	CHECK(f != NULL, "open %s", path);
	if (!f)
		return;
	struct mtld_seg seg = { SEG_K, 8u << 20 };
	CHECK(mtld_mem_import(L, 0, MEM3_ID, MTLD_MEMF_COHERENT, &seg, 1) == 0, "mem import (linked)");
	size_t len = fread(ram + SEG_K, 1, (4u << 20) - 64, f);
	fclose(f);
	CHECK(len > 0 && len < (4u << 20) - 64, "RenderBox library size %zu", len);
	memcpy(ram + SEG_K + (4u << 20), ram + SEG_K, len);       /* the same library with 16 more bytes: another one */
	memset(ram + SEG_K + (4u << 20) + len, 0, 16);
	struct umtl_stats s0;
	stats_query(1100, &s0);
	struct umtl_library_create lc = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc) }, 70, MEM3_ID, 0, len };
	put(&lc);
	struct umtl_library_create lc2 = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc2) }, 77, MEM3_ID, 4u << 20, len + 16 };
	put(&lc2);
	put_fn(71, 70, "custom_effect_vertex");
	put_fn(72, 70, "custom_effect_fragment");
	put_fn_as(73, 70, "distanceGradient_v1", "custom_fn");
	put_fn_as(79, 77, "distanceGradient_v1", "custom_fn");
	struct umtl_render_pso_create pc;
	link_pso(&pc, 75, 111);            /* without the link: the translator's refusal */
	put(&pc);
	put_links(74, 73, UMTL_STAGE_FRAGMENT, UMTL_LINK_FUNCTIONS);
	link_pso(&pc, 74, 110);
	put(&pc);
	kick();
	struct umtl_resp_pso rp;
	int got = wait_pso(111, &rp);
	CHECK(got && rp.status == -45 && strstr(rp.msg, "custom_fn"), "unlinked pipeline: got %d status %d: %.200s", got,
	      got ? rp.status : 0, got ? rp.msg : "");
	if (got)
		printf("linked: without the link, status %d: %.160s\n", rp.status, rp.msg);
	got = wait_pso(110, &rp);
	CHECK(got && rp.status == 0 && !strstr(rp.msg, "FALLBACK"), "linked pipeline: got %d status %d: %.200s", got,
	      got ? rp.status : 0, got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("linked pipeline (custom_fn = distanceGradient_v1, same library): %.2f ms host translate+build (cached "
	       "%u%s): %s\n", rp.translate_ns / 1e6, rp.cached, rp.cached == 2 ? ": disk cache" : "", rp.msg);
	const char *exp = getenv("XNU_UM_TEST_EXPECT_CACHE");
	if (exp && *exp)
		CHECK(rp.cached == (uint32_t)atoi(exp), "first linked pipeline cached %u, expected %s", rp.cached, exp);
	put_links(76, 73, UMTL_STAGE_FRAGMENT, UMTL_LINK_FUNCTIONS);   /* the same again: the per-VM cache */
	link_pso(&pc, 76, 112);
	put(&pc);
	put_links(80, 79, UMTL_STAGE_FRAGMENT, UMTL_LINK_FUNCTIONS);   /* from the other library */
	link_pso(&pc, 80, 113);
	put(&pc);
	put_links(81, 73, UMTL_STAGE_FRAGMENT, UMTL_LINK_BINARY);      /* binaryFunctions: planned */
	link_pso(&pc, 81, 114);
	put(&pc);
	kick();
	got = wait_pso(112, &rp);
	CHECK(got && rp.status == 0 && rp.cached == 1, "linked again: got %d status %d cached %u", got,
	      got ? rp.status : 0, got ? rp.cached : 0);
	got = wait_pso(114, &rp);         /* answered at once (refused before any build), so before 113 */
	CHECK(got && rp.status == -45 && strstr(rp.msg, "binary linked functions planned"),
	      "binary link: got %d status %d: %.200s", got, got ? rp.status : 0, got ? rp.msg : "");
	got = wait_pso(113, &rp);
	CHECK(got && rp.status == 0, "linked from another library: got %d status %d: %.200s", got, got ? rp.status : 0,
	      got ? rp.msg : "");
	if (got)
		printf("linked pipeline (custom_fn from a second library): status %d, cached %u: %.160s\n", rp.status,
		       rp.cached, rp.msg);
	/* draw the quad through both linked pipelines: buffer 0 of the vertex stage (axes, origin, z, texture
	   coordinate transform: 13 floats) and of the fragment stage (the effect's parameters) */
	const uint64_t PB = (3u << 20) + (896u << 10);
	struct umtl_buffer_create pb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(pb) }, 78, MEM_ID, PB, 4096,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&pb);
	const float vq[13] = { 2, 0, 0, 2, -1, -1, 0, 1, 0, 0, 1, 0, 0 };
	memcpy(obj(PB), vq, sizeof(vq));
	float fp[64];
	for (int i = 0; i < 64; i++)
		fp[i] = 0.5f;
	memcpy(obj(PB + 256), fp, sizeof(fp));
	const uint16_t half_one[2] = { 0x3c00, 0x3c00 };
	memcpy(obj(PB + 256 + 52), half_one, 4);
	uint64_t wait_ns = 0;
	int changed[2] = { 0, 0 };
	for (int k = 0; k < 2; k++) {
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 51000u + (uint32_t)k, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 1;
		rb.color[0] = (struct umtl_color_att){ 2, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 1 } };
		put(&rb);
		struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, k ? 80 : 74, 0 };
		put(&sp);
		struct umtl_set_buffer sv = { { UMTL_OP_SET_BUFFER, 0, sizeof(sv) }, UMTL_STAGE_VERTEX, 0, 78, 0, 0 };
		put(&sv);
		struct umtl_set_buffer sf = { { UMTL_OP_SET_BUFFER, 0, sizeof(sf) }, UMTL_STAGE_FRAGMENT, 0, 78, 0, 256 };
		put(&sf);
		struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE_STRIP, 0, 4, 1, 0, 0 };
		put(&dr);
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		struct umtl_copy_tex_buf ct;
		memset(&ct, 0, sizeof(ct));
		ct.h = (struct umgpu_rec_hdr){ UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(ct) };
		ct.texture = 2; ct.buffer = 1; ct.w = 256; ct.hgt = 256; ct.d = 1; ct.bytes_per_row = 1024;
		put(&ct);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 51000u + (uint32_t)k, 3, (uint64_t)k + 1 };
		put(&cm);
		kick();
		if (!wait_fence(3, (uint64_t)k + 1, &wait_ns)) {
			CHECK(0, "linked draw %d: fence wait failed (error %d op %#x)", k, st->error, st->error_op);
			return;
		}
		const uint8_t *px = obj(0);
		for (int i = 0; i < 256 * 256; i++)
			changed[k] += px[4 * i] || px[4 * i + 1] || px[4 * i + 2] || px[4 * i + 3] != 255;
	}
	struct umtl_stats s1;
	stats_query(1101, &s1);
	printf("linked draws: %llu recorded, %llu skipped; pixels the effect changed from the clear color: %d (own "
	       "library), %d (second library)\n", (unsigned long long)(s1.draws - s0.draws),
	       (unsigned long long)(s1.draws_skipped - s0.draws_skipped), changed[0], changed[1]);
	CHECK(s1.draws - s0.draws == 2 && s1.draws_skipped == s0.draws_skipped, "linked draws %llu skipped %llu",
	      (unsigned long long)(s1.draws - s0.draws), (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	CHECK(changed[0] == changed[1], "the two linked pipelines drew differently: %d vs %d", changed[0], changed[1]);
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 74, 0 };
	put(&d1);
	static const uint32_t hs[] = { 75, 76, 80, 81, 71, 72, 73, 79, 78, 70, 77 };
	for (unsigned i = 0; i < sizeof(hs) / sizeof(hs[0]); i++) {
		d1.handle = hs[i];
		put(&d1);
	}
	kick();
	struct umtl_stats s2;
	stats_query(1102, &s2);
	CHECK(!st->error, "linked teardown error %d op %#x", st->error, st->error_op);
	CHECK(mtld_mem_release(L, 0, MEM3_ID) == 0, "mem release (linked)");
}

/* ------------------------------------------------------------------ h9: RenderBox path coverage */
/* RenderBox fills a path by summing signed coverage into an RG16Float target (blend one + one): path_exterior draws,
   per flattened edge, the quad from the edge to the path's right bound (urx), path_interior the fan of the flattened
   path from its origin. Both index their quads (4 vertices each, vid >> 2 the piece, vid & 3 the corner) as triangle
   strips separated by the restart index 0xffff, which Metal always honors: without restart the 0xffff index is
   vertex 65535, an off-screen corner joined to its neighbours, and the shape comes out as slivers (h9). The path
   here: a 100 x 100 rounded rect with corners of radius 22 at (14, 14) of a 128 x 128 target, as RenderBox's
   CubicSegment list (shader_state 0: cubic segments), checked against the coverage of the same flattened outline. */
#define RB_N 128
struct rbseg { float p0[2], p1[2], p2[2], p3[2]; int n; };

static int rb_squircle(struct rbseg sg[8])
{
	const float lo = 14, hi = 114, r = 22, k = 0.5523f * 22;
	const float c[8][4][2] = {
		{ { lo + r, lo }, { 0 }, { 0 }, { hi - r, lo } },
		{ { hi - r, lo }, { hi - r + k, lo }, { hi, lo + r - k }, { hi, lo + r } },
		{ { hi, lo + r }, { 0 }, { 0 }, { hi, hi - r } },
		{ { hi, hi - r }, { hi, hi - r + k }, { hi - r + k, hi }, { hi - r, hi } },
		{ { hi - r, hi }, { 0 }, { 0 }, { lo + r, hi } },
		{ { lo + r, hi }, { lo + r - k, hi }, { lo, hi - r + k }, { lo, hi - r } },
		{ { lo, hi - r }, { 0 }, { 0 }, { lo, lo + r } },
		{ { lo, lo + r }, { lo, lo + r - k }, { lo + r - k, lo }, { lo + r, lo } },
	};
	int total = 0;
	for (int i = 0; i < 8; i++) {
		memcpy(sg[i].p0, c[i][0], 8);
		memcpy(sg[i].p3, c[i][3], 8);
		if (i & 1) {
			memcpy(sg[i].p1, c[i][1], 8);
			memcpy(sg[i].p2, c[i][2], 8);
			sg[i].n = 8;
		} else {   /* a line as a cubic */
			for (int a = 0; a < 2; a++) {
				sg[i].p1[a] = c[i][0][a] + (c[i][3][a] - c[i][0][a]) / 3;
				sg[i].p2[a] = c[i][0][a] + 2 * (c[i][3][a] - c[i][0][a]) / 3;
			}
			sg[i].n = 4;
		}
		total += sg[i].n;
	}
	return total;
}

static float rb_half(uint16_t h)
{
	int e = (h >> 10) & 31, m = h & 1023;
	float v = e == 0 ? m / 16777216.0f : (1024 + m) / 1024.0f;
	for (int i = 15; i < e; i++)
		v *= 2;
	for (int i = e; i < 15 && e; i++)
		v /= 2;
	return h & 0x8000 ? -v : v;
}

/* coverage of pixel (x, y) by the flattened outline poly[n], 8 x 8 samples, even-odd */
static float rb_ref(const float (*poly)[2], int n, int x, int y)
{
	int in = 0;
	for (int sy = 0; sy < 8; sy++)
		for (int sx = 0; sx < 8; sx++) {
			float px = x + (sx + 0.5f) / 8, py = y + (sy + 0.5f) / 8;
			int c = 0;
			for (int i = 0; i < n; i++) {
				const float *a = poly[i], *b = poly[(i + 1) % n];
				if ((a[1] > py) != (b[1] > py) && px < a[0] + (py - a[1]) * (b[0] - a[0]) / (b[1] - a[1]))
					c = !c;
			}
			in += c;
		}
	return in / 64.0f;
}

static void rbpath(const char *path)
{
	FILE *f = fopen(path, "rb");
	CHECK(f != NULL, "open %s", path);
	if (!f)
		return;
	struct mtld_seg seg = { SEG_K, 8u << 20 };
	CHECK(mtld_mem_import(L, 0, MEM3_ID, MTLD_MEMF_COHERENT, &seg, 1) == 0, "mem import (rbpath)");
	size_t len = fread(ram + SEG_K, 1, (4u << 20) - 64, f);
	fclose(f);
	CHECK(len > 0 && len < (4u << 20) - 64, "RenderBox library size %zu", len);
	struct umtl_stats s0;
	stats_query(1300, &s0);
	struct umtl_library_create lc = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc) }, 180, MEM3_ID, 0, len };
	put(&lc);
	/* the four path functions with RB::Shader::Constant::_shader_state (index 0, uint4) = 0 */
	static const char *const fnn[4] = { "path_exterior_vertex", "path_exterior_fragment", "path_interior_vertex",
	                                    "path_interior_fragment" };
	for (uint32_t i = 0; i < 4; i++) {
		uint8_t rec[8 + 16 + 64 + sizeof(struct umtl_fconst)];
		memset(rec, 0, sizeof(rec));
		uint32_t nl = (uint32_t)strlen(fnn[i]), at = (uint32_t)((sizeof(struct umtl_function_create) + nl + 7) & ~7u);
		memcpy(rec + sizeof(struct umtl_function_create), fnn[i], nl);
		struct umtl_fconst c;
		memset(&c, 0, sizeof(c));
		c.type = 36;                   /* UInt4 */
		memcpy(rec + at, &c, sizeof(c));
		struct umtl_function_create fc = { { UMTL_OP_FUNCTION_CREATE, 0, at + (uint32_t)sizeof(c) }, 181 + i, 180, nl,
		                                   1, 0 };
		memcpy(rec, &fc, sizeof(fc));
		put(rec);
	}
	struct umtl_render_pso_create pc;
	for (uint32_t k = 0; k < 2; k++) {
		pso_rec(&pc, 185 + k, 130 + k);
		pc.vertex_fn = 181 + 2 * k;
		pc.fragment_fn = 182 + 2 * k;
		pc.flags = 0;
		pc.nlayouts = pc.nattrs = 0;
		memset(pc.layout, 0, sizeof(pc.layout));
		memset(pc.attr, 0, sizeof(pc.attr));
		pc.ncolor = 2;
		pc.color[0] = (struct umtl_color_blend){ 80, 0, 0, 0, 0, 0, 0, 0, 0 };   /* BGRA8Unorm, not written */
		pc.color[1] = (struct umtl_color_blend){ 65, 0xf, 1, 0, 0, 1, 1, 1, 1 }; /* RG16Float, one + one, add */
		put(&pc);
	}
	kick();
	struct umtl_resp_pso rp;
	for (uint32_t k = 0; k < 2; k++) {
		int got = wait_pso(130 + k, &rp);
		CHECK(got && rp.status == 0 && !strstr(rp.msg, "FALLBACK"), "%s pipeline: got %d status %d: %.200s",
		      k ? "path_interior" : "path_exterior", got, got ? rp.status : 0, got ? rp.msg : "");
		if (!got || rp.status)
			return;
	}
	/* buffers in MEM3 past the library: globals at 6 MiB, segments at +256, indices at +4096; readback at 7 MiB */
	const uint64_t B = 6u << 20, RB = 7u << 20;
	struct umtl_buffer_create bc = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(bc) }, 187, MEM3_ID, B, 8192,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&bc);
	struct umtl_buffer_create rbc = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(rbc) }, 188, MEM3_ID, RB, RB_N * RB_N * 4,
	                                  UMTL_STORAGE_SHARED, 0 };
	put(&rbc);
	uint8_t *mem = ram + SEG_K;
	/* PathGlobals: path_matrix (identity), two_over_size, origin, depth, urx, arg */
	const float g[13] = { 1, 0, 0, 1, 0, 0, 2.0f / RB_N, 2.0f / RB_N, 64, 64, 0.5f, 120, 0.75f };
	memcpy(mem + B, g, sizeof(g));
	struct rbseg sg[8];
	int total = rb_squircle(sg);
	/* CubicSegment[0]: count = segments, recip_n (as int) = pieces, p3 = the start; then each segment: its first
	   piece, 1/n, p1 p2 p3 */
	uint8_t *sp = mem + B + 256;
	int32_t hdr[2] = { 8, total };
	memset(sp, 0, 32);
	memcpy(sp, hdr, 8);
	memcpy(sp + 24, sg[0].p0, 8);
	for (int i = 0, at = 0; i < 8; at += sg[i].n, i++) {
		uint8_t *e = sp + 32 * (i + 1);
		float rn = 1.0f / (float)sg[i].n;
		memcpy(e, &at, 4);
		memcpy(e + 4, &rn, 4);
		memcpy(e + 8, sg[i].p1, 8);
		memcpy(e + 16, sg[i].p2, 8);
		memcpy(e + 24, sg[i].p3, 8);
	}
	/* 21 quads per instance (interior), 13 (exterior): strips of 4 separated by 0xffff */
	uint16_t *ix = (uint16_t *)(void *)(mem + B + 4096);
	for (int q = 0; q < 21; q++) {
		const uint16_t s5[5] = { (uint16_t)(4 * q), (uint16_t)(4 * q + 1), (uint16_t)(4 * q + 3), (uint16_t)(4 * q + 2),
		                         0xffff };
		memcpy(ix + 5 * q, s5, sizeof(s5));
	}
	/* the reference: the outline flattened as the shaders flatten it (each segment's n chords) */
	static float poly[64][2];
	int np = 0;
	for (int i = 0; i < 8; i++)
		for (int j = 0; j < sg[i].n; j++) {
			float t = (float)j / (float)sg[i].n, u = 1 - t;
			for (int a = 0; a < 2; a++)
				poly[np][a] = u * u * u * sg[i].p0[a] + 3 * u * u * t * sg[i].p1[a] + 3 * u * t * t * sg[i].p2[a] +
				              t * t * t * sg[i].p3[a];
			np++;
		}
	static float ref[RB_N * RB_N];
	double rarea = 0;
	for (int y = 0; y < RB_N; y++)
		for (int x = 0; x < RB_N; x++)
			rarea += ref[y * RB_N + x] = rb_ref((const float (*)[2])poly, np, x, y);
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.type = UMTL_TEX_2D; tc.width = RB_N; tc.height = RB_N; tc.depth = 1;
	tc.mip_levels = 1; tc.array_length = 1; tc.sample_count = 1; tc.usage = UMTL_USAGE_RENDER_TARGET;
	tc.storage = UMTL_STORAGE_PRIVATE;
	tc.handle = 189; tc.pixel_format = 80;
	put(&tc);
	tc.handle = 190; tc.pixel_format = 65;
	put(&tc);
	uint64_t wait_ns = 0;
	for (uint32_t k = 0; k < 2; k++) {
		const uint32_t per = k ? 21 : 13;
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 52000u + k, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 2;
		rb.color[0] = (struct umtl_color_att){ 189, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 1 } };
		rb.color[1] = (struct umtl_color_att){ 190, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 0, 0, 0, 0 } };
		put(&rb);
		struct umtl_destroy sp2 = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp2) }, 185 + k, 0 };
		put(&sp2);
		struct umtl_set_buffer s0b = { { UMTL_OP_SET_BUFFER, 0, sizeof(s0b) }, UMTL_STAGE_VERTEX, 0, 187, 0, 0 };
		put(&s0b);
		struct umtl_set_buffer s1b = { { UMTL_OP_SET_BUFFER, 0, sizeof(s1b) }, UMTL_STAGE_VERTEX, 1, 187, 0, 256 };
		put(&s1b);
		struct umtl_draw_indexed di = { { UMTL_OP_DRAW_INDEXED, 0, sizeof(di) }, UMTL_PRIM_TRIANGLE_STRIP, 0, 187,
		                                5 * per, 4096, (uint32_t)(total + (int)per - 1) / per, 0, 0, 0 };
		put(&di);
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		struct umtl_copy_tex_buf ct;
		memset(&ct, 0, sizeof(ct));
		ct.h = (struct umgpu_rec_hdr){ UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(ct) };
		ct.texture = 190; ct.buffer = 188; ct.w = RB_N; ct.hgt = RB_N; ct.d = 1; ct.bytes_per_row = RB_N * 4;
		put(&ct);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 52000u + k, 3, 2001u + k };
		put(&cm);
		kick();
		if (!wait_fence(3, 2001u + k, &wait_ns)) {
			CHECK(0, "rbpath draw %u: fence wait failed (error %d op %#x)", k, st->error, st->error_op);
			return;
		}
		/* coverage is in .y; this outline winds so that exterior sums to -1 inside and interior to +1 */
		int bad = 0, cov = 0;
		double area = 0, worst = 0;
		for (int y = 0; y < RB_N; y++)
			for (int x = 0; x < RB_N; x++) {
				uint16_t hv[2];
				memcpy(hv, mem + RB + 4 * (y * RB_N + x), 4);
				float v = rb_half(hv[1]), a = v < 0 ? -v : v, r = ref[y * RB_N + x];
				area += a;
				cov += a >= 0.5f;
				/* exterior: analytic coverage; interior: aliased (each pixel center in or out), edges not checked */
				float e = a > r ? a - r : r - a;
				if (k && r > 0.02f && r < 0.98f)
					continue;
				if (e > (k ? 0.5f : 0.2f)) {
					if (bad < 4)
						printf("  rbpath %s px (%d,%d): coverage %.3f, reference %.3f\n",
						       k ? "interior" : "exterior", x, y, v, r);
					bad++;
				}
				if (e > worst)
					worst = e;
			}
		printf("rbpath %s (strips with restart, %u instances): %d px covered (%.1f%%), area %.1f vs reference %.1f, %d "
		       "px wrong, worst %.3f\n", k ? "path_interior" : "path_exterior", (total + per - 1) / per, cov,
		       100.0 * cov / (RB_N * RB_N), area, rarea, bad, worst);
		CHECK(bad == 0 && area > rarea * 0.99 && area < rarea * 1.01, "rbpath %s: %d px wrong, area %.1f vs %.1f",
		      k ? "path_interior" : "path_exterior", bad, area, rarea);
	}
	struct umtl_stats s1;
	stats_query(1301, &s1);
	CHECK(s1.draws - s0.draws == 2 && s1.draws_skipped == s0.draws_skipped, "rbpath draws %llu skipped %llu",
	      (unsigned long long)(s1.draws - s0.draws), (unsigned long long)(s1.draws_skipped - s0.draws_skipped));
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 185, 0 };
	put(&d1);
	static const uint32_t hs[] = { 186, 181, 182, 183, 184, 187, 188, 189, 190, 180 };
	for (unsigned i = 0; i < sizeof(hs) / sizeof(hs[0]); i++) {
		d1.handle = hs[i];
		put(&d1);
	}
	kick();
	struct umtl_stats s2;
	stats_query(1302, &s2);
	CHECK(!st->error, "rbpath teardown error %d op %#x", st->error, st->error_op);
	CHECK(mtld_mem_release(L, 0, MEM3_ID) == 0, "mem release (rbpath)");
}

/* ------------------------------------------------------------------ 0.7: stitched libraries */
/* a graph record: name, nodes, arguments, dependencies (each part padded to 8) */
static uint32_t sgraph_put(uint8_t *out, const char *name, uint16_t flags, uint16_t output, uint32_t nn,
                           const struct umtl_stitch_node *nd, uint32_t na, const struct umtl_stitch_arg *ar, uint32_t ndp,
                           const uint16_t *dp)
{
	struct umtl_stitch_graph g = { 0, (uint16_t)nn, (uint16_t)na, (uint16_t)ndp, output, flags, (uint16_t)strlen(name) };
	uint32_t at = sizeof(g);
	memcpy(out + at, name, g.name_len);
	at += (g.name_len + 7u) & ~7u;
	memcpy(out + at, nd, nn * sizeof(*nd));
	at += (nn * (uint32_t)sizeof(*nd) + 7) & ~7u;
	memcpy(out + at, ar, na * sizeof(*ar));
	at += na * (uint32_t)sizeof(*ar);
	if (ndp)
		memcpy(out + at, dp, ndp * 2u);
	at += (ndp * 2u + 7) & ~7u;
	g.size = at;
	memcpy(out, &g, sizeof(g));
	return at;
}

/* The Core Image shape of a stitched kernel (CIKernel's "stitchable" path): node functions of
   ci_stdlib_stitchable.metallib, arguments from one constant buffer (a float4x4 at 0, the output rect at 64, a
   float3x3 at 128), two textures, a sampler and the thread position:
     n0 = _ci_early_out(gid, M)                         any(uint2(M[3].zw) <= gid)
     n1 = return if n0
     n2 = _ci_init_destcoord(gid, rect, M)  (after n1)  M[3].xy scale, M[0..1] the transform
     n3 = _ci_read_pixel(tex0, smp0, n2, C)             sample at (dot((n2,1), C[0]), dot((n2,1), C[1]))
     _ci_write_pixel(tex1, n3, gid, rect)               writes at rect.xy + gid (rect.w >= 0: no flip)
   With M[3] = (1, 1, 12, 6), the identity transform, rect (0, 0, 16, 8) and C a horizontal flip of normalized
   coordinates, dst(x, y) = src(15 - x, y) for x < 12, y < 6 and the rest of the 16x8 target untouched. The node
   functions' handles go before the pipeline is made (the stitched library holds them). Then refusals: a stitched
   visible function as a kernel, a stitched function in a render pipeline, a graph whose node takes other arguments
   (the translator's refusal). */
static void stitched(const char *dir)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/ci_stdlib_stitchable.metallib", dir);
	struct mtld_seg seg = { SEG_K, SEG_K_LEN };
	CHECK(mtld_mem_import(L, 0, MEM2_ID, MTLD_MEMF_COHERENT, &seg, 1) == 0, "mem import (stitched)");
	struct umtl_stats s0;
	stats_query(1201, &s0);
	if (!kernel_lib(path, 120))
		return;
	static const char *const fnn[4] = { "_ci_early_out", "_ci_init_destcoord", "_ci_read_pixel", "_ci_write_pixel" };
	for (uint32_t i = 0; i < 4; i++)
		put_fn(121 + i, 120, fnn[i]);
	enum { NODE = UMTL_SARG_NODE, ADDR = UMTL_SARG_BUFFER_ADDRESS, TEX = UMTL_SARG_TEXTURE, SMP = UMTL_SARG_SAMPLER,
	       TPIG = UMTL_SARG_THREAD_POSITION_IN_GRID };
	const uint8_t D = UMTL_SARG_DEREF;
	const struct umtl_stitch_node kn[5] = {
		{ 0, UMTL_SNODE_CALL, 2, 0, 0, 0, 0 },
		{ UMTL_STITCH_NONE, UMTL_SNODE_EARLY_RETURN, 1, 2, 0, 0, 0 },
		{ 1, UMTL_SNODE_CALL, 3, 3, 1, 0, 0 },
		{ 2, UMTL_SNODE_CALL, 4, 6, 0, 0, 0 },
		{ 3, UMTL_SNODE_CALL, 4, 10, 0, 0, 0 },
	};
	const struct umtl_stitch_arg ka[14] = {
		{ TPIG, 0, 0, 0, 0 }, { ADDR, D, 0, 0, 0 },                              /* n0 */
		{ NODE, 0, 0, 0, 0 },                                                    /* n1 */
		{ TPIG, 0, 0, 0, 0 }, { ADDR, D, 0, 0, 64 }, { ADDR, D, 0, 0, 0 },      /* n2 */
		{ TEX, 0, 0, 0, 0 }, { SMP, 0, 0, 0, 0 }, { NODE, 0, 2, 0, 0 }, { ADDR, D, 0, 0, 128 },   /* n3 */
		{ TEX, 0, 0, 1, 0 }, { NODE, 0, 3, 0, 0 }, { TPIG, 0, 0, 0, 0 }, { ADDR, D, 0, 0, 64 },   /* n4 */
	};
	const uint16_t kd[1] = { 1 };
	/* a visible graph (a plain call), and a kernel whose read_pixel lacks its matrix */
	const struct umtl_stitch_node vn[1] = { { 1, UMTL_SNODE_CALL, 3, 0, 0, 0, 0 } };
	const struct umtl_stitch_arg va[3] = { { UMTL_SARG_INPUT, 0, 0, 0, 0 }, { UMTL_SARG_INPUT, 0, 0, 1, 0 },
	                                       { UMTL_SARG_INPUT, 0, 0, 2, 0 } };
	const struct umtl_stitch_node bn[2] = { { 2, UMTL_SNODE_CALL, 3, 0, 0, 0, 0 }, { 3, UMTL_SNODE_CALL, 4, 3, 0, 0, 0 } };
	const struct umtl_stitch_arg ba[7] = {
		{ TEX, 0, 0, 0, 0 }, { SMP, 0, 0, 0, 0 }, { ADDR, D, 0, 0, 64 },
		{ TEX, 0, 0, 1, 0 }, { NODE, 0, 0, 0, 0 }, { TPIG, 0, 0, 0, 0 }, { ADDR, D, 0, 0, 64 },
	};
	static uint8_t rec[4096];
	memset(rec, 0, sizeof(rec));
	struct umtl_stitched_library sl = { { UMTL_OP_STITCHED_LIBRARY_CREATE, 0, 0 }, 125, 4, 3 };
	uint32_t at = sizeof(sl);
	for (uint32_t i = 0; i < 4; i++) {
		uint32_t h = 121 + i;
		memcpy(rec + at + 4 * i, &h, 4);
	}
	at += 16;
	at += sgraph_put(rec + at, "ci_flip", UMTL_STITCH_KERNEL, 4, 5, kn, 14, ka, 1, kd);
	at += sgraph_put(rec + at, "ci_visible", 0, 0, 1, vn, 3, va, 0, NULL);
	at += sgraph_put(rec + at, "ci_bad", UMTL_STITCH_KERNEL, UMTL_STITCH_NONE, 2, bn, 7, ba, 0, NULL);
	sl.h.size = at;
	memcpy(rec, &sl, sizeof(sl));
	put(rec);
	struct umtl_destroy d1 = { { UMTL_OP_DESTROY, 0, sizeof(d1) }, 121, 0 };
	for (uint32_t h = 121; h <= 124; h++) {      /* the stitched library holds its functions */
		d1.handle = h;
		put(&d1);
	}
	put_fn(126, 125, "ci_flip");
	cpso_rec(127, 201, 126, 0);
	uint64_t tp = now_ns();
	kick();
	struct umtl_resp_pso rp;
	int got = wait_pso(201, &rp);
	tp = now_ns() - tp;
	CHECK(got && rp.status == 0, "stitched pipeline: got %d status %d: %.200s", got, got ? rp.status : 0,
	      got ? rp.msg : "");
	if (!got || rp.status)
		return;
	printf("stitched pipeline ci_flip (5 nodes, 4 functions of ci_stdlib_stitchable): %.2f ms round trip, %.2f ms "
	       "host translate+build (cached %u%s): %s\n", tp / 1e6, rp.translate_ns / 1e6, rp.cached,
	       rp.cached == 2 ? ": disk cache" : "", rp.msg);
	const char *exp = getenv("XNU_UM_TEST_EXPECT_CACHE");
	if (exp && *exp)
		CHECK(rp.cached == (uint32_t)atoi(exp), "stitched pipeline cached %u, expected %s", rp.cached, exp);
	cpso_rec(128, 202, 126, 0);
	kick();
	got = wait_pso(202, &rp);
	CHECK(got && rp.status == 0 && rp.cached == 1, "cached stitched pipeline: got %d status %d cached %u", got,
	      got ? rp.status : 0, got ? rp.cached : 0);
	const uint64_t TS = (3u << 20) + (880u << 10), TD = (3u << 20) + (888u << 10), TB = (3u << 20) + (896u << 10);
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = 129; tc.mem = MEM_ID; tc.offset = TS; tc.bytes_per_row = 256; tc.type = UMTL_TEX_2D;
	tc.pixel_format = 70; tc.width = 16; tc.height = 8; tc.depth = 1; tc.mip_levels = 1; tc.array_length = 1;
	tc.sample_count = 1; tc.usage = UMTL_USAGE_SHADER_READ; tc.storage = UMTL_STORAGE_SHARED;   /* RGBA8Unorm */
	put(&tc);
	tc.handle = 130; tc.offset = TD; tc.usage = UMTL_USAGE_SHADER_WRITE;
	put(&tc);
	struct umtl_sampler_create sc;
	memset(&sc, 0, sizeof(sc));
	sc.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(sc) };
	sc.handle = 131; sc.max_anisotropy = 1; sc.normalized = 1; sc.lod_max = 1000.0f;   /* nearest, clamp to edge */
	put(&sc);
	struct umtl_buffer_create cb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(cb) }, 132, MEM_ID, TB, 256,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&cb);
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 16; x++) {
			const uint8_t px[4] = { (uint8_t)(x * 16 + 3), (uint8_t)(y * 32 + 5), (uint8_t)(x * 5 + y * 7), 255 };
			memcpy(obj(TS) + y * 256 + x * 4, px, 4);
		}
	for (int y = 0; y < 8; y++)
		memset(obj(TD) + y * 256, 0xEE, 64);
	const float args[44] = {
		1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 0, 0,  1, 1, 12, 6,     /* M: identity transform, scale 1, early out 12x6 */
		0, 0, 16, 8,                                            /* the output rect */
		0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0,                   /* (80..128) */
		-1.0f / 16, 0, 1, 0,  0, 1.0f / 8, 0, 0,  0, 0, 1, 0,   /* C: u = 1 - x / 16, v = y / 8 */
	};
	memset(obj(TB), 0, 256);
	memcpy(obj(TB), args, sizeof(args));
	const uint32_t tex[2] = { 129, 130 }, g[3] = { 2, 1, 1 }, t[3] = { 8, 8, 1 }, z3[3] = { 0, 0, 0 };
	if (!compute_cb(50200, 1000, 127, 132, 0, tex, 131, g, t, z3))   /* fence 2: above what compute() used */
		return;
	int bad = 0, written = 0;
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 16; x++) {
			int in = x < 12 && y < 6;
			const uint8_t *have = obj(TD) + y * 256 + x * 4, *src = obj(TS) + y * 256 + (15 - x) * 4;
			static const uint8_t ee[4] = { 0xEE, 0xEE, 0xEE, 0xEE };
			const uint8_t *want = in ? src : ee;
			written += in;
			if (memcmp(have, want, 4)) {
				if (bad < 6)
					printf("  stitched dst (%d,%d): got %02x%02x%02x%02x want %02x%02x%02x%02x\n", x, y, have[0],
					       have[1], have[2], have[3], want[0], want[1], want[2], want[3]);
				bad++;
			}
		}
	printf("stitched ci_flip: 16x8 RGBA8 target, %d texels written as src(15 - x, y), %d wrong, the early-out "
	       "region (x >= 12 or y >= 6) untouched\n", written, bad);
	CHECK(bad == 0, "stitched ci_flip: %d texels wrong", bad);
	/* refusals: answers with a status, never a slot error */
	put_fn(133, 125, "ci_visible");
	cpso_rec(134, 203, 133, 0);
	kick();
	got = wait_pso(203, &rp);
	CHECK(got && rp.status != 0, "stitched visible function as a kernel: got %d status %d", got, got ? rp.status : 0);
	if (got)
		printf("stitched refusal (visible function as a kernel): status %d: %.200s\n", rp.status, rp.msg);
	struct umtl_render_pso_create pc;
	pso_rec(&pc, 135, 204);
	pc.vertex_fn = 126;
	pc.fragment_fn = 126;
	put(&pc);
	kick();
	got = wait_pso(204, &rp);
	CHECK(got && rp.status != 0, "stitched function in a render pipeline: got %d status %d", got, got ? rp.status : 0);
	if (got)
		printf("stitched refusal (render pipeline): status %d: %.200s\n", rp.status, rp.msg);
	put_fn(136, 125, "ci_bad");
	cpso_rec(137, 205, 136, 0);
	kick();
	got = wait_pso(205, &rp);
	CHECK(got && rp.status != 0, "stitched graph with a wrong argument count: got %d status %d", got,
	      got ? rp.status : 0);
	if (got)
		printf("stitched refusal (graph the translator cannot build): status %d: %.200s\n", rp.status, rp.msg);
	CHECK(!st->error, "stitched: slot error %d op %#x", st->error, st->error_op);
	static const uint32_t hs[] = { 127, 128, 134, 135, 137, 126, 133, 136, 125, 120, 129, 130, 131, 132 };
	for (unsigned i = 0; i < sizeof(hs) / sizeof(hs[0]); i++) {
		d1.handle = hs[i];
		put(&d1);
	}
	kick();
	struct umtl_stats s1;
	stats_query(1202, &s1);
	printf("stitched: %llu dispatches recorded, %llu translations (%.1f ms)\n",
	       (unsigned long long)(s1.draws - s0.draws), (unsigned long long)(s1.xlat_count - s0.xlat_count),
	       (s1.xlat_ns - s0.xlat_ns) / 1e6);
	CHECK(!st->error, "stitched teardown error %d op %#x", st->error, st->error_op);
	CHECK(mtld_mem_release(L, 0, MEM2_ID) == 0, "mem release (stitched)");
}

/* ------------------------------------------------------------------ h12: pixel formats */
/* the 30 formats h12 adds: MTLPixelFormat, bytes per texel, the VkFormat the helper uses */
static const struct { uint32_t mtl, bytes; VkFormat vk; const char *name; } h12fmt[] = {
	{ 11, 1, VK_FORMAT_R8_SRGB, "R8Unorm_sRGB" },
	{ 12, 1, VK_FORMAT_R8_SNORM, "R8Snorm" },
	{ 14, 1, VK_FORMAT_R8_SINT, "R8Sint" },
	{ 20, 2, VK_FORMAT_R16_UNORM, "R16Unorm" },
	{ 22, 2, VK_FORMAT_R16_SNORM, "R16Snorm" },
	{ 23, 2, VK_FORMAT_R16_UINT, "R16Uint" },
	{ 24, 2, VK_FORMAT_R16_SINT, "R16Sint" },
	{ 31, 2, VK_FORMAT_R8G8_SRGB, "RG8Unorm_sRGB" },
	{ 32, 2, VK_FORMAT_R8G8_SNORM, "RG8Snorm" },
	{ 33, 2, VK_FORMAT_R8G8_UINT, "RG8Uint" },
	{ 34, 2, VK_FORMAT_R8G8_SINT, "RG8Sint" },
	{ 54, 4, VK_FORMAT_R32_SINT, "R32Sint" },
	{ 60, 4, VK_FORMAT_R16G16_UNORM, "RG16Unorm" },
	{ 62, 4, VK_FORMAT_R16G16_SNORM, "RG16Snorm" },
	{ 63, 4, VK_FORMAT_R16G16_UINT, "RG16Uint" },
	{ 64, 4, VK_FORMAT_R16G16_SINT, "RG16Sint" },
	{ 72, 4, VK_FORMAT_R8G8B8A8_SNORM, "RGBA8Snorm" },
	{ 73, 4, VK_FORMAT_R8G8B8A8_UINT, "RGBA8Uint" },
	{ 74, 4, VK_FORMAT_R8G8B8A8_SINT, "RGBA8Sint" },
	{ 91, 4, VK_FORMAT_A2B10G10R10_UINT_PACK32, "RGB10A2Uint" },
	{ 92, 4, VK_FORMAT_B10G11R11_UFLOAT_PACK32, "RG11B10Float" },
	{ 93, 4, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, "RGB9E5Float" },
	{ 103, 8, VK_FORMAT_R32G32_UINT, "RG32Uint" },
	{ 104, 8, VK_FORMAT_R32G32_SINT, "RG32Sint" },
	{ 110, 8, VK_FORMAT_R16G16B16A16_UNORM, "RGBA16Unorm" },
	{ 112, 8, VK_FORMAT_R16G16B16A16_SNORM, "RGBA16Snorm" },
	{ 113, 8, VK_FORMAT_R16G16B16A16_UINT, "RGBA16Uint" },
	{ 114, 8, VK_FORMAT_R16G16B16A16_SINT, "RGBA16Sint" },
	{ 123, 16, VK_FORMAT_R32G32B32A32_UINT, "RGBA32Uint" },
	{ 124, 16, VK_FORMAT_R32G32B32A32_SINT, "RGBA32Sint" },
};
#define PF_N    (sizeof(h12fmt) / sizeof(h12fmt[0]))
#define PF_SRC  (1u << 20)                 /* object offsets: upload bytes (64 KiB) */
#define PF_DST  ((1u << 20) + (64u << 10)) /* download bytes (64 KiB) */
#define PF_LIB  ((1u << 20) + (128u << 10))
#define PF_RB   ((1u << 20) + (192u << 10)) /* render readback (64 KiB) */
#define PF_W    16u
#define PF_H    8u

/* the guest cannot ask the host device what it has; the test asks Vulkan itself, for the device the helper named in
   its READY (so the checks hold on any GPU) */
static VkInstance pf_inst;
static VkPhysicalDevice pf_phys;
static int pf_dev_open(const char *name)
{
	VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };
	if (vkCreateInstance(&ici, NULL, &pf_inst) != VK_SUCCESS)
		return -1;
	VkPhysicalDevice pd[16];
	uint32_t n = 16;
	if (vkEnumeratePhysicalDevices(pf_inst, &n, pd) < 0)
		return -1;
	for (uint32_t i = 0; i < n; i++) {
		VkPhysicalDeviceProperties pp;
		vkGetPhysicalDeviceProperties(pd[i], &pp);
		if (!strncmp(pp.deviceName, name, sizeof(pp.deviceName)) || !pf_phys)
			pf_phys = pd[i];
		if (!strncmp(pp.deviceName, name, sizeof(pp.deviceName)))
			break;
	}
	return pf_phys ? 0 : -1;
}

static VkFormatFeatureFlags pf_feats(VkFormat f)
{
	VkFormatProperties fp;
	vkGetPhysicalDeviceFormatProperties(pf_phys, f, &fp);
	return fp.optimalTilingFeatures;
}
#define PF_COPY (VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)

static void pf_tex(uint32_t handle, uint32_t fmt, uint32_t w, uint32_t h, uint32_t usage)
{
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = handle; tc.type = UMTL_TEX_2D; tc.pixel_format = fmt; tc.width = w; tc.height = h; tc.depth = 1;
	tc.mip_levels = 1; tc.array_length = 1; tc.sample_count = 1; tc.usage = usage; tc.storage = UMTL_STORAGE_PRIVATE;
	put(&tc);
}

static void pf_copy(uint32_t op, uint32_t tex, uint32_t buf, uint32_t w, uint32_t h, uint64_t off, uint32_t bpr)
{
	struct umtl_copy_tex_buf ct;
	memset(&ct, 0, sizeof(ct));
	ct.h = (struct umgpu_rec_hdr){ op, 0, sizeof(ct) };
	ct.texture = tex; ct.buffer = buf; ct.w = w; ct.hgt = h; ct.d = 1; ct.buffer_offset = off; ct.bytes_per_row = bpr;
	put(&ct);
}

static int pf_commit(uint32_t cbid, uint64_t v)
{
	struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, cbid, 5, v };   /* fence 5: h12's own */
	put(&cm);
	kick();
	uint64_t w = 0;
	return wait_fence(5, v, &w);
}

static void pf_destroy(uint32_t handle)
{
	struct umtl_destroy d = { { UMTL_OP_DESTROY, 0, sizeof(d) }, handle, 0 };
	put(&d);
}

/* a pass that clears texture tex (w x h) with c, optionally draws 3 vertices through pso, then copies it to buffer
   buf at 0 (bytes per row bpr) */
static int pf_pass(uint32_t cbid, uint64_t fv, uint32_t tex, const float c[4], uint32_t pso, uint32_t buf,
                   uint32_t w, uint32_t h, uint32_t bpr)
{
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, cbid, 0 };
	put(&cb);
	struct umtl_render_begin rb;
	memset(&rb, 0, sizeof(rb));
	rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
	rb.ncolor = 1;
	rb.color[0] = (struct umtl_color_att){ tex, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { c[0], c[1], c[2], c[3] } };
	put(&rb);
	if (pso) {
		struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, pso, 0 };
		put(&sp);
		struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE, 0, 3, 1, 0, 0 };
		put(&dr);
	}
	struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
	put(&re);
	pf_copy(UMTL_OP_COPY_TEX_TO_BUF, tex, buf, w, h, 0, bpr);
	return pf_commit(cbid, fv);
}

/* h14 (wire 0.9): responses the test reads itself. sync_notes: a STATS round trip on the current slot; the NOTICEs
   and the ERROR read on the way are kept (notes[], last_err). 1: answered, 0: the slot failed (or 5 s passed). */
#define NOTES_MAX 64
static struct umtl_resp_notice notes[NOTES_MAX];
static int nnotes;
static struct umtl_resp_error last_err;
static int got_err;
static struct umtl_stats last_stats;
static uint32_t last_stats_size;

static void note_take(const uint8_t *buf, int n)
{
	struct umgpu_rec_hdr h;
	memcpy(&h, buf, 8);
	if (h.op == UMTL_RESP_NOTICE && n >= (int)sizeof(struct umtl_resp_notice) && nnotes < NOTES_MAX)
		memcpy(&notes[nnotes++], buf, sizeof(notes[0]));
	else if (h.op == UMTL_RESP_ERROR && n >= (int)sizeof(last_err)) {
		memcpy(&last_err, buf, sizeof(last_err));
		got_err = 1;
	}
}

static int sync_notes(uint32_t cookie)
{
	struct umtl_stats_query q = { { UMTL_OP_STATS_QUERY, 0, sizeof(q) }, cookie, 0 };
	put(&q);
	kick();
	uint8_t buf[512];
	uint64_t t0 = now_ns();
	while (now_ns() - t0 < 5000000000ull) {
		int n = read_resp(buf, sizeof(buf));
		if (n > 0) {
			struct umtl_resp_stats rs;
			memset(&rs, 0, sizeof(rs));
			memcpy(&rs, buf, n < (int)sizeof(rs) ? (size_t)n : sizeof(rs));
			if (rs.h.op == UMTL_RESP_STATS && rs.cookie == cookie) {
				last_stats = rs.s;
				last_stats_size = rs.h.size;
				return 1;
			}
			note_take(buf, n);
			continue;
		}
		if (__atomic_load_n(&st->error, __ATOMIC_ACQUIRE)) {
			for (int i = 0; i < 100 && !got_err; i++) {   /* the RESP_ERROR follows the status page */
				int m = read_resp(buf, sizeof(buf));
				if (m > 0)
					note_take(buf, m);
				else
					usleep(1000);
			}
			return 0;
		}
		usleep(100);
	}
	CHECK(0, "neither a STATS answer nor an error in 5 s");
	return 0;
}

/* the NOTICE for handle among those kept (its reason), or 0 */
static uint32_t note_for(uint32_t handle)
{
	for (int i = 0; i < nnotes; i++)
		if (notes[i].handle == handle && notes[i].op == UMTL_OP_TEXTURE_CREATE)
			return notes[i].reason ? notes[i].reason : 0xffu;
	return 0;
}

static void tex_any(uint32_t handle, uint32_t fmt, uint32_t type, uint32_t w, uint32_t h, uint32_t samples,
                    uint32_t usage)
{
	struct umtl_texture_create tc;
	memset(&tc, 0, sizeof(tc));
	tc.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(tc) };
	tc.handle = handle; tc.type = type; tc.pixel_format = fmt; tc.width = w; tc.height = h; tc.depth = 1;
	tc.mip_levels = 1; tc.array_length = 1; tc.sample_count = samples; tc.usage = usage;
	tc.storage = UMTL_STORAGE_PRIVATE;
	put(&tc);
}

/* h14: textures the device cannot make are refused without a slot error, and what names them is dropped: MSAA
   counts lavapipe lacks, a pass on a refused attachment, a draw with one bound, copies from and to one; the
   counters; then a normal clear and draw are right. On slot 0, with pixfmts' buffers (602: readback), texture 640
   (RG8Uint 16x16 render target) and, with have_lib, its functions 651/652 */
static void h14_refusals(int have_lib, uint64_t *fv)
{
	nnotes = 0;
	got_err = 0;
	CHECK(sync_notes(14000), "h14: stats before");
	const struct umtl_stats s0 = last_stats;
	CHECK(last_stats_size == sizeof(struct umtl_resp_stats), "h14: a 0.9 guest's RESP_STATS is %u bytes, not %u",
	      last_stats_size, (unsigned)sizeof(struct umtl_resp_stats));
	VkImageFormatProperties ip;
	VkSampleCountFlags sc = 0;
	if (vkGetPhysicalDeviceImageFormatProperties(pf_phys, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
	        VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, &ip) == VK_SUCCESS)
		sc = ip.sampleCounts;
	/* 2x, 4x and 8x RGBA8Unorm render targets: refused exactly where Vulkan has no such sample count */
	static const uint32_t ms[3] = { 2, 4, 8 };
	for (int i = 0; i < 3; i++)
		tex_any(670 + (uint32_t)i, 70, UMTL_TEX_2D_MS, 16, 16, ms[i], UMTL_USAGE_RENDER_TARGET);
	tex_any(673, 33, UMTL_TEX_2D_MS, 16, 16, 2, UMTL_USAGE_RENDER_TARGET);   /* RG8Uint 2x: the attachment below */
	int fmt11 = !(pf_feats(VK_FORMAT_R8_SRGB) & PF_COPY);   /* R8Unorm_sRGB: refused on lavapipe (no such format) */
	if (fmt11)
		pf_tex(674, 11, 16, 16, UMTL_USAGE_SHADER_READ);
	int ok = sync_notes(14001);
	int wrong = 0, nref = 0;
	for (int i = 0; i < 3; i++) {
		uint32_t r = note_for(670 + (uint32_t)i), want = (sc & ms[i]) ? 0 : UMTL_REFUSE_SAMPLES;
		wrong += r != want;
		nref += r != 0;
		printf("h14: %ux RGBA8Unorm render target: %s (device sample counts %#x)\n", ms[i],
		       r ? (r == UMTL_REFUSE_SAMPLES ? "refused, samples" : "refused, other reason") : "made", (unsigned)sc);
	}
	uint32_t r673 = note_for(673), r674 = fmt11 ? note_for(674) : 0;
	nref += (r673 != 0) + (r674 != 0);
	CHECK(ok && !st->error, "h14: refusals failed the slot (error %d op %#x)", st->error, st->error_op);
	CHECK(!wrong, "h14: %d MSAA textures not refused or made as the device's sample counts say", wrong);
	CHECK(r673 == ((sc & 2) ? 0u : (uint32_t)UMTL_REFUSE_SAMPLES), "h14: RG8Uint 2x: notice reason %u", r673);
	CHECK(!fmt11 || r674 == UMTL_REFUSE_FORMAT, "h14: R8Unorm_sRGB: notice reason %u", r674);
	uint32_t att = r673 ? 673 : 0, src = r674 ? 674 : r673 ? 673 : 0;

	/* a pass on the refused attachment, with a draw: skipped whole; then a draw with a refused texture bound: dropped */
	uint8_t *rbp = obj(PF_RB);
	int dropped_want = 0;
	if (have_lib) {
		struct umtl_render_pso_create pc;
		memset(&pc, 0, sizeof(pc));
		pc.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_PSO_CREATE, 0, sizeof(pc) };
		pc.handle = 657; pc.cookie = 14002; pc.vertex_fn = 651; pc.fragment_fn = 652; pc.ncolor = 1;
		pc.color[0].pixel_format = 33; pc.color[0].write_mask = 0xf; pc.sample_count = 1;
		put(&pc);
		kick();
		struct umtl_resp_pso rp;
		have_lib = wait_pso(14002, &rp) && rp.status == 0;
		CHECK(have_lib, "h14: RG8Uint pipeline");
	}
	uint32_t cbid = 14100;
	if (att) {
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, cbid, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 1;
		rb.color[0] = (struct umtl_color_att){ att, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 1, 2, 0, 0 } };
		put(&rb);
		dropped_want++;
		struct umtl_set_viewport vp = { { UMTL_OP_SET_VIEWPORT, 0, sizeof(vp) }, 0, 0, 16, 16, 0, 1 };
		put(&vp);
		if (have_lib) {
			struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, 657, 0 };
			put(&sp);
			struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE, 0, 3, 1, 0, 0 };
			put(&dr);
			dropped_want++;
		}
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		ok = pf_commit(cbid++, (*fv)++);
		CHECK(ok && !st->error, "h14: the pass on a refused attachment failed the slot (error %d op %#x)", st->error,
		      st->error_op);
	}
	if (src) {   /* a normal pass on 640: clear 3,4; bind the refused texture; draw (dropped); the clear stays */
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, cbid, 0 };
		put(&cb);
		struct umtl_render_begin rb;
		memset(&rb, 0, sizeof(rb));
		rb.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rb) };
		rb.ncolor = 1;
		rb.color[0] = (struct umtl_color_att){ 640, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0, { 3, 4, 0, 0 } };
		put(&rb);
		struct umtl_set_texture stx = { { UMTL_OP_SET_TEXTURE, 0, sizeof(stx) }, UMTL_STAGE_FRAGMENT, 0, src, 0 };
		put(&stx);
		dropped_want++;
		if (have_lib) {
			struct umtl_destroy sp = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(sp) }, 657, 0 };
			put(&sp);
			struct umtl_draw dr = { { UMTL_OP_DRAW, 0, sizeof(dr) }, UMTL_PRIM_TRIANGLE, 0, 3, 1, 0, 0 };
			put(&dr);
			dropped_want++;
		}
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		memset(rbp, 0xee, 16 * 16 * 2);
		pf_copy(UMTL_OP_COPY_TEX_TO_BUF, 640, 602, 16, 16, 0, 32);
		ok = pf_commit(cbid++, (*fv)++);
		int bad = 0;
		for (int i = 0; ok && i < 256; i++)
			bad += rbp[2 * i] != 3 || rbp[2 * i + 1] != 4;
		CHECK(ok && !bad, "h14: pass with a refused texture bound: %s, %d of 256 texels not the clear (3,4: the "
		      "draw must have been dropped; first %u,%u)", ok ? "done" : "failed", bad, rbp[0], rbp[1]);
		printf("h14: draw with a refused texture bound: %s, %d of 256 texels not the clear\n", have_lib ? "dropped" :
		       "no pipeline (binding only)", bad);
	}
	if (src && !r674)
		src = 0;   /* copies need a single-sampled texture */
	if (src) {   /* copies from and to the refused texture: dropped, the buffer unchanged */
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, cbid, 0 };
		put(&cb);
		memset(rbp, 0xee, 256);
		pf_copy(UMTL_OP_COPY_TEX_TO_BUF, src, 602, 16, 16, 0, 16);
		pf_copy(UMTL_OP_COPY_BUF_TO_TEX, src, 602, 16, 16, 0, 16);
		dropped_want += 2;
		ok = pf_commit(cbid++, (*fv)++);
		int bad = 0;
		for (int i = 0; i < 256; i++)
			bad += rbp[i] != 0xee;
		CHECK(ok && !bad && !st->error, "h14: copies with a refused texture: %s, %d bytes changed", ok ? "done" :
		      "failed", bad);
	}
	/* then a normal clear and draw on 640 are right */
	const float c_u[4] = { 7, 200, 0, 0 }, c_d[4] = { 1, 1, 0, 0 };
	memset(rbp, 0xee, 16 * 16 * 2);
	ok = pf_pass(cbid++, (*fv)++, 640, have_lib ? c_d : c_u, have_lib ? 657 : 0, 602, 16, 16, 32);
	int bad = 0;
	for (int i = 0; ok && i < 256; i++)
		bad += rbp[2 * i] != 7 || rbp[2 * i + 1] != 200;
	CHECK(ok && !bad, "h14: the %s after the refusals: %s, %d of 256 texels wrong", have_lib ? "draw" : "clear",
	      ok ? "done" : "failed", bad);
	CHECK(sync_notes(14003), "h14: stats after");
	uint64_t dr = last_stats.ops_dropped - s0.ops_dropped, tr = last_stats.textures_refused - s0.textures_refused;
	printf("h14: %d textures refused without a slot error (%llu counted), %llu records naming them dropped (%d "
	       "expected); the %s after them: %d of 256 texels wrong\n", nref, (unsigned long long)tr,
	       (unsigned long long)dr, dropped_want, have_lib ? "draw" : "clear", bad);
	CHECK(tr == (uint64_t)nref && dr == (uint64_t)dropped_want, "h14: counters: %llu refused (%d), %llu dropped (%d)",
	      (unsigned long long)tr, nref, (unsigned long long)dr, dropped_want);
	for (uint32_t h = 670; h <= 674; h++)
		if (h != 674 || fmt11)
			pf_destroy(h);
	if (have_lib)
		pf_destroy(657);
	CHECK(sync_notes(14004) && !st->error, "h14: destroying refused textures (error %d op %#x)", st->error,
	      st->error_op);
}

/* h12: every new format's bytes up and down unchanged; a render clear of RG8Uint, R16Sint and RGBA16Snorm read back;
   integer-format pipelines with blending asked for (Metal ignores it there; the helper turns it off) built and drawn.
   intlib: AIR bitcode with int_rt_vertex / int_rt_frag_u / int_rt_frag_i (tests/int_rt.ll), NULL: pipelines skipped */
static uint32_t pf_missing;       /* a new format the device lacks entirely (0: none): the refusal test's */
static void pixfmts(const char *intlib, int shaders, const char *devname)
{
	uint64_t fv = 1;
	if (pf_dev_open(devname)) {
		CHECK(0, "pixel formats: cannot ask Vulkan about %s", devname);
		return;
	}
	char lack[4][600];
	size_t ll[4] = { 0, 0, 0, 0 };
	static const VkFormatFeatureFlags bit[4] = { PF_COPY, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
		VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT };
	for (int b = 0; b < 4; b++) {
		lack[b][0] = 0;
		for (uint32_t k = 0; k < PF_N; k++)
			if ((pf_feats(h12fmt[k].vk) & bit[b]) != bit[b] && ll[b] < sizeof(lack[b]) - 32)
				ll[b] += (size_t)snprintf(lack[b] + ll[b], sizeof(lack[b]) - ll[b], " %s", h12fmt[k].name);
	}
	printf("pixel formats: of the %u new ones %s lacks: copies [%s ], sampling [%s ], rendering [%s ], storage [%s ]\n",
	       (unsigned)PF_N, devname, lack[0], lack[1], lack[2], lack[3]);
	/* upload / download: 16x8 private textures (no usage beyond copies: any device copies every format) */
	struct umtl_buffer_create bs = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(bs) }, 600, MEM_ID, PF_SRC, 64u << 10,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&bs);
	struct umtl_buffer_create bd = bs;
	bd.handle = 601; bd.offset = PF_DST;
	put(&bd);
	uint8_t *src = obj(PF_SRC), *dst = obj(PF_DST);
	for (uint32_t i = 0; i < 64u << 10; i++) {
		src[i] = (uint8_t)((i * 2654435761u) >> 13);
		dst[i] = 0xee;
	}
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 60000, 0 };
	put(&cb);
	uint32_t tried = 0;
	for (uint32_t k = 0; k < PF_N; k++) {
		if ((pf_feats(h12fmt[k].vk) & PF_COPY) != PF_COPY) {   /* the helper refuses it: tested on its own slot */
			if (!pf_missing)
				pf_missing = h12fmt[k].mtl;
			continue;
		}
		tried++;
		pf_tex(610 + k, h12fmt[k].mtl, PF_W, PF_H, 0);
		pf_copy(UMTL_OP_COPY_BUF_TO_TEX, 610 + k, 600, PF_W, PF_H, (uint64_t)k * 2048, PF_W * h12fmt[k].bytes);
		pf_copy(UMTL_OP_COPY_TEX_TO_BUF, 610 + k, 601, PF_W, PF_H, (uint64_t)k * 2048, PF_W * h12fmt[k].bytes);
	}
	int ok = pf_commit(60000, fv++);
	CHECK(ok, "pixel formats: round trip CB failed (error %d op %#x obj %#x)", st->error, st->error_op, st->error_obj);
	if (!ok)
		return;
	int bad_fmt = 0;
	for (uint32_t k = 0; k < PF_N; k++) {
		size_t n = (size_t)PF_W * PF_H * h12fmt[k].bytes;
		if ((pf_feats(h12fmt[k].vk) & PF_COPY) != PF_COPY)
			continue;
		if (memcmp(src + k * 2048, dst + k * 2048, n)) {
			size_t at = 0;
			while (at < n && src[k * 2048 + at] == dst[k * 2048 + at])
				at++;
			printf("  pixel format %s (%u): byte %zu of %zu came back %#x, sent %#x\n", h12fmt[k].name, h12fmt[k].mtl,
			       at, n, dst[k * 2048 + at], src[k * 2048 + at]);
			bad_fmt++;
		}
	}
	printf("pixel formats: %u of %u new formats uploaded and downloaded, %d changed\n", tried, (unsigned)PF_N, bad_fmt);
	CHECK(bad_fmt == 0 && tried, "pixel formats: %d of %u formats changed in an upload/download round trip", bad_fmt,
	      tried);
	for (uint32_t k = 0; k < PF_N; k++)
		if ((pf_feats(h12fmt[k].vk) & PF_COPY) == PF_COPY)
			pf_destroy(610 + k);

	/* h23: the same textures again once an empty CB retired the destroyed ones (so they sit in the slot's reuse
	   pool): the same bytes must come back */
	struct umtl_cb_begin cb2 = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb2) }, 60010, 0 };
	put(&cb2);
	ok = pf_commit(60010, fv++);
	memset(dst, 0xee, 64u << 10);
	struct umtl_cb_begin cb3 = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb3) }, 60011, 0 };
	put(&cb3);
	for (uint32_t k = 0; k < PF_N; k++) {
		if ((pf_feats(h12fmt[k].vk) & PF_COPY) != PF_COPY)
			continue;
		pf_tex(760 + k, h12fmt[k].mtl, PF_W, PF_H, 0);
		pf_copy(UMTL_OP_COPY_BUF_TO_TEX, 760 + k, 600, PF_W, PF_H, (uint64_t)k * 2048, PF_W * h12fmt[k].bytes);
		pf_copy(UMTL_OP_COPY_TEX_TO_BUF, 760 + k, 601, PF_W, PF_H, (uint64_t)k * 2048, PF_W * h12fmt[k].bytes);
	}
	ok = ok && pf_commit(60011, fv++);
	int bad2 = 0;
	for (uint32_t k = 0; k < PF_N; k++)
		if ((pf_feats(h12fmt[k].vk) & PF_COPY) == PF_COPY &&
		    memcmp(src + k * 2048, dst + k * 2048, (size_t)PF_W * PF_H * h12fmt[k].bytes))
			bad2++;
	printf("pixel formats: the same %u textures made again (h23 reuse pool): %d changed\n", tried, bad2);
	CHECK(ok && bad2 == 0, "pixel formats again: %s, %d formats changed", ok ? "done" : "failed", bad2);
	for (uint32_t k = 0; k < PF_N; k++)
		if ((pf_feats(h12fmt[k].vk) & PF_COPY) == PF_COPY)
			pf_destroy(760 + k);

	/* render clears: RG8Uint, R16Sint, RGBA16Snorm */
	struct umtl_buffer_create br = bs;
	br.handle = 602; br.offset = PF_RB;
	put(&br);
	const float c_u[4] = { 7, 200, 0, 0 }, c_i[4] = { -1234, 0, 0, 0 }, c_n[4] = { -0.5f, 0.25f, 1.0f, -1.0f };
	const int16_t want_n[4] = { -16384, 8192, 32767, -32767 };
	const VkFormatFeatureFlags rt = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
	if (!(pf_feats(VK_FORMAT_R8G8_UINT) & rt) || !(pf_feats(VK_FORMAT_R16_SINT) & rt) ||
	    !(pf_feats(VK_FORMAT_R16G16B16A16_SNORM) & rt)) {
		printf("pixel formats: render clears skipped (the device cannot render to RG8Uint, R16Sint or RGBA16Snorm)\n");
		return;
	}
	pf_tex(640, 33, 16, 16, UMTL_USAGE_RENDER_TARGET);
	pf_tex(641, 24, 16, 16, UMTL_USAGE_RENDER_TARGET);
	pf_tex(642, 112, 16, 16, UMTL_USAGE_RENDER_TARGET);
	uint8_t *rbp = obj(PF_RB);
	int bad = 0;
	memset(rbp, 0xee, 16 * 16 * 8);
	ok = pf_pass(60001, fv++, 640, c_u, 0, 602, 16, 16, 32);
	for (int i = 0; ok && i < 256; i++)
		bad += rbp[2 * i] != 7 || rbp[2 * i + 1] != 200;
	CHECK(ok && !bad, "RG8Uint clear: %s, %d of 256 texels wrong (first %u,%u)", ok ? "done" : "failed", bad, rbp[0],
	      rbp[1]);
	int b1 = bad;
	bad = 0;
	memset(rbp, 0xee, 16 * 16 * 8);
	ok = ok && pf_pass(60002, fv++, 641, c_i, 0, 602, 16, 16, 32);
	for (int i = 0; ok && i < 256; i++) {
		int16_t v;
		memcpy(&v, rbp + 2 * i, 2);
		bad += v != -1234;
	}
	CHECK(ok && !bad, "R16Sint clear: %s, %d of 256 texels wrong", ok ? "done" : "failed", bad);
	int b2 = bad;
	bad = 0;
	memset(rbp, 0xee, 16 * 16 * 8);
	ok = ok && pf_pass(60003, fv++, 642, c_n, 0, 602, 16, 16, 128);
	int16_t first[4] = { 0, 0, 0, 0 };
	for (int i = 0; ok && i < 256; i++) {
		int16_t v[4];
		memcpy(v, rbp + 8 * i, 8);
		if (!i)
			memcpy(first, v, 8);
		for (int c = 0; c < 4; c++)
			if (abs(v[c] - want_n[c]) > 1) {
				bad++;
				break;
			}
	}
	CHECK(ok && !bad, "RGBA16Snorm clear: %s, %d of 256 texels wrong (first %d,%d,%d,%d)", ok ? "done" : "failed",
	      bad, first[0], first[1], first[2], first[3]);
	printf("pixel formats: render clears RG8Uint %s, R16Sint %s, RGBA16Snorm %s (%d,%d,%d,%d)\n", b1 ? "WRONG" : "ok",
	       b2 ? "WRONG" : "ok", bad ? "WRONG" : "ok", first[0], first[1], first[2], first[3]);

	/* integer pipelines with blending asked for: built (blending off: Metal ignores it there) and drawn */
	FILE *f = intlib && *intlib && shaders ? fopen(intlib, "rb") : NULL;
	if (!f) {
		printf("pixel formats: integer pipelines skipped (%s)\n", !shaders ? "no shaders" : "XNU_UM_TEST_INT_LIB unset");
	} else {
		size_t len = fread(obj(PF_LIB), 1, 64u << 10, f);
		fclose(f);
		struct umtl_library_create lc = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(lc) }, 650, MEM_ID, PF_LIB, len };
		put(&lc);
		put_fn(651, 650, "int_rt_vertex");
		put_fn(652, 650, "int_rt_frag_u");
		put_fn(653, 650, "int_rt_frag_i");
		static const struct { uint32_t fmt, fn, tex, cookie; } ip[2] = { { 33, 652, 640, 660 }, { 24, 653, 641, 661 } };
		for (int k = 0; k < 2; k++) {
			struct umtl_render_pso_create pc;
			memset(&pc, 0, sizeof(pc));
			pc.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_PSO_CREATE, 0, sizeof(pc) };
			pc.handle = 655 + (uint32_t)k;
			pc.cookie = ip[k].cookie;
			pc.vertex_fn = 651;
			pc.fragment_fn = ip[k].fn;
			pc.ncolor = 1;
			pc.color[0].pixel_format = ip[k].fmt;
			pc.color[0].write_mask = 0xf;
			pc.color[0].blend = 1;                 /* one + one, add: would double what is there if it applied */
			pc.color[0].src_rgb = pc.color[0].dst_rgb = pc.color[0].src_alpha = pc.color[0].dst_alpha = 1;
			pc.sample_count = 1;
			put(&pc);
			kick();
			struct umtl_resp_pso rp;
			int got = wait_pso(ip[k].cookie, &rp);
			CHECK(got && rp.status == 0, "integer pipeline %u with blending: got %d status %d: %.200s", ip[k].fmt,
			      got, got ? rp.status : 0, got ? rp.msg : "");
			if (!got || rp.status)
				continue;
			const float c0[4] = { 1, 1, 0, 0 };
			memset(rbp, 0xee, 16 * 16 * 8);
			ok = pf_pass(60010 + (uint32_t)k, fv++, ip[k].tex, c0, 655 + (uint32_t)k, 602, 16, 16, 32);
			bad = 0;
			for (int i = 0; ok && i < 256; i++) {
				if (k == 0)
					bad += rbp[2 * i] != 7 || rbp[2 * i + 1] != 200;
				else {
					int16_t v;
					memcpy(&v, rbp + 2 * i, 2);
					bad += v != -1234;
				}
			}
			printf("pixel formats: %s pipeline with blending asked for: %s; drawn, %d of 256 texels wrong (%s)\n",
			       k ? "R16Sint" : "RG8Uint", rp.msg, bad, ok ? "done" : "failed");
			CHECK(ok && !bad, "integer pipeline %u draw: %s, %d of 256 texels wrong", ip[k].fmt, ok ? "done" : "failed",
			      bad);
			pf_destroy(655 + (uint32_t)k);
		}
	}
	h14_refusals(f != NULL, &fv);   /* h14 (wire 0.9): with pixfmts' buffers, texture 640 and functions 651/652 */
	if (f) {
		pf_destroy(651);
		pf_destroy(652);
		pf_destroy(653);
		pf_destroy(650);
	}
	pf_destroy(640);
	pf_destroy(641);
	pf_destroy(642);
	pf_destroy(600);
	pf_destroy(601);
	pf_destroy(602);
	kick();
}

/* ------------------------------------------------------------------ h12/h13: spare slots */
/* A refused texture is a fatal slot error, so refusals run on slot 1, opened afresh each time; slot 0's state (the
   globals put/kick/read_resp use) is kept aside meanwhile. h13: slot 1 has the smallest response ring the helper
   accepts (4 KiB), so the format record is shown to fit it. */
#define SP_OFF       (4ull << 20)   /* slot 1's window: RAM [4M, 4M + WIN_LEN), unused by anything else */
#define SP_RESP_SIZE 4096u
static struct { struct umgpu_slot_status *st; struct umgpu_ring_hdr *cmd, *resp; uint32_t head, resp_tail, resp_sz; }
	sp_saved;
static int sp_is_open;

static void sp_close(void)
{
	if (!sp_is_open)
		return;
	CHECK(mtld_slot_close(L, 1) == 0, "spare slot close");
	sp_is_open = 0;
	st = sp_saved.st; cmd = sp_saved.cmd; resp = sp_saved.resp;
	head = sp_saved.head; resp_tail = sp_saved.resp_tail; resp_sz = sp_saved.resp_sz;
	cur_slot = 0;
}

/* opens slot 1 and sends its HELLO (version_minor minor); *rec gets the first response (the format record, 0.8),
   *rlen its size; tlrec the second (the texture limits, 0.9), tlrec_len its size */
static uint8_t tlrec[4096];
static int tlrec_len;
static int sp_open_minor(uint8_t *rec, uint32_t cap, int *rlen, uint16_t minor)
{
	sp_close();
	sp_saved.st = st; sp_saved.cmd = cmd; sp_saved.resp = resp;
	sp_saved.head = head; sp_saved.resp_tail = resp_tail; sp_saved.resp_sz = resp_sz;
	uint8_t *win = ram + SP_OFF;
	memset(win, 0, WIN_LEN);
	st = (void *)win;
	cmd = (void *)(win + CMD_OFF);
	resp = (void *)(win + RESP_OFF);
	cmd->size = CMD_SIZE; cmd->data_offset = 256;
	resp->size = SP_RESP_SIZE; resp->data_offset = 256;
	st->open = 1;
	head = resp_tail = 0;
	resp_sz = SP_RESP_SIZE;
	cur_slot = 1;
	struct mtld_slot_open so = { .slot = 1, .pid = 4243, .off = SP_OFF, .len = WIN_LEN, .cmd_off = CMD_OFF,
	                             .resp_off = RESP_OFF, .cmd_size = CMD_SIZE, .resp_size = SP_RESP_SIZE };
	int rc = mtld_slot_open(L, &so);
	sp_is_open = 1;
	CHECK(rc == 0, "spare slot open: %d", rc);
	if (rc) {
		sp_is_open = 0;
		st = sp_saved.st; cmd = sp_saved.cmd; resp = sp_saved.resp;   /* slot 0 again */
		head = sp_saved.head; resp_tail = sp_saved.resp_tail; resp_sz = sp_saved.resp_sz;
		cur_slot = 0;
		return -1;
	}
	struct umtl_hello he = { { UMTL_OP_HELLO, 0, sizeof(he) }, UMTL_VERSION_MAJOR, minor, 0 };
	put(&he);
	kick();
	*rlen = 0;
	tlrec_len = 0;
	for (int i = 0; i < 2000 && !*rlen; i++)   /* the helper answers HELLO when it processes the ring */
		if (!(*rlen = read_resp(rec, cap)))
			usleep(1000);
	for (int i = 0; i < 2000 && *rlen > 0 && !tlrec_len; i++)
		if (!(tlrec_len = read_resp(tlrec, sizeof(tlrec))))
			usleep(1000);
	nnotes = 0;
	got_err = 0;
	return 0;
}

static int sp_open(uint8_t *rec, uint32_t cap, int *rlen)
{
	return sp_open_minor(rec, cap, rlen, UMTL_VERSION_MINOR);
}

/* STATS round trip on the open spare slot (h14: sync_notes keeps the NOTICEs read on the way) */
static int sp_sync(uint32_t cookie) { return sync_notes(cookie); }

/* h12: a texture of a format the device lacks is refused at creation, not a later failure. h14 (wire 0.9): without a
   slot error: a NOTICE (reason FORMAT), and the slot goes on */
static void pf_refusal(uint32_t mtl)
{
	uint8_t rec[1024];
	int rl;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	pf_tex(700, mtl, 16, 16, UMTL_USAGE_SHADER_READ);
	int ok = sp_sync(1);
	uint32_t why = note_for(700);
	printf("pixel formats: MTLPixelFormat %u, which the device lacks: notice reason %u, slot error %d\n", mtl, why,
	       st->error);
	CHECK(ok && !st->error && why == UMTL_REFUSE_FORMAT, "refusal of format %u: notice reason %u, error %d op %#x",
	      mtl, why, st->error, st->error_op);
	sp_close();
}

/* h22: the device-memory budget (128 MiB here): a 4096x4096 RGBA8 private texture (64 MiB) is made, a second is
   refused with reason MEMORY and no slot error */
static void devmem_refusal(void)
{
	uint8_t rec[1024];
	int rl;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	pf_tex(720, 70, 4096, 4096, UMTL_USAGE_SHADER_READ);
	pf_tex(721, 70, 4096, 4096, UMTL_USAGE_SHADER_READ);
	int ok = sp_sync(1);
	uint32_t w0 = note_for(720), w1 = note_for(721);
	printf("device memory budget: first 64 MiB texture notice %u, second %u, slot error %d\n", w0, w1, st->error);
	CHECK(ok && !st->error && w0 == 0 && w1 == UMTL_REFUSE_MEMORY, "device memory budget: notices %u %u, error %d "
	      "op %#x", w0, w1, st->error, st->error_op);
	sp_close();
}

/* h13 (wire 0.8): the RESP_FORMATS record. Its formats (the decoder's 52) and their device features, derived here
   from Vulkan independently of the helper */
static const struct { uint16_t mtl; uint8_t kind; VkFormat vk; } fmt52[] = {
	{ 1, 0, VK_FORMAT_R8_UNORM }, { 10, 0, VK_FORMAT_R8_UNORM }, { 11, 0, VK_FORMAT_R8_SRGB },
	{ 12, 0, VK_FORMAT_R8_SNORM }, { 13, 0, VK_FORMAT_R8_UINT }, { 14, 0, VK_FORMAT_R8_SINT },
	{ 20, 0, VK_FORMAT_R16_UNORM }, { 22, 0, VK_FORMAT_R16_SNORM }, { 23, 0, VK_FORMAT_R16_UINT },
	{ 24, 0, VK_FORMAT_R16_SINT }, { 25, 0, VK_FORMAT_R16_SFLOAT }, { 30, 0, VK_FORMAT_R8G8_UNORM },
	{ 31, 0, VK_FORMAT_R8G8_SRGB }, { 32, 0, VK_FORMAT_R8G8_SNORM }, { 33, 0, VK_FORMAT_R8G8_UINT },
	{ 34, 0, VK_FORMAT_R8G8_SINT }, { 53, 0, VK_FORMAT_R32_UINT }, { 54, 0, VK_FORMAT_R32_SINT },
	{ 55, 0, VK_FORMAT_R32_SFLOAT }, { 60, 0, VK_FORMAT_R16G16_UNORM }, { 62, 0, VK_FORMAT_R16G16_SNORM },
	{ 63, 0, VK_FORMAT_R16G16_UINT }, { 64, 0, VK_FORMAT_R16G16_SINT }, { 65, 0, VK_FORMAT_R16G16_SFLOAT },
	{ 70, 0, VK_FORMAT_R8G8B8A8_UNORM }, { 71, 0, VK_FORMAT_R8G8B8A8_SRGB }, { 72, 0, VK_FORMAT_R8G8B8A8_SNORM },
	{ 73, 0, VK_FORMAT_R8G8B8A8_UINT }, { 74, 0, VK_FORMAT_R8G8B8A8_SINT }, { 80, 0, VK_FORMAT_B8G8R8A8_UNORM },
	{ 81, 0, VK_FORMAT_B8G8R8A8_SRGB }, { 90, 0, VK_FORMAT_A2B10G10R10_UNORM_PACK32 },
	{ 91, 0, VK_FORMAT_A2B10G10R10_UINT_PACK32 }, { 92, 0, VK_FORMAT_B10G11R11_UFLOAT_PACK32 },
	{ 93, 0, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 }, { 94, 0, VK_FORMAT_A2R10G10B10_UNORM_PACK32 },
	{ 103, 0, VK_FORMAT_R32G32_UINT }, { 104, 0, VK_FORMAT_R32G32_SINT }, { 105, 0, VK_FORMAT_R32G32_SFLOAT },
	{ 110, 0, VK_FORMAT_R16G16B16A16_UNORM }, { 112, 0, VK_FORMAT_R16G16B16A16_SNORM },
	{ 113, 0, VK_FORMAT_R16G16B16A16_UINT }, { 114, 0, VK_FORMAT_R16G16B16A16_SINT },
	{ 115, 0, VK_FORMAT_R16G16B16A16_SFLOAT }, { 123, 0, VK_FORMAT_R32G32B32A32_UINT },
	{ 124, 0, VK_FORMAT_R32G32B32A32_SINT }, { 125, 0, VK_FORMAT_R32G32B32A32_SFLOAT },
	{ 250, 1, VK_FORMAT_D16_UNORM }, { 252, 1, VK_FORMAT_D32_SFLOAT }, { 253, 2, VK_FORMAT_S8_UINT },
	{ 255, 3, VK_FORMAT_UNDEFINED /* D24S8 where the device renders to it, else D32S8 */ },
	{ 260, 3, VK_FORMAT_D32_SFLOAT_S8_UINT },
};
#define F52_N (sizeof(fmt52) / sizeof(fmt52[0]))

static uint8_t oracle_caps(uint32_t k, int storage_ok)
{
	VkFormat f = fmt52[k].vk;
	if (f == VK_FORMAT_UNDEFINED)
		f = (pf_feats(VK_FORMAT_D24_UNORM_S8_UINT) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ?
		    VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
	VkFormatFeatureFlags h = pf_feats(f);
	if ((h & PF_COPY) != PF_COPY)
		return 0;
	uint8_t c = UMTL_FMT_COPY;
	if (h & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
		c |= UMTL_FMT_SAMPLE;
	if (h & (fmt52[k].kind ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
		c |= UMTL_FMT_RENDER;
	if (!fmt52[k].kind && (c & UMTL_FMT_RENDER) && (h & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
		c |= UMTL_FMT_BLEND;   /* Vulkan never reports blending for integer formats */
	if (!fmt52[k].kind && storage_ok && (h & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
		c |= UMTL_FMT_STORAGE;
	return c;
}

/* the record well formed: size 16 + 4n padded to 8, 1 <= n <= UMTL_MAX_FMTS, sorted, no repeats; caps[] filled */
static int fmt_rec_parse(const uint8_t *rec, int rlen, uint8_t *caps, uint16_t *mtls, uint32_t *count)
{
	struct umtl_resp_formats r;
	if (rlen < (int)sizeof(r))
		return 0;
	memcpy(&r, rec, sizeof(r));
	uint32_t want = (uint32_t)(sizeof(r) + (uint64_t)r.count * sizeof(struct umtl_fmt_caps) + 7) & ~7u;
	if (r.h.op != UMTL_RESP_FORMATS || r.h.flags || r.count < 1 || r.count > UMTL_MAX_FMTS || r.h.size != want ||
	    (int)r.h.size != rlen || r._pad)
		return 0;
	int prev = -1;
	for (uint32_t i = 0; i < r.count; i++) {
		struct umtl_fmt_caps f;
		memcpy(&f, rec + sizeof(r) + i * sizeof(f), sizeof(f));
		if ((int)f.mtl <= prev || f._pad || (f.caps & ~31u))
			return 0;
		prev = f.mtl;
		caps[f.mtl] = f.caps;
		mtls[i] = f.mtl;
	}
	for (uint32_t i = (uint32_t)sizeof(r) + r.count * 4u; i < r.h.size; i++)
		if (rec[i])
			return 0;
	*count = r.count;
	return 1;
}

static const char *caps_str(uint8_t c, char *b)
{
	snprintf(b, 8, "%c%c%c%c%c", c & UMTL_FMT_COPY ? 'C' : '-', c & UMTL_FMT_SAMPLE ? 'S' : '-',
	         c & UMTL_FMT_RENDER ? 'R' : '-', c & UMTL_FMT_BLEND ? 'B' : '-', c & UMTL_FMT_STORAGE ? 'W' : '-');
	return b;
}

/* h13: the record arrives first on every slot, is well formed, lists the decoder's 52 formats with the bits Vulkan
   implies, and predicts exactly which TEXTURE_CREATEs (ShaderRead, RenderTarget, both) the helper refuses.
   XNU_UM_TEST_FMT_FLIP=mtl:bit flips one received bit (the negative control: the checks must then fail). */
static void fmt_contract(void)
{
	static uint8_t caps[65536];
	uint16_t mtls[UMTL_MAX_FMTS];
	uint32_t count = 0;
	uint8_t rec[1024], first[1024];
	int rl = 0, fl = 0;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	struct umgpu_rec_hdr h0 = { 0, 0, 0 };
	if (rl >= 8)
		memcpy(&h0, rec, 8);
	CHECK(rl > 0 && h0.op == UMTL_RESP_FORMATS, "format record: first response is op %#x (%d bytes), not RESP_FORMATS",
	      h0.op, rl);
	memset(caps, 0, sizeof(caps));
	int wf = fmt_rec_parse(rec, rl, caps, mtls, &count);
	CHECK(wf, "format record malformed (%d bytes)", rl);
	memcpy(first, rec, (size_t)rl);
	fl = rl;
	int same_list = count == F52_N;
	for (uint32_t i = 0; same_list && i < count; i++)
		same_list = mtls[i] == fmt52[i].mtl;
	CHECK(same_list, "format record lists %u formats, not the decoder's %u", count, (unsigned)F52_N);
	const char *flip = getenv("XNU_UM_TEST_FMT_FLIP");
	if (flip) {
		unsigned fm = 0, fb = 0;
		if (sscanf(flip, "%u:%u", &fm, &fb) == 2 && fm < 65536 && fb < 8) {
			caps[fm] ^= (uint8_t)(1u << fb);
			printf("format record: negative control: bit %u of format %u flipped\n", fb, fm);
		}
	}
	/* the bits against Vulkan's features (STORAGE: the helper may have no storage images at all) */
	int any_w = 0, bad_or = 0;
	for (uint32_t k = 0; k < F52_N; k++)
		any_w |= (caps[fmt52[k].mtl] & UMTL_FMT_STORAGE) != 0;
	char line[2048];
	size_t ll = 0;
	for (uint32_t k = 0; k < F52_N; k++) {
		uint8_t want = oracle_caps(k, any_w), got = caps[fmt52[k].mtl];
		char a[8], b[8];
		if (want != got) {
			bad_or++;
			printf("format record: MTLPixelFormat %u: %s, Vulkan implies %s\n", fmt52[k].mtl, caps_str(got, a),
			       caps_str(want, b));
		}
		if (ll < sizeof(line) - 16)
			ll += (size_t)snprintf(line + ll, sizeof(line) - ll, " %u:%s", fmt52[k].mtl, caps_str(got, a));
	}
	printf("format record: %d bytes, %u formats (C copy S sample R render B blend W storage):%s\n", rl, count, line);
	CHECK(bad_or == 0, "format record: %d formats' bits differ from what Vulkan implies", bad_or);

	/* the prediction: per format and usage, accepted iff the bits say so */
	static const uint32_t use[3] = { UMTL_USAGE_SHADER_READ, UMTL_USAGE_RENDER_TARGET,
	                                 UMTL_USAGE_SHADER_READ | UMTL_USAGE_RENDER_TARGET };
	int cases = 0, wrong = 0, refused = 0;
	uint32_t cookie = 100, handle = 800;
	for (uint32_t k = 0; k < F52_N; k++) {
		for (int u = 0; u < 3; u++, cases++) {
			uint8_t c = caps[fmt52[k].mtl];
			int pred = (c & UMTL_FMT_COPY) && (!(use[u] & UMTL_USAGE_SHADER_READ) || (c & UMTL_FMT_SAMPLE)) &&
			           (!(use[u] & UMTL_USAGE_RENDER_TARGET) || (c & UMTL_FMT_RENDER));
			uint32_t hd = handle++;
			pf_tex(hd, fmt52[k].mtl, 16, 16, use[u]);
			struct umtl_destroy de = { { UMTL_OP_DESTROY, 0, sizeof(de) }, hd, 0 };
			put(&de);
			int ok = sp_sync(cookie++);
			uint32_t why = note_for(hd);   /* h14: a refusal is a NOTICE, the slot goes on */
			int acc = ok && !why;
			if (acc != pred || !ok || (why && why != UMTL_REFUSE_FORMAT && why != UMTL_REFUSE_USAGE)) {
				wrong++;
				printf("format record: MTLPixelFormat %u usage %#x: predicted %s, the helper %s (notice %u, error %d "
				       "op %#x)\n", fmt52[k].mtl, use[u], pred ? "accepted" : "refused", acc ? "accepted" : "refused",
				       why, st->error, st->error_op);
				if (!ok && sp_open(rec, sizeof(rec), &rl))
					return;
			}
			refused += why != 0;
		}
	}
	printf("format record: %d texture creations (%u formats x ShaderRead, RenderTarget, both): %d refused (notices, "
	       "the slot going on), %d not as predicted\n", cases, (unsigned)F52_N, refused, wrong);
	CHECK(wrong == 0, "format record: %d of %d texture creations not as the bits predict", wrong, cases);
	sp_close();
	/* h14: a fresh slot gets the same records */
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	CHECK(rl == fl && !memcmp(rec, first, (size_t)fl), "format record: a fresh slot got a different record");
	sp_close();
}

/* h14 (wire 0.9): the RESP_TEXLIMITS record, right after RESP_FORMATS on a fresh slot (its 4 KiB ring holds both):
   well formed, the same formats in the same order, and per shape what Vulkan says for the record's usage */
static void texlimits_check(void)
{
	static uint8_t caps[65536];
	uint16_t mtls[UMTL_MAX_FMTS];
	uint32_t count = 0;
	uint8_t rec[1024];
	int rl = 0;
	if (sp_open(rec, sizeof(rec), &rl))
		return;
	memset(caps, 0, sizeof(caps));
	int fok = fmt_rec_parse(rec, rl, caps, mtls, &count);
	struct umtl_resp_texlimits r;
	memset(&r, 0, sizeof(r));
	if (tlrec_len >= (int)sizeof(r))
		memcpy(&r, tlrec, sizeof(r));
	uint32_t want = (uint32_t)(sizeof(r) + (uint64_t)count * sizeof(struct umtl_texlimits_fmt) + 7) & ~7u;
	int wf = fok && r.h.op == UMTL_RESP_TEXLIMITS && !r.h.flags && r.count == count && r.h.size == want &&
	         (int)r.h.size == tlrec_len && !r._pad;
	CHECK(wf, "texture limits: second response op %#x, %d bytes, count %u (formats %u, want %u bytes)", r.h.op,
	      tlrec_len, r.count, count, want);
	if (!wf) {
		sp_close();
		return;
	}
	int bad = 0, order = 0;
	char line[1024];
	size_t ll = 0;
	for (uint32_t i = 0; i < count; i++) {
		struct umtl_texlimits_fmt e;
		memcpy(&e, tlrec + sizeof(r) + i * sizeof(e), sizeof(e));
		order += e.mtl != mtls[i] || e._pad;
		uint32_t k = 0;
		while (k < F52_N && fmt52[k].mtl != e.mtl)
			k++;
		if (k == F52_N) {
			bad++;
			continue;
		}
		VkFormat f = fmt52[k].vk;
		if (f == VK_FORMAT_UNDEFINED)
			f = (pf_feats(VK_FORMAT_D24_UNORM_S8_UINT) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ?
			    VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
		uint8_t c = caps[e.mtl];
		VkImageUsageFlags us = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
			((c & UMTL_FMT_SAMPLE) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) |
			((c & UMTL_FMT_RENDER) ? (fmt52[k].kind ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT :
			                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) : 0);
		for (int t = 0; t < UMTL_TL_N; t++) {
			static const VkImageType ty[UMTL_TL_N] = { VK_IMAGE_TYPE_1D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_2D,
			                                           VK_IMAGE_TYPE_3D };
			struct umtl_tex_limit x;
			memset(&x, 0, sizeof(x));
			VkImageFormatProperties p;
			if ((c & UMTL_FMT_COPY) &&
			    vkGetPhysicalDeviceImageFormatProperties(pf_phys, f, ty[t], VK_IMAGE_TILING_OPTIMAL, us,
			        t == UMTL_TL_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, &p) == VK_SUCCESS &&
			    p.maxExtent.width && p.maxMipLevels && p.maxArrayLayers) {
				uint32_t dim = t == UMTL_TL_3D ? UMTL_MAX_TEX_DIM3D : UMTL_MAX_TEX_DIM;
				uint32_t lay = t == UMTL_TL_CUBE ? p.maxArrayLayers / 6 : p.maxArrayLayers;
				x.width = (uint16_t)(p.maxExtent.width < dim ? p.maxExtent.width : dim);
				x.height = (uint16_t)(t == UMTL_TL_1D ? 1 : p.maxExtent.height < dim ? p.maxExtent.height : dim);
				x.depth = (uint16_t)(t != UMTL_TL_3D ? 1 : p.maxExtent.depth < dim ? p.maxExtent.depth : dim);
				x.layers = (uint16_t)(lay < UMTL_MAX_LAYERS ? lay : UMTL_MAX_LAYERS);
				x.mips = (uint8_t)(p.maxMipLevels < UMTL_MAX_MIPS ? p.maxMipLevels : UMTL_MAX_MIPS);
				x.samples = (uint8_t)(p.sampleCounts & 0x7f);
			}
			const struct umtl_tex_limit *g = &e.t[t];
			if (memcmp(g, &x, sizeof(x))) {
				bad++;
				printf("texture limits: MTLPixelFormat %u shape %d: %ux%ux%u %u mips %u layers samples %#x, Vulkan "
				       "%ux%ux%u %u %u %#x\n", e.mtl, t, g->width, g->height, g->depth, g->mips, g->layers, g->samples,
				       x.width, x.height, x.depth, x.mips, x.layers, x.samples);
			}
		}
		if ((e.mtl == 70 || e.mtl == 93 || e.mtl == 252 || e.mtl == 255) && ll < sizeof(line) - 200)
			ll += (size_t)snprintf(line + ll, sizeof(line) - ll, " %u: 1D %u, 2D %ux%u %u mips %u layers samples %#x, "
			                       "cube %u (%u cubes), 3D %ux%ux%u;", e.mtl, e.t[0].width, e.t[1].width, e.t[1].height,
			                       e.t[1].mips, e.t[1].layers, e.t[1].samples, e.t[2].width, e.t[2].layers, e.t[3].width,
			                       e.t[3].height, e.t[3].depth);
	}
	printf("texture limits: %d bytes after the %d-byte format record on a %u-byte ring, %u formats, %d not as Vulkan "
	       "says, %d out of order;%s\n", tlrec_len, rl, SP_RESP_SIZE, count, bad, order, line);
	CHECK(!bad && !order, "texture limits: %d entries differ from Vulkan, %d out of order", bad, order);
	sp_close();
}

/* h14: a 0.8 guest (HELLO minor 8): RESP_STATS in its 0.8 size; the 0.9 records and notices are there for it to skip;
   a texture the device cannot make no longer fails its slot either */
static void old_guest(void)
{
	uint8_t rec[1024];
	int rl = 0;
	if (sp_open_minor(rec, sizeof(rec), &rl, 8))
		return;
	struct umgpu_rec_hdr h0 = { 0, 0, 0 }, h1 = { 0, 0, 0 };
	if (rl >= 8)
		memcpy(&h0, rec, 8);
	if (tlrec_len >= 8)
		memcpy(&h1, tlrec, 8);
	CHECK(sp_sync(8001) && last_stats_size == UMTL_STATS_08_SIZE, "0.8 guest: RESP_STATS %u bytes, want %u",
	      last_stats_size, (unsigned)UMTL_STATS_08_SIZE);
	pf_tex(900, 70, 16, 16, UMTL_USAGE_SHADER_READ | UMTL_USAGE_RENDER_TARGET);
	tex_any(901, 70, UMTL_TEX_2D_MS, 16, 16, 8, UMTL_USAGE_RENDER_TARGET);   /* 8x: lavapipe makes 1 and 4 only */
	int ok = sp_sync(8002);
	uint32_t why = note_for(901);
	printf("0.8 guest: records %#x (%d bytes) and %#x (%d bytes) first, RESP_STATS %u bytes; an 8x texture: %s, slot "
	       "error %d\n", h0.op, rl, h1.op, tlrec_len, last_stats_size, why ? "refused (notice)" : "made", st->error);
	CHECK(h0.op == UMTL_RESP_FORMATS && h1.op == UMTL_RESP_TEXLIMITS, "0.8 guest: first records %#x %#x", h0.op, h1.op);
	CHECK(ok && !st->error && last_stats_size == UMTL_STATS_08_SIZE, "0.8 guest: slot after the 8x texture: error %d",
	      st->error);
	pf_destroy(900);
	pf_destroy(901);
	CHECK(sp_sync(8003) && !st->error, "0.8 guest: destroy");
	sp_close();
}

/* h28: a release waits only for the command buffers that used the memory (umtl_vk.c uvk_mem_release) */
#define MEMRA_ID 0x80000071u             /* guest RAM [24M, 40M): two 8 MiB buffers a long command buffer copies */
#define MEMRB_ID 0x80000072u             /* guest RAM [40M, 44M): one buffer no command buffer uses */
static void relwait(void)
{
	struct mtld_seg sa = { 24ull << 20, 16ull << 20 }, sb = { 40ull << 20, 4ull << 20 };
	CHECK(mtld_mem_import(L, 0, MEMRA_ID, MTLD_MEMF_COHERENT, &sa, 1) == 0, "relwait: import A");
	CHECK(mtld_mem_import(L, 0, MEMRB_ID, MTLD_MEMF_COHERENT, &sb, 1) == 0, "relwait: import B");
	uint32_t *src = (uint32_t *)(void *)(ram + (24ull << 20)), *dst = (uint32_t *)(void *)(ram + (32ull << 20));
	for (uint32_t i = 0; i < (8u << 20) / 4; i++) {
		src[i] = i * 2654435761u;
		dst[i] = 0;
	}
	struct umtl_buffer_create ba = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(ba) }, 960, MEMRA_ID, 0, 8u << 20,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&ba);
	ba.handle = 961;
	ba.offset = 8u << 20;
	put(&ba);
	struct umtl_buffer_create bb = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(bb) }, 962, MEMRB_ID, 0, 4u << 20,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&bb);
	uint64_t v = __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) + 1;
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 8000, 0 };
	put(&cb);
	for (int k = 0; k < 96; k++) {
		struct umtl_copy_buffer cp = { { UMTL_OP_COPY_BUFFER, 0, sizeof(cp) }, 960, 961, 0, 0, 8u << 20 };
		put(&cp);
	}
	struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, 8000, 0, v };
	put(&cm);
	struct umtl_destroy d2 = { { UMTL_OP_DESTROY, 0, sizeof(d2) }, 962, 0 };
	put(&d2);
	kick();
	/* as the guest's umtl_chan does: release only after the helper consumed the ring up to the free */
	uint64_t t0 = now_ns();
	while (__atomic_load_n(&cmd->tail, __ATOMIC_ACQUIRE) != head && now_ns() - t0 < 5000000000ull)
		usleep(50);
	uint64_t r0 = now_ns();
	int rb = mtld_mem_release(L, 0, MEMRB_ID);
	uint64_t rbt = now_ns() - r0;
	int inflight = __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) < v;
	CHECK(rb == 0, "relwait: release B %d", rb);
	printf("relwait: an unused memory released in %.3f ms with the command buffer %s\n", rbt / 1e6,
	       inflight ? "still in flight" : "already done (inconclusive)");
	CHECK(inflight, "relwait: the command buffer finished before B's release returned (%.3f ms): no proof",
	      rbt / 1e6);
	struct umtl_destroy da = { { UMTL_OP_DESTROY, 0, sizeof(da) }, 960, 0 };
	put(&da);
	da.handle = 961;
	put(&da);
	kick();
	t0 = now_ns();
	while (__atomic_load_n(&cmd->tail, __ATOMIC_ACQUIRE) != head && now_ns() - t0 < 5000000000ull)
		usleep(50);
	r0 = now_ns();
	int ra = mtld_mem_release(L, 0, MEMRA_ID);
	uint64_t rat = now_ns() - r0;
	int done = __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) >= v;
	CHECK(ra == 0, "relwait: release A %d", ra);
	CHECK(done, "relwait: A acknowledged while the command buffer using it was still in flight");
	uint32_t bad = 0;
	for (uint32_t i = 0; i < (8u << 20) / 4; i++)
		bad += dst[i] != i * 2654435761u;
	CHECK(bad == 0, "relwait: %u words of the copy wrong", bad);
	printf("relwait: the used memory released in %.3f ms, after its command buffer (%u words wrong)\n", rat / 1e6,
	       bad);
	/* the same size again, at B's range: a fresh import and a buffer on it work */
	memset(ram + (40ull << 20), 0x5a, 4u << 20);
	CHECK(mtld_mem_import(L, 0, MEMRB_ID, MTLD_MEMF_COHERENT, &sb, 1) == 0, "relwait: import B again");
	put(&bb);
	v = __atomic_load_n(&st->timeline[0], __ATOMIC_SEQ_CST) + 1;
	cb.cb = 8001;
	put(&cb);
	struct umtl_fill_buffer fb = { { UMTL_OP_FILL_BUFFER, 0, sizeof(fb) }, 962, 0x3c, { 0, 0, 0 }, 0, 4u << 20 };
	put(&fb);
	cm.cb = 8001;
	cm.value = v;
	put(&cm);
	kick();
	uint64_t w = 0;
	CHECK(wait_fence(0, v, &w), "relwait: fill on B again (error %d op %#x)", st->error, st->error_op);
	const uint8_t *pb = ram + (40ull << 20);
	CHECK(pb[0] == 0x3c && pb[(4u << 20) - 1] == 0x3c, "relwait: fill on B again wrong (%#x %#x)", pb[0],
	      pb[(4u << 20) - 1]);
	put(&d2);
	kick();
	t0 = now_ns();
	while (__atomic_load_n(&cmd->tail, __ATOMIC_ACQUIRE) != head && now_ns() - t0 < 5000000000ull)
		usleep(50);
	CHECK(mtld_mem_release(L, 0, MEMRB_ID) == 0, "relwait: release B again");
}

#include "ctlthr.inc.c"   /* control thread tests (XNU_UM_TEST_CTL) */

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s xnu-um-metald [frames]\n", argv[0]);
		return 2;
	}
	int frames = argc > 2 ? atoi(argv[2]) : 120;
	int ramfd = memfd_create("xnu-um-gpu", MFD_CLOEXEC);   /* the launcher accepts only the GPU window memfd */
	if (ramfd < 0 || ftruncate(ramfd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ramfd, 0);
	/* the gpu backend's K_SLOT_OPEN work: status page and ring headers */
	uint8_t *win = ram + WIN_OFF;
	st = (void *)win;
	cmd = (void *)(win + CMD_OFF);
	resp = (void *)(win + RESP_OFF);
	cmd->size = CMD_SIZE; cmd->data_offset = 256;
	resp->size = RESP_SIZE; resp->data_offset = 256;
	st->open = 1;

	girq = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	struct mtld_launch_cfg lc;
	memset(&lc, 0, sizeof(lc));
	lc.helper_path = argv[1];
	lc.mem_fd = ramfd;               /* the GPU window memfd (P-G8): here a fake one */
	lc.cfg.mem_size = RAM_SIZE;
	lc.cfg.nslots = 16;
	lc.cfg.threads = 2;
	lc.cfg.mem_budget = 128ull << 20;   /* h22: small, so devmem_refusal() reaches it */
	lc.cfg.slot_budget = 256ull << 20;
	lc.cfg.flags = MTLD_CFG_ROBUST;
	lc.require_ns = getenv("XNU_UM_TEST_REQUIRE_NS") && atoi(getenv("XNU_UM_TEST_REQUIRE_NS"));
	lc.trap_unknown = 1;
	if (getenv("METALD_NO_RLIMIT"))    /* ASan reserves terabytes of shadow: only the sanitizer run drops the limit */
		lc.rlimit_data = UINT64_MAX;             /* any syscall outside the allowlist kills the helper: the test then fails */
	lc.verbose = getenv("METALD_VERBOSE") != NULL;
	lc.on_irq = on_irq;
	struct mtld_ready rdy;
	const char *why = NULL;
	{   /* P-G8: any other memfd (guest RAM) is refused before anything is spawned */
		struct mtld_launch_cfg bad = lc;
		bad.mem_fd = memfd_create("xnu-um-ram", MFD_CLOEXEC);
		struct mtld_launcher *BL = NULL;
		CHECK(bad.mem_fd >= 0 && ftruncate(bad.mem_fd, (off_t)RAM_SIZE) == 0 && mtld_spawn(&bad, &BL, &rdy, &why) != 0 &&
		      BL == NULL, "spawn with a non-GPU memfd must fail");
		if (bad.mem_fd >= 0)
			close(bad.mem_fd);
		bad.mem_fd = ramfd;
		bad.cfg.mem_size = (uint64_t)RAM_SIZE + 4096;   /* larger than the memfd */
		CHECK(mtld_spawn(&bad, &BL, &rdy, &why) != 0 && BL == NULL, "spawn with mem_size > the memfd must fail");
		why = NULL;
	}
	uint64_t t0 = now_ns();
	int rc = mtld_spawn(&lc, &L, &rdy, &why);
	CHECK(rc == 0, "spawn: %d (%s)", rc, why ? why : "");
	if (rc)
		return 1;
	printf("helper ready in %.1f ms (launcher: spawn to CONFIG ACK %.1f ms; sandbox locked; own namespaces: %s; seed: "
	       "%d): %s (vendor %#x device %#x)\n", (now_ns() - t0) / 1e6, mtld_ready_ns(L) / 1e6,
	       mtld_isolated(L) ? "yes" : "no", mtld_seed_state(L), rdy.device_name, rdy.vendor_id, rdy.device_id);

	struct mtld_slot_open so = { .slot = 0, .pid = 4242, .off = WIN_OFF, .len = WIN_LEN, .cmd_off = CMD_OFF,
	                             .resp_off = RESP_OFF, .cmd_size = CMD_SIZE, .resp_size = RESP_SIZE };
	CHECK(mtld_slot_open(L, &so) == 0, "slot open");
	struct mtld_seg segs[2] = { { SEG_A, 2u << 20 }, { SEG_B, 2u << 20 } };
	CHECK(mtld_mem_import(L, 0, MEM_ID, MTLD_MEMF_COHERENT, segs, 2) == 0, "mem import");

	/* objects: 1 = readback buffer (256x256 BGRA8), 2 = private RT texture, 3 = buffer across the segment seam,
	   4 = copy target, 5 = shared linear 64x64 RGBA8 texture (shadow path) */
	struct umtl_hello he = { { UMTL_OP_HELLO, 0, sizeof(he) }, UMTL_VERSION_MAJOR, UMTL_VERSION_MINOR, 0 };
	put(&he);
	struct umtl_buffer_create b1 = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(b1) }, 1, MEM_ID, 0, 256 * 256 * 4,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&b1);
	struct umtl_texture_create t2;
	memset(&t2, 0, sizeof(t2));
	t2.h = (struct umgpu_rec_hdr){ UMTL_OP_TEXTURE_CREATE, 0, sizeof(t2) };
	t2.handle = 2; t2.type = UMTL_TEX_2D; t2.pixel_format = 80; t2.width = 256; t2.height = 256; t2.depth = 1;
	t2.mip_levels = 1; t2.array_length = 1; t2.sample_count = 1; t2.storage = UMTL_STORAGE_PRIVATE;
	t2.usage = UMTL_USAGE_RENDER_TARGET | UMTL_USAGE_SHADER_READ;
	put(&t2);
	struct umtl_buffer_create b3 = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(b3) }, 3, MEM_ID, (2u << 20) - 4096, 8192,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&b3);
	struct umtl_buffer_create b4 = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(b4) }, 4, MEM_ID, 3u << 20, 8192,
	                                 UMTL_STORAGE_SHARED, 0 };
	put(&b4);
	struct umtl_texture_create t5 = t2;
	t5.handle = 5; t5.pixel_format = 70; t5.width = 64; t5.height = 64; t5.storage = UMTL_STORAGE_SHARED;
	t5.mem = MEM_ID; t5.offset = (3u << 20) + 65536; t5.bytes_per_row = 256; t5.usage = UMTL_USAGE_RENDER_TARGET;
	put(&t5);
	kick();

	struct umtl_stats s0;
	stats_query(1, &s0);
	CHECK(!st->error, "setup error %d op %#x obj %#x", st->error, st->error_op, st->error_obj);

	uint64_t wait_ns = 0, db0 = guest_doorbells, worst = 0;
	int bad_px = 0, bad_fill = 0, bad_copy = 0, bad_t5 = 0;
	uint64_t t_start = now_ns();
	for (int f = 0; f < frames; f++) {
		uint8_t r8 = (uint8_t)(f * 7), fv = (uint8_t)(0x40 + f);
		struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, (uint32_t)f + 1, 0 };
		put(&cb);
		struct umtl_render_begin rp;
		memset(&rp, 0, sizeof(rp));
		rp.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rp) };
		rp.ncolor = 2;
		rp.color[0] = (struct umtl_color_att){ 2, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0,
		                                       { r8 / 255.0f, 128 / 255.0f, 64 / 255.0f, 1.0f } };
		rp.color[1] = (struct umtl_color_att){ 0, 0, 0, 0, 0, 0, { 0, 0, 0, 0 } };
		put(&rp);
		struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
		put(&re);
		struct umtl_copy_tex_buf ct;
		memset(&ct, 0, sizeof(ct));
		ct.h = (struct umgpu_rec_hdr){ UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(ct) };
		ct.texture = 2; ct.buffer = 1; ct.w = 256; ct.hgt = 256; ct.d = 1; ct.bytes_per_row = 1024;
		put(&ct);
		struct umtl_fill_buffer fb = { { UMTL_OP_FILL_BUFFER, 0, sizeof(fb) }, 3, fv, { 0, 0, 0 }, 0, 8192 };
		put(&fb);
		struct umtl_copy_buffer cp = { { UMTL_OP_COPY_BUFFER, 0, sizeof(cp) }, 3, 4, 0, 0, 8192 };
		put(&cp);
		/* second pass: shared linear texture, clear to (f, 255-f, 0, 255) */
		struct umtl_render_begin rp5;
		memset(&rp5, 0, sizeof(rp5));
		rp5.h = (struct umgpu_rec_hdr){ UMTL_OP_RENDER_BEGIN, 0, sizeof(rp5) };
		rp5.ncolor = 1;
		rp5.color[0] = (struct umtl_color_att){ 5, 0, 0, UMTL_LOAD_CLEAR, UMTL_STORE_STORE, 0,
		                                        { r8 / 255.0f, (255 - r8) / 255.0f, 0, 1.0f } };
		put(&rp5);
		put(&re);
		struct umtl_cb_commit cm = { { UMTL_OP_CB_COMMIT, 0, sizeof(cm) }, (uint32_t)f + 1, 0, (uint64_t)f + 1 };
		put(&cm);
		kick();
		uint64_t w0 = wait_ns;
		if (!wait_fence(0, (uint64_t)f + 1, &wait_ns)) {
			CHECK(0, "frame %d: fence wait failed (error %d op %#x)", f, st->error, st->error_op);
			break;
		}
		if (wait_ns - w0 > worst)
			worst = wait_ns - w0;
		/* verify like the guest would, after the fence */
		const uint8_t *px = obj(0);
		for (int i = 0; i < 256 * 256; i += 997)
			if (px[4 * i] != 64 || px[4 * i + 1] != 128 || px[4 * i + 2] != r8 || px[4 * i + 3] != 255)
				bad_px++;
		if (obj((2u << 20) - 4096)[0] != fv || obj((2u << 20) - 1)[0] != fv || obj(2u << 20)[0] != fv ||
		    obj((2u << 20) + 4095)[0] != fv)
			bad_fill++;
		if (obj(3u << 20)[0] != fv || obj((3u << 20) + 8191)[0] != fv)
			bad_copy++;
		const uint8_t *p5 = obj((3u << 20) + 65536);
		if (p5[0] != r8 || p5[1] != 255 - r8 || p5[2] != 0 || p5[3] != 255 || p5[64 * 64 * 4 - 4] != r8)
			bad_t5++;
	}
	uint64_t t_total = now_ns() - t_start;
	CHECK(bad_px == 0, "clear readback wrong in %d samples", bad_px);
	CHECK(bad_fill == 0, "fill across the segment seam wrong in %d frames", bad_fill);
	CHECK(bad_copy == 0, "buffer copy wrong in %d frames", bad_copy);
	CHECK(bad_t5 == 0, "shared texture clear wrong in %d frames", bad_t5);

	struct umtl_stats s1;
	stats_query(2, &s1);
	double n = frames;
	printf("frames %d in %.1f ms (%.3f ms/frame); guest wait %.3f ms/frame avg, %.3f ms worst\n", frames, t_total / 1e6,
	       t_total / 1e6 / n, wait_ns / 1e6 / n, worst / 1e6);
	printf("per frame: guest doorbells %.2f, helper doorbells %.2f (idle wakeups %.2f), irqs %.2f, records %.1f "
	       "(%.0f bytes)\n", (guest_doorbells - db0) / n, (s1.doorbells - s0.doorbells) / n,
	       (s1.wakeups_idle - s0.wakeups_idle) / n, (s1.irqs - s0.irqs) / n, (s1.records - s0.records) / n,
	       (s1.record_bytes - s0.record_bytes) / n);
	printf("per frame: host CPU copies %.0f bytes, host GPU shadow copies %.0f bytes, gpu busy %.3f ms; "
	       "commits %llu completions %llu\n", (s1.host_copy_bytes - s0.host_copy_bytes) / n,
	       (s1.gpu_copy_bytes - s0.gpu_copy_bytes) / n, (s1.gpu_busy_ns - s0.gpu_busy_ns) / 1e6 / n,
	       (unsigned long long)s1.commits, (unsigned long long)s1.completions);
	CHECK(s1.commits == (uint64_t)frames && s1.completions == (uint64_t)frames, "commits/completions");
	/* t5 (64x64 shared render target, rows of 256 bytes) is a direct LINEAR image over guest memory where the driver
	   allows it (lavapipe does): no shadow, so 0 copies; with XNU_UM_METALD_NO_DIRECT, one 16 KiB download a frame.
	   The guest-memory pixel checks above (bad_t5) hold either way */
	uint64_t want_copy = getenv("XNU_UM_METALD_NO_DIRECT") ? (uint64_t)frames * 64 * 64 * 4 : 0;
	CHECK(s1.gpu_copy_bytes - s0.gpu_copy_bytes == want_copy, "shadow copies %llu, expected %llu",
	      (unsigned long long)(s1.gpu_copy_bytes - s0.gpu_copy_bytes), (unsigned long long)want_copy);

	struct mtld_stats_reply hs;
	CHECK(mtld_stats(L, &hs) == 0, "helper stats");
	printf("helper: mapped %llu KiB, peak RSS %llu MiB\n", (unsigned long long)(hs.mapped_bytes >> 10),
	       (unsigned long long)(hs.rss_bytes >> 20));

	const char *ml = getenv("XNU_UM_TEST_METALLIB");
	const char *tr = getenv("XNU_UM_TEST_TRIM");
	if (ml && *ml && tr && atoi(tr) > 0)
		trim_test(ml, atoi(tr));
	else if (ml && *ml)
		triangle(ml, frames);
	else
		printf("triangle: skipped (XNU_UM_TEST_METALLIB unset)\n");
	if (!(tr && atoi(tr) > 0))         /* h12 (not in the trim lifetime, whose checks are counted) */
		pixfmts(getenv("XNU_UM_TEST_INT_LIB"), (rdy.caps & MTLD_CAP_SHADERS) != 0, rdy.device_name);

	relwait();                         /* h28 */
	const char *ctl = getenv("XNU_UM_TEST_CTL");
	if (ctl && *ctl) {                 /* the control thread tests, then the end they test (no other tests) */
		if (!strncmp(ctl, "hooks", 5)) {   /* xnu-um-metald-open only */
			ct_hooks(ctl);
		} else {
			ctl_tests(ctl);
			if (strcmp(ctl, "refuse"))   /* P-MTL-KA ctlr: its own lifetime, a plain shutdown */
				ct_test4(!strcmp(ctl, "lost"));
		}
		printf("test_metald: %d checks, %d failures\n", checks, fails);
		return fails ? 1 : 0;
	}
	/* hostile record: a copy past the end of buffer 4 must fail the slot, not the helper */
	struct umtl_cb_begin cb = { { UMTL_OP_CB_BEGIN, 0, sizeof(cb) }, 9999, 0 };
	put(&cb);
	struct umtl_copy_buffer bad = { { UMTL_OP_COPY_BUFFER, 0, sizeof(bad) }, 3, 4, 0, 1, 8192 };
	put(&bad);
	kick();
	uint64_t dummy = 0;
	wait_fence(0, ~0ull, &dummy);
	CHECK(st->error == -34 && st->error_op == UMTL_OP_COPY_BUFFER, "error %d op %#x", st->error, st->error_op);
	struct umtl_resp_error er;
	int got = 0;
	for (int i = 0; i < 100 && !got; i++) {
		got = read_resp(&er, sizeof(er)) && er.h.op == UMTL_RESP_ERROR;
		if (!got)
			usleep(1000);
	}
	CHECK(got && er.detail == UMTL_E_RANGE, "RESP_ERROR detail %u", got ? er.detail : 0);

	if (pf_missing)
		pf_refusal(pf_missing);
	devmem_refusal();
	if (pf_phys) {                     /* h13, h14 (not in the trim lifetime either) */
		fmt_contract();
		texlimits_check();
		old_guest();
	}
	CHECK(mtld_mem_release(L, 0, MEM_ID) == 0, "mem release");
	CHECK(mtld_slot_close(L, 0) == 0, "slot close");
	int ex = mtld_shutdown(L);
	CHECK(ex == 0, "helper exit status %#x", ex);
	printf("test_metald: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
