/*
 * prom24 join test: the gpu core's async kernel answers (umgpu_core.c) on metal's real hooks (umtl_gpuhook.c) and
 * launcher (umtl_launch.c), against metal's scripted helper (host/backends/metal/tests/fake_metald.c: no GPU).
 * The kernel side is played here: tagged records into the kernel ring, answers read from umgpu_ka_area.
 *   ooo      a slot close the helper works on for 800 ms: another slot's open and import are answered meanwhile
 *   five     5 closes queued in the helper (two of 1200 ms): all answered 0, none killed (each has its own deadline)
 *   order    a release in flight, the same slot's next import waits behind it and is answered after it
 *   wedge    a close the helper never answers: kill, reap, then -DE_IO (CTMO: the slot stays open with its import);
 *            the respawned helper serves a new slot; the old slot's next close answers 0
 *   legacy   no opt-in: the same hooks serve in order (kring_done / kring_status)
 * Build: test build bounds (MTLD_ACK_TIMEOUT_MS 1500, MTLD_REAP_MS 1000, MTLD_TEST_HOOKS). Needs a Vulkan ICD for
 * umgpu_create (lavapipe) and XNU_UM_METALD_PATH = fake_metald. Exit 77 = skipped.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/backends/gpu/umgpu_internal.h"
#include "../../host/backends/metal/tests/ka_fake.h"
#include "../../drivers/UMGPU/user/umgpu_enc.h"

#define WIN_PA    0x100000000ull
#define WIN_SIZE  (64ull << 20)
#define SHM_OFF   (1ull << 20)          /* the gpu0 shm inside the window; offset 0 is the fake's control block */
#define IMP_OFF   (16ull << 20)
#define LEN       16384ull
#define NSLOTS    8

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

