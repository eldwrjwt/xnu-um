/*
 * Host-only test: a client's batch that waits on a timeline value nobody has signalled yet is held back by the host
 * (umgpu_core.c, "held work") instead of being given to the one shared queue, so it cannot stop other clients' GPU
 * work or the host's single worker. Cases (each slot is one client; each check has a 3 s limit unless noted):
 *   alive    client 1 waits and stays open: client 2's submit, import and release (a GPU wait) are answered; client 1's
 *            own CPU signal then releases its batch.
 *   close    client 1 waits and is closed: the close is answered 0 at once (held work dropped), client 2 goes on.
 *   destroy  held batch with a fill; its buffer and command buffer are DESTROYed while held; then the signal: the
 *            batch runs (data checked), no error, nothing kept.
 *   unrel    held batch; a buffer on another import is DESTROYed and that import released: answered 0, the destroy
 *            runs at the release; then the signal: the held batch runs, no error.
 *   used     held batch filling an import; that import is released: answered 0, the held work is dropped and the
 *            client told (-EIO on SUBMIT); the fill never runs.
 *   busy     CB_BEGIN on a held command buffer: -EBUSY.
 *   inval    present (signals sem = 1), held batch waiting on it (fills), MEMORY_INVALIDATE, in one stream: the ring
 *            stops at the invalidate until the present's signal releases the batch; the copy-out has the fill's data.
 *   full     1024 held batches: the next submit with a present of the slot pending stops only that ring, and goes on
 *            when the present signals; at 1024 a SEMAPHORE_SIGNAL still passes; with nothing pending the next submit
 *            fails only that slot (-ENOMEM), the others go on, and the slot works again after reopen.
 *   stall    the GPU makes no progress (fake vkWaitSemaphores: VK_TIMEOUT): a release answers -EIO once after the
 *            limit, later ones at once, VK opens and imports are refused; when progress moves again all work again.
 *   race     the last batch completes just as a long wait gives up: the stall flag must not outlive it (open and
 *            import work again at once).
 *   present  64 held presents of a 2048x1024 image: no staging memory while held; on release at most the staging
 *            budget in flight (peak RSS growth measured), all 64 shown.
 *   inval2   held batch; invalidates of an unrelated shadow import and of device memory (no copy-out), then the
 *            signal, in one stream: the ring does not stop, the batch runs.
 *   budget   1200 presents without signals; the FIFO fills while the staging budget holds back presents whose wait
 *            is met: the slot waits, all are shown, no failure.
 *   defer    20000 destroys behind one held batch: all queued, no failure; they run after the signal.
 *   streamfail  the FIFO cap is reached inside an EXEC_STREAM: the slot fails and the rest of the stream is dropped.
 *   lost     (last) a ring stopped at an invalidate, then the completer finds the device lost: the slot drains and
 *            hears DEVICE_LOST without another doorbell.
 * Usage: test_hang      (needs a Vulkan ICD, e.g. lavapipe; exit 77 = skipped). Imports are shadow copies
 * (UMGPU_FORCE_SHADOW=1) so MEMORY_INVALIDATE shows what the GPU wrote.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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
#define LIMIT_MS  3000
#define LEN       16384ull
#define NOANSWER  (-999)

static uint8_t *ram;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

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
static uint32_t queue = UMGPU_QUEUE_KERNEL;
static void doorbell(void *ctx) { (void)ctx; umgpu_notify(gpu, queue); }
static void ring_wait(void *ctx) { (void)ctx; usleep(200); }

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int presents;
static uint64_t max_staging;   /* staging bytes in flight seen at a present, this one included */
/* called by the completer with gpu->lock held */
static void present_sink(void *ctx, uint32_t display, uint32_t plane, const void *px, uint32_t w, uint32_t h,
                         uint32_t stride, uint32_t fmt)
{
	(void)ctx; (void)display; (void)plane; (void)px; (void)w; (void)h; (void)stride; (void)fmt;
	if (gpu->staging_bytes > max_staging)
		max_staging = gpu->staging_bytes;
	__atomic_fetch_add(&presents, 1, __ATOMIC_RELAXED);
}

/* fake vkWaitSemaphores for the stall case: no progress. The worker's long waits (the 20 s limit) take 300 ms and are
   counted; the completer's short polls return at once */
static int big_waits;
static VkResult VKAPI_CALL stuck_wait(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
	(void)dev; (void)wi;
	if (timeout >= 1000000000ull) {
		__atomic_fetch_add(&big_waits, 1, __ATOMIC_RELAXED);
		usleep(300000);
	} else {
		usleep(2000);
	}
	return VK_TIMEOUT;
}

/* race case: the last queued batch completes just as the worker's 20 s wait gives up. The worker's next read of the
   progress counter (from the thread that timed out) signals the batch's value, gives the completer up to 200 ms to
   take it, and still answers the old value. Without d->lock around that read and the stall flag, the completer takes
   the value and sleeps, and the flag set afterwards stays. */
static PFN_vkGetSemaphoreCounterValue real_counter;
static int race_armed, race_taken;
static pthread_t race_thr;
static uint64_t race_want;
static VkResult VKAPI_CALL race_wait(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
	(void)dev; (void)wi;
	if (timeout >= 1000000000ull) {
		race_thr = pthread_self();
		__atomic_store_n(&race_armed, 1, __ATOMIC_RELEASE);
	} else {
		usleep(2000);
	}
	return VK_TIMEOUT;
}
static uint64_t now_ms(void);
static VkResult VKAPI_CALL race_counter(VkDevice dev, VkSemaphore sem, uint64_t *v)
{
	if (sem == gpu->progress && __atomic_load_n(&race_armed, __ATOMIC_ACQUIRE) && pthread_equal(pthread_self(), race_thr)) {
		__atomic_store_n(&race_armed, 0, __ATOMIC_RELEASE);
		uint64_t c0 = 0;
		real_counter(dev, sem, &c0);
		VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = sem,
		                             .value = race_want };
		gpu->vk.vkSignalSemaphore(dev, &si);
		uint64_t t0 = now_ms();
		while (__atomic_load_n(&gpu->progress_done, __ATOMIC_ACQUIRE) < race_want && now_ms() - t0 < 200)
			usleep(500);
		race_taken = __atomic_load_n(&gpu->progress_done, __ATOMIC_ACQUIRE) >= race_want;
		*v = c0;
		return VK_SUCCESS;
	}
	return real_counter(dev, sem, v);
}
/* lost case: every wait reports a lost device */
static VkResult VKAPI_CALL lost_wait(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
	(void)dev; (void)wi; (void)timeout;
	return VK_ERROR_DEVICE_LOST;
}

/* ---- kernel ring, as drivers/UMGPU kernelSubmit does it: status cleared first, then publish */
static struct umgpu_ring_prod kprod;
static uint32_t ksent;
static uint32_t kpub(struct umgpu_stream *s)
{
	__atomic_store_n(&hdr->kring_status, 0, __ATOMIC_RELEASE);
	queue = UMGPU_QUEUE_KERNEL;
	umgpu_ring_push_stream(&kprod, s->buf, s->len, doorbell, ring_wait, NULL);
	umgpu_stream_free(s);
	return ++ksent;
}
/* ms until kring_done covers seq, or -1 after limit_ms */
static long kwait(uint32_t seq, long limit_ms)
{
	uint64_t t0 = now_ms();
	while ((int32_t)(__atomic_load_n(&hdr->kring_done, __ATOMIC_ACQUIRE) - seq) < 0) {
		if ((long)(now_ms() - t0) > limit_ms)
			return -1;
		usleep(100);
	}
	return (long)(now_ms() - t0);
}
static int kstatus(void) { return __atomic_load_n(&hdr->kring_status, __ATOMIC_ACQUIRE); }
/* the record's status, or NOANSWER after the limit */
static int ksync(uint32_t seq) { return kwait(seq, LIMIT_MS) < 0 ? NOANSWER : kstatus(); }
static uint32_t kopen(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_open *r = UMGPU_REC(&s, struct umgpu_k_slot_open, UMGPU_OP_K_SLOT_OPEN);
	r->slot = slot; r->pid = 4242; r->slot_class = UMGPU_SLOT_CLASS_VK;
	return kpub(&s);
}
static uint32_t kclose(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	UMGPU_REC(&s, struct umgpu_k_slot_close, UMGPU_OP_K_SLOT_CLOSE)->slot = slot;
	return kpub(&s);
}
static uint32_t kid(uint32_t n) { return UMGPU_KERNEL_ID_BASE + n; }
static uint8_t *gpage(uint32_t n) { return ram + (32ull << 20) + n * LEN; }
static uint32_t kimport(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_import *r = (struct umgpu_k_memory_import *)
		umgpu_rec(&s, UMGPU_OP_K_MEMORY_IMPORT, sizeof(*r) + sizeof(struct umgpu_seg));
	r->slot = slot; r->id = kid(n); r->size = LEN; r->flags = UMGPU_MEMF_COHERENT; r->nsegs = 1;
	r->segs[0] = (struct umgpu_seg){ PHYS_BASE + (32ull << 20) + n * LEN, LEN };
	return kpub(&s);
}
static uint32_t krelease(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_release *r = UMGPU_REC(&s, struct umgpu_k_memory_release, UMGPU_OP_K_MEMORY_RELEASE);
	r->slot = slot; r->id = kid(n);
	return kpub(&s);
}

/* ---- user rings: pushed, not waited for (the host may hold or stop them) */
static struct umgpu_slot_status *slot_st(uint32_t slot)
{
	return (struct umgpu_slot_status *)((uint8_t *)hdr + hdr->slot_offset + (uint64_t)slot * hdr->slot_size);
}
static void upub(uint32_t slot, struct umgpu_stream *s)
{
	struct umgpu_ring_prod up;
	umgpu_ring_prod_init(&up, (uint8_t *)slot_st(slot) + hdr->slot_cmd_offset);
	queue = UMGPU_QUEUE_SLOT(slot);
	umgpu_ring_push_stream(&up, s->buf, s->len, doorbell, ring_wait, NULL);
	umgpu_stream_free(s);
}
/* 1 once the host consumed everything in slot's ring, 0 after limit_ms */
static int udrained(uint32_t slot, long limit_ms)
{
	struct umgpu_ring_prod up;
	umgpu_ring_prod_init(&up, (uint8_t *)slot_st(slot) + hdr->slot_cmd_offset);
	uint64_t t0 = now_ms();
	while (__atomic_load_n(&up.hdr->tail, __ATOMIC_ACQUIRE) != __atomic_load_n(&up.hdr->head, __ATOMIC_ACQUIRE)) {
		if ((long)(now_ms() - t0) > limit_ms)
			return 0;
		usleep(100);
	}
	return 1;
}
static void r_sem(struct umgpu_stream *s, uint32_t id, uint32_t fence)
{
	struct umgpu_semaphore_create *r = UMGPU_REC(s, struct umgpu_semaphore_create, UMGPU_OP_SEMAPHORE_CREATE);
	r->id = id; r->fence_index = fence; r->initial_value = 0;
}
static void r_signal(struct umgpu_stream *s, uint32_t id, uint64_t v)
{
	struct umgpu_semaphore_signal *r = UMGPU_REC(s, struct umgpu_semaphore_signal, UMGPU_OP_SEMAPHORE_SIGNAL);
	r->sem = id; r->value = v;
}
/* one batch: optional command buffer, optional wait, optional signal (0 = none) */
static void r_submit(struct umgpu_stream *s, uint32_t cb, uint32_t wsem, uint64_t wv, uint32_t ssem, uint64_t sv)
{
	const struct umgpu_sem_op w = { wsem, 0, wv }, g = { ssem, 0, sv };
	umgpu_enc_submit(s, cb ? &cb : NULL, cb != 0, wsem ? &w : NULL, wsem != 0, ssem ? &g : NULL, ssem != 0);
}
static void r_buffer(struct umgpu_stream *s, uint32_t id, uint32_t mem)
{
	struct umgpu_buffer_create *r = UMGPU_REC(s, struct umgpu_buffer_create, UMGPU_OP_BUFFER_CREATE);
	r->id = id; r->mem = mem; r->offset = 0; r->size = LEN; r->usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
}
static void r_cb_create(struct umgpu_stream *s, uint32_t id)
{
	UMGPU_REC(s, struct umgpu_command_buffer_create, UMGPU_OP_COMMAND_BUFFER_CREATE)->id = id;
}
static void r_cb_begin(struct umgpu_stream *s, uint32_t id)
{
	UMGPU_REC(s, struct umgpu_cb_begin, UMGPU_OP_CB_BEGIN)->cb = id;
}
/* command buffer id (created here) that fills buffer buf with data */
static void r_cb_fill(struct umgpu_stream *s, uint32_t id, uint32_t buf, uint32_t data)
{
	r_cb_create(s, id);
	r_cb_begin(s, id);
	struct umgpu_cmd_fill_buffer *f = UMGPU_REC(s, struct umgpu_cmd_fill_buffer, UMGPU_OP_CMD_FILL_BUFFER);
	f->buffer = buf; f->data = data; f->offset = 0; f->size = LEN;
	UMGPU_REC(s, struct umgpu_cb_end, UMGPU_OP_CB_END)->cb = id;
}
/* command buffer id (created here) that fills buffers a and b */
static void r_cb_fill2(struct umgpu_stream *s, uint32_t id, uint32_t a, uint32_t b, uint32_t data)
{
	r_cb_create(s, id);
	r_cb_begin(s, id);
	for (int i = 0; i < 2; i++) {
		struct umgpu_cmd_fill_buffer *f = UMGPU_REC(s, struct umgpu_cmd_fill_buffer, UMGPU_OP_CMD_FILL_BUFFER);
		f->buffer = i ? b : a; f->data = data; f->offset = 0; f->size = LEN;
	}
	UMGPU_REC(s, struct umgpu_cb_end, UMGPU_OP_CB_END)->cb = id;
}
/* host-only device memory (no copy-out on invalidate) */
static void r_mem_alloc(struct umgpu_stream *s, uint32_t id)
{
	struct umgpu_memory_alloc *r = UMGPU_REC(s, struct umgpu_memory_alloc, UMGPU_OP_MEMORY_ALLOC);
	r->id = id; r->size = LEN;
}
static void r_destroy(struct umgpu_stream *s, uint32_t id) { UMGPU_REC(s, struct umgpu_destroy, UMGPU_OP_DESTROY)->id = id; }
static void r_inval(struct umgpu_stream *s, uint32_t mem)
{
	struct umgpu_memory_range *r = UMGPU_REC(s, struct umgpu_memory_range, UMGPU_OP_MEMORY_INVALIDATE);
	r->mem = mem; r->offset = 0; r->size = LEN;
}
static void r_image(struct umgpu_stream *s, uint32_t id, uint32_t w, uint32_t h)
{
	struct umgpu_image_create *ic = UMGPU_REC(s, struct umgpu_image_create, UMGPU_OP_IMAGE_CREATE);
	ic->id = id; ic->type = VK_IMAGE_TYPE_2D; ic->format = VK_FORMAT_B8G8R8A8_UNORM; ic->width = w; ic->height = h;
	ic->depth = 1; ic->mip_levels = 1; ic->array_layers = 1; ic->samples = 1;
	ic->usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
}
static void r_present(struct umgpu_stream *s, uint32_t img, uint32_t wsem, uint64_t wv, uint32_t ssem, uint64_t sv)
{
	struct umgpu_present *p = UMGPU_REC(s, struct umgpu_present, UMGPU_OP_PRESENT);
	p->image = img;
	p->wait = (struct umgpu_sem_op){ wsem, 0, wv };
	p->signal = (struct umgpu_sem_op){ ssem, 0, sv };
}
/* send one record built by a helper above */
#define USEND(slot, ...) do { struct umgpu_stream s_ = { 0 }; __VA_ARGS__; upub((slot), &s_); } while (0)