/* ---- runtime symbols the hooks and the launcher use (as metal's test_ctmo.c) */
int um_verbose;
static int kills_seen;
void um_log(const char *fmt, ...)
{
	char b[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (strstr(b, "exited"))
		__atomic_add_fetch(&kills_seen, 1, __ATOMIC_SEQ_CST);
	fprintf(stderr, "xnu-um: %s\n", b);
}
uint32_t um_ncpus(void) { return 2; }
static int gfd = -1;
static uint8_t *gwin;
int um_gpu_window(uint64_t *pa, uint64_t *size, int *memfd)
{
	*pa = WIN_PA;
	*size = WIN_SIZE;
	*memfd = gfd;
	return 1;
}
const struct umgpu_mtl_ops *umtl_gpu_hooks(void **ctx);

static void *pa_to_hva(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	if (pa < WIN_PA || len > WIN_SIZE || pa - WIN_PA > WIN_SIZE - len)
		return NULL;
	return gwin + (pa - WIN_PA);
}
static void raise_irq(void *ctx) { (void)ctx; }

static struct ka_ctl *K;
static struct umgpu_dev *gpu;
static struct umgpu_shm_header *hdr;
static const struct umgpu_mtl_ops *ops;
static void *octx;
static void doorbell(void *ctx) { (void)ctx; umgpu_notify(gpu, UMGPU_QUEUE_KERNEL); }
static void ring_wait(void *ctx) { (void)ctx; usleep(200); }

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ---- kernel side */
static struct umgpu_ring_prod kprod;
static uint32_t ksent;
static uint16_t ans_tag[512];
static int ans_rc[512];
static uint64_t ans_ms[512];
static int nans;
static uint32_t tail;

static int dev_up(int async)
{
	memset(gwin, 0, SHM_OFF + (4ull << 20));
	K = (struct ka_ctl *)(void *)gwin;
	K->magic = KA_MAGIC;
	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.nslots = NSLOTS;
	gc.cmd_ring_size = 4096;
	gc.resp_ring_size = 4096;
	gc.mtl = ops;
	gc.mtl_ctx = octx;
	struct umdev_env ge;
	memset(&ge, 0, sizeof(ge));
	ge.shm = gwin + SHM_OFF; ge.shm_size = umgpu_shm_size(&gc); ge.shm_pa = WIN_PA + SHM_OFF; ge.pa_to_hva = pa_to_hva;
	ge.ram_fd = -1; ge.ram_phys_base = WIN_PA; ge.ram_size = WIN_SIZE; ge.raise_irq = raise_irq; ge.gpu_fd = -1;
	const char *why = "";
	if (umgpu_create(&ge, &gc, &gpu, &why)) {
		printf("SKIP: umgpu_create failed: %s\n", why);
		return -1;
	}
	hdr = (struct umgpu_shm_header *)(void *)(gwin + SHM_OFF);
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	ksent = hdr->kring_done;
	if (async)
		__atomic_store_n(&hdr->ka.enable, UMGPU_KA_ENABLE, __ATOMIC_RELEASE);
	nans = 0;
	tail = 0;
	return 0;
}

static void push(struct umgpu_stream s, uint16_t tag)
{
	((struct umgpu_rec_hdr *)(void *)s.buf)->flags = tag;
	umgpu_ring_push_stream(&kprod, s.buf, s.len, doorbell, ring_wait, NULL);
	umgpu_stream_free(&s);
}
static int ksend(struct umgpu_stream s)   /* in-order protocol */
{
	__atomic_store_n(&hdr->kring_status, 0, __ATOMIC_RELEASE);
	push(s, 0);
	uint32_t seq = ++ksent;
	uint64_t end = now_ms() + 10000;
	while ((int32_t)(__atomic_load_n(&hdr->kring_done, __ATOMIC_ACQUIRE) - seq) < 0)
		if (now_ms() > end)
			return -1000;
		else
			usleep(200);
	return __atomic_load_n(&hdr->kring_status, __ATOMIC_ACQUIRE);
}
static void poll_answers(void)
{
	uint32_t head = __atomic_load_n(&hdr->ka.head, __ATOMIC_ACQUIRE);
	while (tail != head && nans < 512) {
		const struct umgpu_ka_answer *a = (const void *)&hdr->ka.ans[tail % UMGPU_KA_ANSWERS];
		ans_tag[nans] = (uint16_t)a->tag;
		ans_rc[nans] = a->status;
		ans_ms[nans] = now_ms();
		nans++;
		tail++;
	}
	__atomic_store_n(&hdr->ka.tail, tail, __ATOMIC_RELEASE);
}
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
		usleep(500);
	}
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
	r->segs[0] = (struct umgpu_seg){ WIN_PA + IMP_OFF + n * LEN, LEN };
	return s;
}
static struct umgpu_stream rec_release(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_release *r = UMGPU_REC(&s, struct umgpu_k_memory_release, UMGPU_OP_K_MEMORY_RELEASE);
	r->slot = slot; r->id = UMGPU_KERNEL_ID_BASE + n;
	return s;
}
static int arec(struct umgpu_stream s, uint16_t tag, unsigned ms)
{
	push(s, tag);
	int i = answer_of(tag, ms);
	return i < 0 ? -1000 : ans_rc[i];
}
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

/* ---- cases */
static void t_ooo(void)
{
	CHECK(arec(rec_open(1), 1, 5000) == 0 && arec(rec_import(1, 1), 2, 3000) == 0, "slot 1 open, import");
	K->close_delay_ms[1] = 800;
	uint64_t t0 = now_ms();
	push(rec_close(1), 3);
	usleep(50000);
	uint64_t t1 = now_ms();
	CHECK(arec(rec_open(2), 4, 3000) == 0 && arec(rec_import(2, 2), 5, 3000) == 0, "slot 2 open, import");
	uint64_t t2 = now_ms();
	int ic = answer_of(3, 5000);
	CHECK(ic >= 0 && ans_rc[ic] == 0, "slot 1 close answered 0");
	CHECK(t2 - t1 < 300, "slot 2 served in %llu ms behind slot 1's close", (unsigned long long)(t2 - t1));
	CHECK(ic >= 0 && ans_ms[ic] - t0 >= 750, "close answered after %llu ms (helper works 800)",
	      (unsigned long long)(ic >= 0 ? ans_ms[ic] - t0 : 0));
	printf("ooo: slot 2 open+import %llu ms during slot 1's close, close answered after %llu ms\n",
	       (unsigned long long)(t2 - t1), (unsigned long long)(ic >= 0 ? ans_ms[ic] - t0 : 0));
	K->close_delay_ms[1] = 0;
	CHECK(arec(rec_close(2), 6, 5000) == 0, "slot 2 close");
	CHECK(open_slots() == 0 && live_imports() == 0, "ooo end: %u open, %u imports", open_slots(), live_imports());
}