/* ms until the fence page shows timeline[fence] >= v, or -1 after limit_ms */
static long fwait(uint32_t slot, uint32_t fence, uint64_t v, long limit_ms)
{
	uint64_t t0 = now_ms();
	while (__atomic_load_n(&slot_st(slot)->timeline[fence], __ATOMIC_ACQUIRE) < v) {
		if ((long)(now_ms() - t0) > limit_ms)
			return -1;
		usleep(100);
	}
	return (long)(now_ms() - t0);
}
static uint64_t tl(uint32_t slot, uint32_t fence) { return __atomic_load_n(&slot_st(slot)->timeline[fence], __ATOMIC_ACQUIRE); }
static int serr(uint32_t slot) { return __atomic_load_n(&slot_st(slot)->error, __ATOMIC_ACQUIRE); }

/* backend counters, under the lock */
struct snap { uint64_t held_total, held_dropped, slots_failed, leaked, staging, timeouts; int stalled;
              uint32_t nheld, ndefer; int ring_stalled, failed; };
static struct snap snap(uint32_t slot)
{
	struct snap n;
	pthread_mutex_lock(&gpu->lock);
	struct slot *s = &gpu->slots[slot];
	n = (struct snap){ gpu->held_total, gpu->held_dropped, gpu->slots_failed, gpu->leaked_objs, gpu->staging_bytes,
	                   atomic_load(&gpu->wait_timeouts), atomic_load(&gpu->stalled), s->nheld, s->ndefer,
	                   s->ring_stalled, s->failed };
	pthread_mutex_unlock(&gpu->lock);
	return n;
}
/* ms until slot has n held batches, or -1 */
static long held_wait(uint32_t slot, uint32_t n, long limit_ms)
{
	uint64_t t0 = now_ms();
	while (snap(slot).nheld < n) {
		if ((long)(now_ms() - t0) > limit_ms)
			return -1;
		usleep(200);
	}
	return (long)(now_ms() - t0);
}
static void show(const char *what, long ms)
{
	if (ms >= 0)
		printf("  %-60s %ld ms\n", what, ms);
	else
		printf("  %-60s NOT within %d ms (stuck)\n", what, LIMIT_MS);
}
static long status_kb(const char *key)
{
	char line[256];
	long v = -1;
	size_t kl = strlen(key);
	FILE *f = fopen("/proc/self/status", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, key, kl) && line[kl] == ':')
			v = strtol(line + kl + 1, NULL, 10);
	fclose(f);
	return v;
}
static int reset_peak(void)
{
	int f = open("/proc/self/clear_refs", O_WRONLY);
	if (f < 0)
		return -1;
	int ok = write(f, "5", 1) == 1;
	close(f);
	return ok ? 0 : -1;
}
static void open_slot(uint32_t slot)
{
	int st = ksync(kopen(slot));
	CHECK(st == 0, "open slot %u: %d", slot, st);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(150);
	setenv("UMGPU_FORCE_SHADOW", "1", 1);
	int fd = memfd_create("xnu-um-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.present = present_sink;
	gc.nslots = 16;
	gc.cmd_ring_size = 4096;
	gc.resp_ring_size = 4096;
	struct umdev_env ge;
	memset(&ge, 0, sizeof(ge));
	ge.shm = ram; ge.shm_size = umgpu_shm_size(&gc); ge.shm_pa = PHYS_BASE; ge.pa_to_hva = pa_to_hva;
	ge.ram_fd = fd; ge.ram_phys_base = PHYS_BASE; ge.ram_size = RAM_SIZE; ge.raise_irq = raise_irq; ge.gpu_fd = -1;
	const char *why = "";
	if (umgpu_create(&ge, &gc, &gpu, &why)) {
		printf("SKIP: umgpu_create failed: %s\n", why);
		return 77;
	}
	hdr = (struct umgpu_shm_header *)ram;
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	ksent = hdr->kring_done;

	open_slot(1);
	open_slot(2);
	/* client 1: sem 1 (fence 0) is waited on, sem 2 (fence 1) is signalled by its batch. client 2: sem 1 (fence 0) */
	USEND(1, r_sem(&s_, 1, 0); r_sem(&s_, 2, 1));
	USEND(2, r_sem(&s_, 1, 0); r_submit(&s_, 0, 0, 0, 1, 1));
	long ms = fwait(2, 0, 1, LIMIT_MS);
	CHECK(ms >= 0, "baseline: client 2 submit completes");
	show("baseline: client 2 submit", ms);
	uint64_t c2 = 1;   /* client 2's sem 1 value so far */

	/* ---- alive */
	printf("case alive (client 1 waits on sem 1 >= 1, stays open):\n");
	struct snap a0 = snap(1);
	USEND(1, r_submit(&s_, 0, 1, 1, 2, 1));
	CHECK(held_wait(1, 1, LIMIT_MS) >= 0, "alive: client 1 batch held");
	USEND(2, r_submit(&s_, 0, 0, 0, 1, ++c2));
	ms = fwait(2, 0, c2, LIMIT_MS);
	show("client 2 submit (signal only)", ms);
	CHECK(ms >= 0, "alive: client 2 submit completes while client 1's batch waits");
	long ki = kwait(kimport(2, 1), LIMIT_MS);
	show("client 2 kernel import", ki);
	CHECK(ki >= 0 && kstatus() == 0, "alive: client 2 import answered 0");
	int st = ksync(krelease(2, 1));
	printf("  client 2 kernel release (waits for GPU work): %d\n", st);
	CHECK(st == 0, "alive: client 2 release answered 0 (%d)", st);
	CHECK(tl(1, 1) == 0, "alive: client 1 batch not run before its wait is met");
	USEND(1, r_signal(&s_, 1, 1));   /* client 1 signals from the CPU after its submit (legal: wait before signal) */
	long b1 = fwait(1, 1, 1, LIMIT_MS);
	show("client 1 batch after its own signal", b1);
	CHECK(b1 >= 0 && serr(1) == 0, "alive: client 1 batch runs once its wait is met, no error (%d)", serr(1));
	CHECK(snap(1).held_total == a0.held_total + 1, "alive: one batch was held");

	/* ---- close */
	printf("case close (client 1 waits on sem 1 >= 2, then is closed):\n");
	struct snap c0 = snap(1);
	USEND(1, r_submit(&s_, 0, 1, 2, 2, 2));
	CHECK(held_wait(1, 1, LIMIT_MS) >= 0, "close: client 1 batch held");
	uint32_t cl = kclose(1);
	USEND(2, r_submit(&s_, 0, 0, 0, 1, ++c2));
	ms = fwait(2, 0, c2, LIMIT_MS);
	show("client 2 submit (signal only)", ms);
	CHECK(ms >= 0, "close: client 2 submit completes");
	long kc = kwait(cl, LIMIT_MS);
	show("client 1 close answered", kc);
	CHECK(kc >= 0 && kstatus() == 0, "close: client 1 close answered 0 (%d)", kstatus());
	CHECK(snap(1).held_dropped == c0.held_dropped + 1, "close: its held batch was dropped");

	/* ---- destroy: buffer 10 on import 2 (fill 0xab by cb 11), sem 12 fence 2 */
	printf("case destroy (held batch's buffer and command buffer destroyed, then the signal):\n");
	open_slot(3);
	CHECK(ksync(kimport(3, 2)) == 0, "destroy: import");
	struct snap d0 = snap(3);
	USEND(3, r_sem(&s_, 12, 2); r_buffer(&s_, 10, kid(2)); r_cb_fill(&s_, 11, 10, 0xabababab);
	         r_submit(&s_, 11, 12, 1, 12, 2); r_destroy(&s_, 10); r_destroy(&s_, 11));
	CHECK(udrained(3, LIMIT_MS) && snap(3).nheld == 1 && snap(3).ndefer == 2, "destroy: batch held, 2 destroys queued "
	      "behind it (%u, %u)", snap(3).nheld, snap(3).ndefer);
	USEND(3, r_signal(&s_, 12, 1));
	ms = fwait(3, 2, 2, LIMIT_MS);
	show("held batch after the signal", ms);
	USEND(3, r_inval(&s_, kid(2)));
	CHECK(udrained(3, LIMIT_MS), "destroy: invalidate done");
	CHECK(ms >= 0 && serr(3) == 0 && gpage(2)[0] == 0xab && gpage(2)[LEN - 1] == 0xab,
	      "destroy: batch ran with its destroyed buffer, no error (err %d, byte %#x)", serr(3), gpage(2)[0]);
	struct snap d1 = snap(3);
	CHECK(d1.nheld == 0 && d1.ndefer == 0 && d1.leaked == d0.leaked, "destroy: FIFO empty, nothing kept");
	CHECK(ksync(krelease(3, 2)) == 0 && ksync(kclose(3)) == 0, "destroy: release and close 0");

	/* ---- unrel: held cb 23 fills buffer 24 on import 3; buffer 20 on import 4 is destroyed, import 4 released */
	printf("case unrel (destroy a buffer, release its import while an unrelated batch is held, then the signal):\n");
	open_slot(4);
	CHECK(ksync(kimport(4, 3)) == 0 && ksync(kimport(4, 4)) == 0, "unrel: imports");
	struct snap u0 = snap(4);
	USEND(4, r_sem(&s_, 22, 3); r_buffer(&s_, 20, kid(4)); r_buffer(&s_, 24, kid(3)); r_cb_fill(&s_, 23, 24, 0x5c5c5c5c);
	         r_submit(&s_, 23, 22, 1, 22, 2); r_destroy(&s_, 20));
	CHECK(udrained(4, LIMIT_MS) && snap(4).nheld == 1 && snap(4).ndefer == 1, "unrel: batch held, destroy queued");
	st = ksync(krelease(4, 4));
	printf("  release of the unrelated import: %d\n", st);
	struct snap u1 = snap(4);
	CHECK(st == 0 && serr(4) == 0 && u1.nheld == 1 && u1.ndefer == 0 && u1.held_dropped == u0.held_dropped &&
	      u1.leaked == u0.leaked, "unrel: release 0, held batch kept, the buffer's destroy ran (err %d, held %u, "
	      "defer %u)", serr(4), u1.nheld, u1.ndefer);
	USEND(4, r_signal(&s_, 22, 1); r_inval(&s_, kid(3)));
	ms = fwait(4, 3, 2, LIMIT_MS);
	show("held batch after the signal", ms);
	CHECK(udrained(4, LIMIT_MS), "unrel: invalidate done");
	CHECK(ms >= 0 && serr(4) == 0 && gpage(3)[0] == 0x5c, "unrel: held batch completes, no error (err %d, byte %#x)",
	      serr(4), gpage(3)[0]);
	CHECK(ksync(krelease(4, 3)) == 0 && ksync(kclose(4)) == 0, "unrel: release and close 0");

	/* ---- used: held cb 31 fills buffer 30 on import 5; import 5 released */
	printf("case used (release an import a held batch uses):\n");
	open_slot(5);
	CHECK(ksync(kimport(5, 5)) == 0, "used: import");
	memset(gpage(5), 0, LEN);
	struct snap e0 = snap(5);
	USEND(5, r_sem(&s_, 32, 4); r_sem(&s_, 33, 5); r_buffer(&s_, 30, kid(5)); r_cb_fill(&s_, 31, 30, 0xcdcdcdcd);
	         r_submit(&s_, 31, 32, 1, 33, 1));
	CHECK(udrained(5, LIMIT_MS) && snap(5).nheld == 1, "used: batch held");
	st = ksync(krelease(5, 5));
	printf("  release: %d, slot error %d (op %#x)\n", st, serr(5), slot_st(5)->error_op);
	CHECK(st == 0 && serr(5) == -DE_IO && slot_st(5)->error_op == UMGPU_OP_SUBMIT && snap(5).nheld == 0 &&
	      snap(5).held_dropped == e0.held_dropped + 1, "used: release 0, held work dropped, client told");
	USEND(5, r_signal(&s_, 32, 1));
	CHECK(udrained(5, LIMIT_MS), "used: signal read");
	usleep(50000);
	CHECK(tl(5, 5) == 0 && gpage(5)[0] == 0, "used: the dropped batch never ran (sem %llu, byte %#x)",
	      (unsigned long long)tl(5, 5), gpage(5)[0]);
	CHECK(ksync(kclose(5)) == 0, "used: close 0");

	/* ---- busy */
	printf("case busy (CB_BEGIN of a held command buffer):\n");
	open_slot(6);
	USEND(6, r_sem(&s_, 41, 0); r_cb_create(&s_, 40); r_cb_begin(&s_, 40);
	         UMGPU_REC(&s_, struct umgpu_cb_end, UMGPU_OP_CB_END)->cb = 40; r_submit(&s_, 40, 41, 1, 0, 0));
	CHECK(udrained(6, LIMIT_MS) && snap(6).nheld == 1 && serr(6) == 0, "busy: batch held");
	USEND(6, r_cb_begin(&s_, 40));
	CHECK(udrained(6, LIMIT_MS) && serr(6) == -DE_BUSY, "busy: CB_BEGIN refused with -EBUSY (%d)", serr(6));
	CHECK(ksync(kclose(6)) == 0, "busy: close 0");

	/* ---- inval: image 50, sem 51 fence 1 (present signals 1, batch waits for it and signals 2), cb 53 fills
	   buffer 52 on import 6 */
	printf("case inval (present -> held batch waiting on it -> MEMORY_INVALIDATE, one stream):\n");
	open_slot(7);
	CHECK(ksync(kimport(7, 6)) == 0, "inval: import");
	memset(gpage(6), 0, LEN);
	USEND(7, r_image(&s_, 50, 64, 64); r_sem(&s_, 51, 1); r_buffer(&s_, 52, kid(6)); r_cb_fill(&s_, 53, 52, 0x77777777));
	CHECK(udrained(7, LIMIT_MS) && serr(7) == 0, "inval: setup");
	struct snap i0 = snap(7);
	int p0 = __atomic_load_n(&presents, __ATOMIC_RELAXED);
	uint64_t t0 = now_ms();
	USEND(7, r_present(&s_, 50, 0, 0, 51, 1); r_submit(&s_, 53, 51, 1, 51, 2); r_inval(&s_, kid(6)));
	int dr = udrained(7, LIMIT_MS);
	show("stream consumed (the invalidate waited for the held batch)", dr ? (long)(now_ms() - t0) : -1);
	/* the fence page follows the semaphore once the completer mirrors it: wait for it, don't read it once */
	CHECK(dr && fwait(7, 1, 2, LIMIT_MS) >= 0 && serr(7) == 0 && gpage(6)[0] == 0x77 && gpage(6)[LEN - 1] == 0x77,
	      "inval: copy-out has the held batch's data (sem %llu, err %d, byte %#x)", (unsigned long long)tl(7, 1),
	      serr(7), gpage(6)[0]);
	CHECK(snap(7).held_total == i0.held_total + 1 && __atomic_load_n(&presents, __ATOMIC_RELAXED) == p0 + 1,
	      "inval: the batch was held, one present");
	CHECK(ksync(krelease(7, 6)) == 0 && ksync(kclose(7)) == 0, "inval: release and close 0");

	/* ---- full */
	printf("case full (1024 held batches):\n");
	open_slot(8);
	USEND(8, r_sem(&s_, 60, 0); r_sem(&s_, 61, 1));
	CHECK(udrained(8, LIMIT_MS) && serr(8) == 0, "full: setup");
	/* (a) a present of the slot that will signal sem 60 is pending (a fake entry the completer never reaches) */
	struct deferred *fake = calloc(1, sizeof(*fake));
	pthread_mutex_lock(&gpu->lock);
	struct obj *o60 = objtab_get(&gpu->slots[8].tab, 60);
	fake->kind = DF_PRESENT; fake->at = UINT64_MAX; fake->slot = 8; fake->signal_sem = o60 ? o60->u.sem.vk : VK_NULL_HANDLE;
	fake->signal_value = 1;
	defer(gpu, fake);
	pthread_mutex_unlock(&gpu->lock);
	CHECK(o60 != NULL, "full: sem 60");
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < UMGPU_HELD_MAX + 2; i++)
			r_submit(&s, 0, 60, 1, 61, i + 1);
		upub(8, &s);
	}
	CHECK(held_wait(8, UMGPU_HELD_MAX, LIMIT_MS) >= 0, "full: %u held", UMGPU_HELD_MAX);
	usleep(50000);
	struct snap f0 = snap(8);
	printf("  with a present pending: held %u, ring stopped %d, error %d\n", f0.nheld, f0.ring_stalled, serr(8));
	CHECK(f0.nheld == UMGPU_HELD_MAX && f0.ring_stalled && serr(8) == 0 && !udrained(8, 10),
	      "full: ring stopped at the next submit, no error");
	USEND(2, r_submit(&s_, 0, 0, 0, 1, ++c2));
	CHECK(fwait(2, 0, c2, LIMIT_MS) >= 0, "full: client 2 goes on meanwhile");
	/* the present signals (as the completer does) and kicks: everything goes */
	pthread_mutex_lock(&gpu->lock);
	for (struct deferred **pp = &gpu->deferred; *pp; pp = &(*pp)->next)
		if (*pp == fake) {
			*pp = fake->next;
			if (!*pp)
				gpu->deferred_tail = pp;
			break;
		}
	VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = fake->signal_sem,
	                             .value = 1 };
	VkResult sr = fake->signal_sem ? gpu->vk.vkSignalSemaphore(gpu->dev, &si) : VK_ERROR_UNKNOWN;
	held_kick(gpu);
	pthread_mutex_unlock(&gpu->lock);
	free(fake);
	ms = fwait(8, 1, UMGPU_HELD_MAX + 2, LIMIT_MS);
	show("all 1026 batches after the present's signal", ms);
	CHECK(sr == VK_SUCCESS && ms >= 0 && udrained(8, LIMIT_MS) && serr(8) == 0 && snap(8).nheld == 0,
	      "full: resumed when the present signalled, no error (err %d)", serr(8));
	/* (c) exactly at the cap, a SEMAPHORE_SIGNAL is read and releases them */
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < UMGPU_HELD_MAX; i++)
			r_submit(&s, 0, 60, 2, 61, UMGPU_HELD_MAX + 3 + i);
		r_signal(&s, 60, 2);
		upub(8, &s);
	}
	ms = fwait(8, 1, 2 * UMGPU_HELD_MAX + 2, LIMIT_MS);
	show("at the cap, then SEMAPHORE_SIGNAL", ms);
	CHECK(ms >= 0 && udrained(8, LIMIT_MS) && serr(8) == 0, "full: a signal at the cap passes (err %d)", serr(8));
	/* (b) nothing can release them: the slot fails, alone */
	struct snap g0 = snap(8);
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < UMGPU_HELD_MAX + 2; i++)
			r_submit(&s, 0, 60, 3, 61, 2 * UMGPU_HELD_MAX + 3 + i);
		upub(8, &s);
	}
	dr = udrained(8, LIMIT_MS);
	struct snap g1 = snap(8);
	printf("  nothing pending: error %d, failed %d, dropped %llu\n", serr(8), g1.failed,
	       (unsigned long long)(g1.held_dropped - g0.held_dropped));
	CHECK(dr && serr(8) == -DE_NOMEM && g1.failed && g1.nheld == 0 && g1.held_dropped == g0.held_dropped + UMGPU_HELD_MAX &&
	      g1.slots_failed == g0.slots_failed + 1, "full: only this slot failed (-ENOMEM), its held work dropped");
	USEND(2, r_submit(&s_, 0, 0, 0, 1, ++c2));
	CHECK(fwait(2, 0, c2, LIMIT_MS) >= 0, "full: client 2 goes on");
	CHECK(ksync(kclose(8)) == 0, "full: close 0");
	open_slot(8);
	USEND(8, r_sem(&s_, 62, 2); r_submit(&s_, 0, 0, 0, 62, 1));
	CHECK(fwait(8, 2, 1, LIMIT_MS) >= 0 && serr(8) == 0 && !snap(8).failed, "full: slot works again after reopen");
	CHECK(ksync(kclose(8)) == 0, "full: close 0");

	/* ---- stall */
	printf("case stall (no GPU progress):\n");
	CHECK(ksync(kimport(2, 10)) == 0 && ksync(kimport(2, 12)) == 0, "stall: imports");
	PFN_vkWaitSemaphores real = gpu->vk.vkWaitSemaphores;
	umgpu_idle(gpu, 2000000000ull);
	pthread_mutex_lock(&gpu->lock);
	__atomic_store_n(&gpu->vk.vkWaitSemaphores, stuck_wait, __ATOMIC_SEQ_CST);
	gpu->progress_submitted++;   /* work that never completes */
	pthread_cond_broadcast(&gpu->done_cv);
	pthread_mutex_unlock(&gpu->lock);
	struct snap s0 = snap(2);
	t0 = now_ms();
	st = ksync(krelease(2, 10));
	uint64_t r1 = now_ms() - t0;
	struct snap s1 = snap(2);
	printf("  first release: %d after %llu ms, stalled %d, long waits %d\n", st, (unsigned long long)r1, s1.stalled,
	       big_waits);
	CHECK(st == -DE_IO && s1.stalled && s1.timeouts == s0.timeouts + 1 && big_waits == 1 && s1.leaked == s0.leaked + 1,
	      "stall: first release -EIO after the limit, objects kept");
	t0 = now_ms();
	st = ksync(krelease(2, 12));
	uint64_t r2 = now_ms() - t0;
	printf("  second release: %d after %llu ms, long waits %d\n", st, (unsigned long long)r2, big_waits);
	CHECK(st == -DE_IO && big_waits == 1 && snap(2).timeouts == s0.timeouts + 2, "stall: second release fails at once");
	st = ksync(kimport(2, 11));
	int so = ksync(kopen(9));
	printf("  import while stalled: %d, VK open: %d\n", st, so);
	CHECK(st == -DE_IO && so == -DE_IO, "stall: import and VK open refused");
	CHECK(serr(2) == 0 && !snap(2).failed, "stall: a release timeout does not fail the slot");
	/* progress again: the stuck value is forgotten, a real batch moves the counter */
	pthread_mutex_lock(&gpu->lock);
	gpu->progress_submitted = gpu->progress_done;
	__atomic_store_n(&gpu->vk.vkWaitSemaphores, real, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&gpu->lock);
	USEND(2, r_submit(&s_, 0, 0, 0, 1, ++c2));
	ms = fwait(2, 0, c2, LIMIT_MS);
	t0 = now_ms();
	while (snap(2).stalled && now_ms() - t0 < LIMIT_MS)
		usleep(200);
	show("progress again: stall cleared", snap(2).stalled ? -1 : (long)(now_ms() - t0));
	CHECK(ms >= 0 && !snap(2).stalled, "stall: cleared when progress moved");
	CHECK(ksync(kopen(9)) == 0 && ksync(kimport(2, 11)) == 0 && ksync(krelease(2, 11)) == 0 && ksync(kclose(9)) == 0,
	      "stall: open, import, release work again");

	/* ---- race: the last batch completes as the long wait gives up (race_counter); the stall must not outlive it.
	   TEST_HANG_SKIP_RACE=1 skips it (a stall left set refuses every later VK open, which hides the later cases) */
	if (getenv("TEST_HANG_SKIP_RACE")) {
		printf("case race: skipped (TEST_HANG_SKIP_RACE)\n");
		goto after_race;
	}
	printf("case race (last batch completes as the wait gives up):\n");
	CHECK(ksync(kimport(2, 16)) == 0, "race: import");
	umgpu_idle(gpu, 2000000000ull);
	pthread_mutex_lock(&gpu->lock);
	real_counter = gpu->vk.vkGetSemaphoreCounterValue;
	race_want = gpu->progress_submitted + 1;
	__atomic_store_n(&gpu->vk.vkGetSemaphoreCounterValue, race_counter, __ATOMIC_SEQ_CST);
	__atomic_store_n(&gpu->vk.vkWaitSemaphores, race_wait, __ATOMIC_SEQ_CST);
	gpu->progress_submitted++;   /* the "last batch": only race_counter completes it */
	pthread_cond_broadcast(&gpu->done_cv);
	pthread_mutex_unlock(&gpu->lock);
	st = ksync(krelease(2, 16));
	t0 = now_ms();
	while (snap(2).stalled && now_ms() - t0 < 1000)
		usleep(500);
	int stuck = snap(2).stalled;
	printf("  release %d; completer took the value during the read: %d; stalled after 1 s: %d\n", st, race_taken, stuck);
	pthread_mutex_lock(&gpu->lock);
	__atomic_store_n(&gpu->vk.vkWaitSemaphores, real, __ATOMIC_SEQ_CST);
	__atomic_store_n(&gpu->vk.vkGetSemaphoreCounterValue, real_counter, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&gpu->lock);
	CHECK(!stuck, "race: the stall cleared once the completer took the value");
	CHECK(ksync(kopen(9)) == 0 && ksync(kimport(2, 11)) == 0 && ksync(krelease(2, 11)) == 0 && ksync(kclose(9)) == 0,
	      "race: open and import work");