static void t_five(void)
{
	for (uint32_t s = 0; s < 5; s++)
		CHECK(arec(rec_open(s), (uint16_t)(10 + s), 5000) == 0 && arec(rec_import(s, 10 + s), (uint16_t)(20 + s), 3000) == 0,
		      "open, import %u", s);
	K->close_delay_ms[1] = 1200;
	K->close_delay_ms[3] = 1200;
	int k0 = kills_seen;
	uint64_t t0 = now_ms();
	for (uint32_t s = 0; s < 5; s++)
		push(rec_close(s), (uint16_t)(30 + s));
	uint64_t last = 0;
	for (uint32_t s = 0; s < 5; s++) {
		int i = answer_of((uint16_t)(30 + s), 8000);
		CHECK(i >= 0 && ans_rc[i] == 0, "close %u answered 0 (%d)", s, i >= 0 ? ans_rc[i] : 1);
		if (i >= 0 && ans_ms[i] - t0 > last)
			last = ans_ms[i] - t0;
	}
	CHECK(kills_seen == k0, "no helper killed");
	CHECK(last >= 2300, "the last close came after %llu ms (> one 1500 ms deadline)", (unsigned long long)last);
	printf("five: 5 closes answered 0, last after %llu ms, kills %d\n", (unsigned long long)last, kills_seen - k0);
	K->close_delay_ms[1] = K->close_delay_ms[3] = 0;
	CHECK(open_slots() == 0 && live_imports() == 0, "five end: %u open, %u imports", open_slots(), live_imports());
}

static void t_order(void)
{
	CHECK(arec(rec_open(1), 40, 5000) == 0 && arec(rec_import(1, 40), 41, 3000) == 0, "open, import");
	K->release_delay_ms = 600;
	uint64_t t0 = now_ms();
	push(rec_release(1, 40), 42);
	push(rec_import(1, 41), 43);      /* waits behind the release */
	usleep(50000);
	CHECK(arec(rec_open(2), 44, 3000) == 0, "slot 2 open meanwhile");
	int ir = answer_of(42, 5000), ii = answer_of(43, 5000);
	CHECK(ir >= 0 && ii > ir && ans_rc[ir] == 0 && ans_rc[ii] == 0, "release then import, both 0 (%d %d)", ir, ii);
	printf("order: release answered after %llu ms, the import behind it after %llu ms\n",
	       (unsigned long long)(ir >= 0 ? ans_ms[ir] - t0 : 0), (unsigned long long)(ii >= 0 ? ans_ms[ii] - t0 : 0));
	K->release_delay_ms = 0;
	CHECK(arec(rec_close(1), 45, 5000) == 0 && arec(rec_close(2), 46, 5000) == 0, "closes");
	CHECK(open_slots() == 0 && live_imports() == 0, "order end");
}