after_race:

	/* ---- present: image 70 2048x1024 (8 MiB), sem 71 fence 0 (wait), sem 72 fence 1 (each present signals) */
	printf("case present (64 held presents of a 2048x1024 image):\n");
	open_slot(10);
	USEND(10, r_image(&s_, 70, 2048, 1024); r_sem(&s_, 71, 0); r_sem(&s_, 72, 1));
	CHECK(udrained(10, LIMIT_MS) && serr(10) == 0, "present: setup");
	umgpu_idle(gpu, 2000000000ull);
	long rss0 = status_kb("VmRSS");
	p0 = __atomic_load_n(&presents, __ATOMIC_RELAXED);
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < 64; i++)
			r_present(&s, 70, 71, 1, 72, i + 1);
		upub(10, &s);
	}
	CHECK(held_wait(10, 64, LIMIT_MS) >= 0, "present: 64 held");
	long rss1 = status_kb("VmRSS");
	struct snap q0 = snap(10);
	printf("  held: RSS %+ld KiB, staging %llu bytes\n", rss1 - rss0, (unsigned long long)q0.staging);
	CHECK(rss1 - rss0 < 2048 && q0.staging == 0, "present: holding 64 presents costs no staging memory");
	int rp = reset_peak();
	long base = status_kb("VmRSS");
	t0 = now_ms();
	USEND(10, r_signal(&s_, 71, 1));
	ms = fwait(10, 1, 64, 20000);
	uint64_t pms = now_ms() - t0;
	umgpu_idle(gpu, 2000000000ull);
	long peak = status_kb("VmHWM");
	struct snap q1 = snap(10);
	printf("  released: 64 presents in %llu ms, staging in flight at most %llu MiB (budget %llu MiB, all 64 at once "
	       "would be 512 MiB), peak RSS %+ld KiB over the start (peak reset %s), staging now %llu\n",
	       (unsigned long long)pms, (unsigned long long)(max_staging >> 20),
	       (unsigned long long)(UMGPU_STAGING_BUDGET >> 20), peak - base, rp ? "failed" : "ok",
	       (unsigned long long)q1.staging);
	CHECK(ms >= 0 && __atomic_load_n(&presents, __ATOMIC_RELAXED) == p0 + 64 && serr(10) == 0,
	      "present: all 64 shown, no error");
	CHECK(max_staging > 0 && max_staging <= UMGPU_STAGING_BUDGET && q1.staging == 0,
	      "present: staging in flight stays within the budget");
	CHECK(rp == 0 && peak - base < (long)((UMGPU_STAGING_BUDGET >> 10) + (64 << 10)), "present: peak RSS bounded");
	CHECK(ksync(kclose(10)) == 0, "present: close 0");

	/* ---- inval2: held cb 113 fills buffer 111 (shadow import 13) and buffer 112 (device memory 110); invalidates of
	   unrelated shadow import 14 and of the used device memory need no held work: in one stream with the signal */
	printf("case inval2 (invalidates that need no held work, then the signal, one stream):\n");
	open_slot(11);
	CHECK(ksync(kimport(11, 13)) == 0 && ksync(kimport(11, 14)) == 0, "inval2: imports");
	memset(gpage(13), 0, LEN);
	USEND(11, r_sem(&s_, 114, 0); r_mem_alloc(&s_, 110); r_buffer(&s_, 111, kid(13)); r_buffer(&s_, 112, 110);
	          r_cb_fill2(&s_, 113, 111, 112, 0x3a3a3a3a));
	CHECK(udrained(11, LIMIT_MS) && serr(11) == 0, "inval2: setup");
	struct snap n0 = snap(11);
	USEND(11, r_submit(&s_, 113, 114, 1, 114, 2); r_inval(&s_, kid(14)); r_inval(&s_, 110); r_signal(&s_, 114, 1));
	dr = udrained(11, LIMIT_MS);
	ms = fwait(11, 0, 2, LIMIT_MS);
	show("stream consumed, held batch after the signal", dr ? ms : -1);
	CHECK(dr && ms >= 0 && serr(11) == 0 && snap(11).held_total == n0.held_total + 1,
	      "inval2: the ring did not stop, the held batch ran, no error (err %d)", serr(11));
	USEND(11, r_inval(&s_, kid(13)));
	CHECK(udrained(11, LIMIT_MS) && gpage(13)[0] == 0x3a && serr(11) == 0, "inval2: fill landed (%#x)", gpage(13)[0]);
	CHECK(ksync(krelease(11, 13)) == 0 && ksync(krelease(11, 14)) == 0 && ksync(kclose(11)) == 0,
	      "inval2: releases and close 0");

	/* ---- budget: 1000 held presents of a 1024x1024 image (4 MiB, no signals), the signal, 200 more: the FIFO fills
	   while the staging budget holds back presents whose wait is met; the slot must wait, not fail */
	printf("case budget (1200 presents without signals, FIFO full behind the staging budget):\n");
	open_slot(12);
	USEND(12, r_image(&s_, 120, 1024, 1024); r_sem(&s_, 121, 0));
	CHECK(udrained(12, LIMIT_MS) && serr(12) == 0, "budget: setup");
	p0 = __atomic_load_n(&presents, __ATOMIC_RELAXED);
	t0 = now_ms();
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < 1000; i++)
			r_present(&s, 120, 121, 1, 0, 0);
		r_signal(&s, 121, 1);
		for (uint32_t i = 0; i < 200; i++)
			r_present(&s, 120, 121, 1, 0, 0);
		upub(12, &s);
	}
	while (__atomic_load_n(&presents, __ATOMIC_RELAXED) < p0 + 1200 && now_ms() - t0 < 30000 && !serr(12))
		usleep(1000);
	struct snap bq = snap(12);
	printf("  %d presents in %llu ms, error %d, failed %d\n", __atomic_load_n(&presents, __ATOMIC_RELAXED) - p0,
	       (unsigned long long)(now_ms() - t0), serr(12), bq.failed);
	CHECK(__atomic_load_n(&presents, __ATOMIC_RELAXED) == p0 + 1200 && serr(12) == 0 && !bq.failed &&
	      udrained(12, LIMIT_MS), "budget: all 1200 shown, the slot did not fail");
	CHECK(ksync(kclose(12)) == 0, "budget: close 0");

	/* ---- defer: 20000 buffers created and destroyed behind one held batch (more than UMGPU_HELD_BYTES would allow
	   if destroy entries counted bytes) */
	printf("case defer (20000 destroys behind a held batch):\n");
	open_slot(13);
	CHECK(ksync(kimport(13, 18)) == 0, "defer: import");
	USEND(13, r_sem(&s_, 131, 0); r_submit(&s_, 0, 131, 1, 131, 2));
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < 20000; i++) {
			r_buffer(&s, 1000 + i, kid(18));
			r_destroy(&s, 1000 + i);
		}
		upub(13, &s);
	}
	dr = udrained(13, 20000);
	struct snap e1 = snap(13);
	printf("  held %u, destroys queued %u, error %d\n", e1.nheld, e1.ndefer, serr(13));
	CHECK(dr && e1.nheld == 1 && e1.ndefer == 20000 && serr(13) == 0 && !e1.failed, "defer: all queued, no error");
	USEND(13, r_signal(&s_, 131, 1));
	ms = fwait(13, 0, 2, LIMIT_MS);
	CHECK(ms >= 0 && snap(13).ndefer == 0 && serr(13) == 0, "defer: batch ran, destroys went to the deferred list");
	CHECK(ksync(krelease(13, 18)) == 0 && ksync(kclose(13)) == 0, "defer: release and close 0");

	/* ---- streamfail: 1023 held batches, then an EXEC_STREAM with 2 more and a SEMAPHORE_CREATE: the second fills
	   the FIFO past the cap inside the stream, the slot fails, and the stream's rest must not run */
	printf("case streamfail (FIFO cap reached inside an EXEC_STREAM):\n");
	open_slot(14);
	CHECK(ksync(kimport(14, 19)) == 0, "streamfail: import");
	USEND(14, r_sem(&s_, 141, 0));
	{
		struct umgpu_stream s = { 0 };
		for (uint32_t i = 0; i < UMGPU_HELD_MAX - 1; i++)
			r_submit(&s, 0, 141, 1, 0, 0);
		upub(14, &s);
	}
	CHECK(held_wait(14, UMGPU_HELD_MAX - 1, LIMIT_MS) >= 0, "streamfail: %u held", UMGPU_HELD_MAX - 1);
	{
		struct umgpu_stream g = { 0 };
		r_submit(&g, 0, 141, 1, 0, 0);
		r_submit(&g, 0, 141, 1, 0, 0);
		r_sem(&g, 142, 1);
		memcpy(gpage(19), g.buf, g.len);
		struct umgpu_stream s = { 0 };
		struct umgpu_exec_stream *x = UMGPU_REC(&s, struct umgpu_exec_stream, UMGPU_OP_EXEC_STREAM);
		x->mem = kid(19); x->offset = 0; x->size = g.len;
		umgpu_stream_free(&g);
		upub(14, &s);
	}
	dr = udrained(14, LIMIT_MS);
	pthread_mutex_lock(&gpu->lock);
	int made = objtab_get(&gpu->slots[14].tab, 142) != NULL;
	pthread_mutex_unlock(&gpu->lock);
	printf("  error %d, failed %d, record after the failure ran: %d\n", serr(14), snap(14).failed, made);
	CHECK(dr && serr(14) == -DE_NOMEM && snap(14).failed && !made, "streamfail: slot failed, the stream stopped there");
	CHECK(ksync(kclose(14)) == 0, "streamfail: close 0");

	CHECK(ksync(kclose(2)) == 0, "close slot 2");

	/* ---- lost (last: the device stays lost): held batch using shadow import 15, an invalidate of it stops the ring;
	   then the completer finds the device lost. The slot must drain and hear DEVICE_LOST without another doorbell. */
	printf("case lost (stopped ring, then the device is lost):\n");
	open_slot(15);
	CHECK(ksync(kimport(15, 15)) == 0, "lost: import");
	USEND(15, r_sem(&s_, 151, 0); r_buffer(&s_, 150, kid(15)); r_cb_fill(&s_, 152, 150, 0x11111111);
	          r_submit(&s_, 152, 151, 1, 151, 2); r_inval(&s_, kid(15)));
	usleep(50000);
	struct snap l0 = snap(15);
	CHECK(l0.nheld == 1 && l0.ring_stalled && !udrained(15, 10), "lost: batch held, ring stopped at the invalidate");
	pthread_mutex_lock(&gpu->lock);
	__atomic_store_n(&gpu->vk.vkWaitSemaphores, lost_wait, __ATOMIC_SEQ_CST);
	gpu->progress_submitted++;   /* pending work: the completer polls and finds the device lost */
	pthread_cond_broadcast(&gpu->done_cv);
	pthread_mutex_unlock(&gpu->lock);
	dr = udrained(15, LIMIT_MS);
	struct snap l1 = snap(15);
	printf("  drained %d, error %d, held %u, dropped %llu\n", dr, serr(15), l1.nheld,
	       (unsigned long long)(l1.held_dropped - l0.held_dropped));
	CHECK(dr && serr(15) == -DE_IO && l1.nheld == 0 && hdr->device_lost == 1, "lost: drained, DEVICE_LOST reported");
	umgpu_destroy(gpu);
	printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
	return fails ? 1 : 0;
}