static void t_wedge(void)
{
	CHECK(arec(rec_open(5), 50, 5000) == 0 && arec(rec_import(5, 50), 51, 3000) == 0, "open, import");
	K->noack_close = 5 + 1;
	int k0 = kills_seen;
	uint64_t t0 = now_ms();
	push(rec_close(5), 52);
	usleep(300000);
	poll_answers();
	int early = answer_of(52, 0);
	CHECK(early < 0, "no answer before the reap");
	int ic = answer_of(52, 10000);
	int wrc = ic >= 0 ? ans_rc[ic] : 1;
	/* checked at once after the answer: the reap ("exited") came first (condition 1) */
	CHECK(kills_seen > k0, "the helper was killed and reaped before the answer");
	/* launcher before metal's no-ACK change: -DE_IO, and the slot stays open with its import (P-MTL-CTMO).
	   After it: 0 once the helper is reaped (its mappings are gone), and the slot is closed with nothing left. */
	CHECK(wrc == -DE_IO || wrc == 0, "unanswered close: -DE_IO or 0 after the reap (%d)", wrc);
	int wedge_closed = wrc == 0;
	if (wrc == -DE_IO)
		CHECK(gpu->slots[5].open && gpu->slots[5].nimports == 1, "CTMO: slot 5 stays open with its import");
	else if (wrc == 0)
		CHECK(!gpu->slots[5].open && gpu->slots[5].nimports == 0, "answer 0: slot 5 closed, its import gone");
	printf("wedge: close answered %d after %llu ms (%s)\n", wrc, (unsigned long long)(ic >= 0 ? ans_ms[ic] - t0 : 0),
	       wedge_closed ? "closed after the reap" : "kept open, CTMO");
	K->noack_close = 0;
	/* the respawned helper: a new slot works; the old slot's close now answers 0 (its generation is gone) */
	int ro = -1000;
	for (int t = 0; t < 40 && ro != 0; t++) {   /* the respawn takes a moment: ENODEV until it is up */
		ro = arec(rec_open(6), (uint16_t)(60 + t), 3000);
		if (ro)
			usleep(100000);
	}
	CHECK(ro == 0, "a new slot opens on the respawned helper (%d)", ro);
	if (!wedge_closed)
		CHECK(arec(rec_close(5), 53, 5000) == 0, "the old slot's close answers 0 now");
	CHECK(arec(rec_close(6), 54, 5000) == 0, "new slot closes");
	CHECK(open_slots() == 0 && live_imports() == 0, "wedge end: %u open, %u imports", open_slots(), live_imports());
}

static void t_legacy(void)
{
	K->close_delay_ms[1] = 300;
	int a = ksend(rec_open(1)), b = ksend(rec_import(1, 70)), c = ksend(rec_release(1, 70)), e = ksend(rec_close(1));
	CHECK(!a && !b && !c && !e, "legacy answers %d %d %d %d", a, b, c, e);
	CHECK(hdr->ka.active == 0, "legacy: no async");
	K->close_delay_ms[1] = 0;
	CHECK(open_slots() == 0 && live_imports() == 0, "legacy end");
}

static int run(const char *name, int async, void (*fn)(void))
{
	if (dev_up(async))
		return 77;
	int f0 = fails;
	fn();
	CHECK(umgpu_idle(gpu, 5000000000ull) == 0, "%s: idle", name);
	umgpu_destroy(gpu);   /* device_gone: the helper is shut down; the next device starts a new one */
	gpu = NULL;
	printf("%s: %s\n", name, fails == f0 ? "ok" : "FAILED");
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(240);
	if (!getenv("XNU_UM_METALD_PATH")) {
		printf("SKIP: XNU_UM_METALD_PATH (fake_metald) not set\n");
		return 77;
	}
	gfd = memfd_create("xnu-um-gpu", MFD_CLOEXEC);
	if (gfd < 0 || ftruncate(gfd, (off_t)WIN_SIZE))
		return 2;
	gwin = mmap(NULL, WIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
	if (gwin == MAP_FAILED)
		return 2;
	ops = umtl_gpu_hooks(&octx);
	if (run("ooo", 1, t_ooo) == 77)
		return 77;
	run("five", 1, t_five);
	run("order", 1, t_order);
	run("wedge", 1, t_wedge);
	run("legacy", 0, t_legacy);
	if (fails) {
		printf("test_ka_join: FAILED (%d failures)\n", fails);
		return 1;
	}
	printf("test_ka_join: PASSED (0 failures)\n");
	return 0;
}
