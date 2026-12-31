/*
 * Host-only test: a failed wait for GPU work in K_MEMORY_RELEASE and K_SLOT_CLOSE is answered -EIO (the kernel then
 * keeps or leaks the pages) and counted; the device is marked lost for good (a later successful wait still answers
 * -EIO), VK slot opens and imports are refused after the loss, out-of-memory waits are retried and then keep (leak)
 * the host objects, work that never completes on a lost device is marked failed once and the completer stops polling,
 * a closed slot leaves no deferred entry on its destroyed pool, an open client's commands are drained unexecuted after
 * the loss (no growth), umgpu_destroy frees nothing when the device does not go idle, and nothing hangs.
 * The failing Vulkan calls are test-only swaps of the loaded function pointers (this binary only; nothing in the
 * backend knows about them); the test resets the sticky lost state between cases through the backend internals.
 * Usage: test_lostwait      (needs a Vulkan ICD, e.g. lavapipe; exit 77 = skipped)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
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

/* the fake wait: always lost, lost once and then success (a lost device may report either), or out of memory */
enum { FAKE_LOST, FAKE_LOST_ONCE, FAKE_OOM, FAKE_TIMEOUT };
static int fake_mode, fake_once_used, fake_calls;
static VkResult VKAPI_CALL fake_wait(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
	(void)dev; (void)wi; (void)timeout;
	__atomic_fetch_add(&fake_calls, 1, __ATOMIC_RELAXED);
	switch (__atomic_load_n(&fake_mode, __ATOMIC_ACQUIRE)) {
	case FAKE_LOST_ONCE:
		return __atomic_exchange_n(&fake_once_used, 1, __ATOMIC_ACQ_REL) ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
	case FAKE_OOM:
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	case FAKE_TIMEOUT:   /* pending work that is not lost: the completer keeps polling */
		usleep(2000);
		return VK_TIMEOUT;
	default:
		return VK_ERROR_DEVICE_LOST;
	}
}
static void set_wait(PFN_vkWaitSemaphores f)
{
	umgpu_idle(gpu, 2000000000ull);   /* no record in flight while the pointer changes */
	__atomic_store_n(&gpu->vk.vkWaitSemaphores, f, __ATOMIC_SEQ_CST);
}
/* umgpu_destroy when the device does not go idle: these must not be called at all */
static int idle_calls, free_calls;
static VkResult VKAPI_CALL oom_idle(VkDevice dev) { (void)dev; idle_calls++; return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
static void VKAPI_CALL no_free_mem(VkDevice dev, VkDeviceMemory m, const VkAllocationCallbacks *a) { (void)dev; (void)m; (void)a; free_calls++; }
static void VKAPI_CALL no_free_pool(VkDevice dev, VkCommandPool p, const VkAllocationCallbacks *a) { (void)dev; (void)p; (void)a; free_calls++; }
static void VKAPI_CALL no_free_cbs(VkDevice dev, VkCommandPool p, uint32_t n, const VkCommandBuffer *c) { (void)dev; (void)p; (void)n; (void)c; free_calls++; }
static void VKAPI_CALL no_free_dev(VkDevice dev, const VkAllocationCallbacks *a) { (void)dev; (void)a; free_calls++; }

static int calls(void) { return __atomic_load_n(&fake_calls, __ATOMIC_RELAXED); }
static uint64_t failures(void) { return atomic_load(&gpu->wait_failures); }
static int lost(void)
{
	pthread_mutex_lock(&gpu->lock);
	int l = gpu->lost;
	pthread_mutex_unlock(&gpu->lock);
	return l;
}
static uint64_t leaked(void)
{
	pthread_mutex_lock(&gpu->lock);
	uint64_t n = gpu->leaked_objs;
	pthread_mutex_unlock(&gpu->lock);
	return n;
}
/* deferred entries now; with pool set, only DF_FREE_CB entries on that pool */
static int deferred(VkCommandPool pool)
{
	int n = 0;
	pthread_mutex_lock(&gpu->lock);
	for (struct deferred *df = gpu->deferred; df; df = df->next)
		if (!pool || (df->kind == DF_FREE_CB && df->pool == pool))
			n++;
	pthread_mutex_unlock(&gpu->lock);
	return n;
}
/* test only: forget the loss (and any fake pending progress) to test the next case on the same device */
static void reset_lost(int mode)
{
	pthread_mutex_lock(&gpu->lock);
	gpu->lost = 0;
	gpu->progress_submitted = gpu->progress_done;
	__atomic_store_n(&fake_mode, mode, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&gpu->lock);
	__atomic_store_n(&hdr->device_lost, 0, __ATOMIC_RELEASE);
}
/* test only: GPU work that never completes (progress_submitted ahead of the real semaphore) */
static void fake_pending(void)
{
	pthread_mutex_lock(&gpu->lock);
	gpu->progress_submitted++;
	pthread_cond_broadcast(&gpu->done_cv);
	pthread_mutex_unlock(&gpu->lock);
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* one kernel record, as drivers/UMGPU kernelSubmit does it: status cleared first, then wait for kring_done */
static struct umgpu_ring_prod kprod;
static uint32_t kdone;
static int ksend(struct umgpu_stream *s)
{
	__atomic_store_n(&hdr->kring_status, 0, __ATOMIC_RELEASE);
	queue = UMGPU_QUEUE_KERNEL;
	umgpu_ring_push_stream(&kprod, s->buf, s->len, doorbell, ring_wait, NULL);
	kdone++;
	uint64_t end = now_ms() + 5000;
	while ((int32_t)(__atomic_load_n(&hdr->kring_done, __ATOMIC_ACQUIRE) - kdone) < 0)
		if (now_ms() > end) {
			printf("FAIL: kernel record not answered in 5 s (hang)\n");
			fails++;
			return -1000;
		} else
			usleep(100);
	int st = __atomic_load_n(&hdr->kring_status, __ATOMIC_ACQUIRE);
	umgpu_stream_free(s);
	return st;
}
static int kopen(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_open *r = UMGPU_REC(&s, struct umgpu_k_slot_open, UMGPU_OP_K_SLOT_OPEN);
	r->slot = slot; r->pid = 4242; r->slot_class = UMGPU_SLOT_CLASS_VK;
	return ksend(&s);
}
static int kclose(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_close *r = UMGPU_REC(&s, struct umgpu_k_slot_close, UMGPU_OP_K_SLOT_CLOSE);
	r->slot = slot;
	return ksend(&s);
}
/* import n: 16 KiB of guest RAM at 32 MiB + n * 16 KiB, id UMGPU_KERNEL_ID_BASE + n */
#define LEN 16384ull
static uint32_t kid(uint32_t n) { return UMGPU_KERNEL_ID_BASE + n; }
static int kimport(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_import *r = (struct umgpu_k_memory_import *)
		umgpu_rec(&s, UMGPU_OP_K_MEMORY_IMPORT, sizeof(*r) + sizeof(struct umgpu_seg));
	r->slot = slot; r->id = kid(n); r->size = LEN; r->flags = UMGPU_MEMF_COHERENT; r->nsegs = 1;
	r->segs[0] = (struct umgpu_seg){ PHYS_BASE + (32ull << 20) + n * LEN, LEN };
	return ksend(&s);
}
static int krelease(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_release *r = UMGPU_REC(&s, struct umgpu_k_memory_release, UMGPU_OP_K_MEMORY_RELEASE);
	r->slot = slot; r->id = kid(n);
	return ksend(&s);
}
static struct umgpu_slot_status *slot_st(uint32_t slot)
{
	return (struct umgpu_slot_status *)((uint8_t *)hdr + hdr->slot_offset + (uint64_t)slot * hdr->slot_size);
}
static int slot_open_flag(uint32_t slot) { return (int)__atomic_load_n(&slot_st(slot)->open, __ATOMIC_ACQUIRE); }

/* user commands on a slot's ring; returns once the host consumed them all (cmd_done covers them) */
static void usend(uint32_t slot, struct umgpu_stream *s)
{
	struct umgpu_ring_prod up;
	umgpu_ring_prod_init(&up, (uint8_t *)slot_st(slot) + hdr->slot_cmd_offset);
	queue = UMGPU_QUEUE_SLOT(slot);
	umgpu_ring_push_stream(&up, s->buf, s->len, doorbell, ring_wait, NULL);
	uint64_t end = now_ms() + 10000;
	while (__atomic_load_n(&up.hdr->tail, __ATOMIC_ACQUIRE) != up.hdr->head && now_ms() < end)
		usleep(100);
	CHECK(up.hdr->tail == up.hdr->head, "slot %u ring drained", slot);
	umgpu_stream_free(s);
}
static void cb_create(struct umgpu_stream *s, uint32_t id)
{
	UMGPU_REC(s, struct umgpu_command_buffer_create, UMGPU_OP_COMMAND_BUFFER_CREATE)->id = id;
}
static void obj_destroy(struct umgpu_stream *s, uint32_t id) { UMGPU_REC(s, struct umgpu_destroy, UMGPU_OP_DESTROY)->id = id; }
/* MEMORY_INVALIDATE of a whole import (host -> guest pages) */
static void inval(uint32_t slot, uint32_t mem)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_memory_range *r = UMGPU_REC(&s, struct umgpu_memory_range, UMGPU_OP_MEMORY_INVALIDATE);
	r->mem = mem; r->offset = 0; r->size = LEN;
	usend(slot, &s);
}

static int presents;
static void present_sink(void *ctx, uint32_t display, uint32_t plane, const void *px, uint32_t w, uint32_t h,
                         uint32_t stride, uint32_t fmt)
{
	(void)ctx; (void)display; (void)plane; (void)px; (void)w; (void)h; (void)stride; (void)fmt;
	__atomic_fetch_add(&presents, 1, __ATOMIC_RELAXED);
}

static int fd;
static int dev_up(uint64_t off)
{
	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.present = present_sink;
	gc.nslots = 4;
	gc.cmd_ring_size = 4096;
	gc.resp_ring_size = 4096;
	struct umdev_env ge;
	memset(&ge, 0, sizeof(ge));
	ge.shm = ram + off; ge.shm_size = umgpu_shm_size(&gc); ge.shm_pa = PHYS_BASE + off; ge.pa_to_hva = pa_to_hva;
	ge.ram_fd = fd; ge.ram_phys_base = PHYS_BASE; ge.ram_size = RAM_SIZE; ge.raise_irq = raise_irq; ge.gpu_fd = -1;
	const char *why = "";
	if (umgpu_create(&ge, &gc, &gpu, &why)) {
		printf("SKIP: umgpu_create failed: %s\n", why);
		return -1;
	}
	hdr = (struct umgpu_shm_header *)(ram + off);
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	kdone = hdr->kring_done;
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(90);   /* a hang anywhere (umgpu_destroy included) kills the test instead of the CI job */
	fd = memfd_create("xnu-um-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	if (dev_up(0))
		return 77;
	int st;

	/* baseline: a real wait succeeds */
	CHECK(kopen(1) == 0, "open slot 1");
	CHECK(kimport(1, 1) == 0, "import 1");
	CHECK(krelease(1, 1) == 0, "release with a real wait");
	CHECK(failures() == 0 && hdr->device_lost == 0 && !lost(), "no failure counted yet");
	CHECK(kopen(2) == 0 && kimport(2, 4) == 0, "slot 2 open with import 4 before the loss");

	/* the device is lost once (later waits report success): release answers -EIO, the object is gone, counted */
	CHECK(kimport(1, 2) == 0, "import 2");
	__atomic_store_n(&fake_mode, FAKE_LOST_ONCE, __ATOMIC_RELEASE);
	set_wait(fake_wait);
	st = krelease(1, 2);
	CHECK(st == -5, "release with a lost-device wait answers -EIO (got %d)", st);
	CHECK(failures() == 1 && hdr->device_lost == 1 && lost(), "counted, marked lost (%llu)", (unsigned long long)failures());
	st = krelease(1, 2);
	CHECK(st == -2, "the host object went with the failed release (second release ENOENT, got %d)", st);

	/* A: sticky. The wait now reports success, but the close still answers -EIO */
	int c0 = calls();
	st = kclose(2);
	CHECK(st == -5 && calls() > c0, "close after the loss with a successful wait answers -EIO (got %d)", st);
	CHECK(slot_open_flag(2) == 0, "slot 2 closed on the host even so");
	CHECK(failures() == 2, "two answers counted (%llu)", (unsigned long long)failures());

	/* C: no new VK slots or imports after the loss */
	st = kimport(1, 3);
	CHECK(st == -5, "import after the loss refused (got %d)", st);
	st = kopen(2);
	CHECK(st == -5 && slot_open_flag(2) == 0, "VK slot open after the loss refused (got %d)", st);
	/* an open client's commands are drained unexecuted after the loss: 10000 create/destroy pairs add nothing */
	int d0 = deferred(VK_NULL_HANDLE);
	struct umgpu_stream us = { 0 };
	for (uint32_t i = 0; i < 10000; i++) {
		cb_create(&us, 100 + i);
		obj_destroy(&us, 100 + i);
	}
	usend(1, &us);
	int d1 = deferred(VK_NULL_HANDLE);
	struct umgpu_slot_status *s1 = slot_st(1);
	CHECK(d1 == d0 && gpu->slots[1].tab.n == 0, "no growth after the loss (deferred %d -> %d, objects %u)", d0, d1,
	      gpu->slots[1].tab.n);
	CHECK(s1->error == -5 && gpu->slots[1].lost_reported == 1, "DEVICE_LOST reported once to the open client (error %d)",
	      s1->error);
	st = kclose(1);
	CHECK(st == -5 && slot_open_flag(1) == 0, "close of slot 1 answers -EIO (got %d)", st);
	CHECK(kopen(1) == -5, "reopen of slot 1 refused");
	CHECK(kclose(3) == 0, "closing a slot that was never open needs no wait");
	CHECK(failures() == 3 && leaked() == 0, "three answers counted, nothing kept (%llu, %llu)",
	      (unsigned long long)failures(), (unsigned long long)leaked());

	/* completer: work that never completes on a lost device is marked failed once; the completer then stops
	   polling, and umgpu_idle answers -EIO instead of waiting */
	reset_lost(FAKE_LOST);
	int calls0 = calls();
	fake_pending();
	uint64_t t1 = now_ms();
	int irc = umgpu_idle(gpu, 2000000000ull);
	uint64_t idle_ms = now_ms() - t1;
	CHECK(irc == -EIO, "umgpu_idle on lost progress answers -EIO (got %d after %llu ms)", irc, (unsigned long long)idle_ms);
	int calls1 = calls();
	usleep(300000);
	int calls2 = calls();
	CHECK(lost() && hdr->device_lost == 1, "progress marked lost");
	CHECK(calls1 - calls0 >= 1 && calls2 == calls1, "completer stopped polling (waits: %d to lost, %d in the next 300 ms)",
	      calls1 - calls0, calls2 - calls1);
	printf("completer: progress lost after %d wait(s), idle answered in %llu ms, %d waits in the next 300 ms\n",
	       calls1 - calls0, (unsigned long long)idle_ms, calls2 - calls1);

	/* B: out of memory is retried (1 + 4 waits, >= 150 ms), then the device counts as lost but the host objects
	   are kept, not destroyed (the GPU may still use them) */
	reset_lost(FAKE_OOM);
	CHECK(kopen(1) == 0 && kimport(1, 5) == 0 && kimport(1, 6) == 0, "slot 1 open with imports 5 and 6");
	c0 = calls();
	uint64_t t2 = now_ms();
	st = krelease(1, 5);
	uint64_t oom_ms = now_ms() - t2;
	CHECK(st == -5 && calls() - c0 == 5 && oom_ms >= 150, "OOM release: -EIO after 5 waits in %llu ms (got %d, %d waits)",
	      (unsigned long long)oom_ms, st, calls() - c0);
	CHECK(lost() && leaked() == 1, "lost, released import kept (%llu kept)", (unsigned long long)leaked());
	st = kclose(1);
	CHECK(st == -5 && slot_open_flag(1) == 0 && leaked() == 2, "OOM close: -EIO, closed, import 6 kept (%d, %llu kept)",
	      st, (unsigned long long)leaked());
	printf("fake wait called %d times, %llu -EIO answers, %llu host objects kept, OOM release took %llu ms\n", calls(),
	       (unsigned long long)failures(), (unsigned long long)leaked(), (unsigned long long)oom_ms);

	/* a command buffer destroyed while work is pending leaves a DF_FREE_CB on the slot's pool; the loss stops the
	   completer, and the close must drop the entry before it destroys the pool */
	reset_lost(FAKE_TIMEOUT);
	CHECK(kopen(2) == 0 && kimport(2, 7) == 0, "slot 2 open with import 7");
	struct umgpu_stream cs = { 0 };
	cb_create(&cs, 50);
	usend(2, &cs);
	pthread_mutex_lock(&gpu->lock);
	VkCommandPool pool2 = gpu->slots[2].pool;
	pthread_mutex_unlock(&gpu->lock);
	fake_pending();   /* not lost yet: the completer keeps polling (timeouts) */
	struct umgpu_stream ds = { 0 };
	obj_destroy(&ds, 50);
	usend(2, &ds);
	CHECK(pool2 && deferred(pool2) == 1, "pool %p: %d DF_FREE_CB entries before the loss", (void *)pool2, deferred(pool2));
	__atomic_store_n(&fake_mode, FAKE_LOST, __ATOMIC_RELEASE);   /* now lost: the completer never reaches it */
	uint64_t tl = now_ms() + 2000;
	while (!lost() && now_ms() < tl)
		usleep(1000);
	CHECK(lost() && deferred(pool2) == 1, "lost with the entry still queued (%d)", deferred(pool2));
	st = kclose(2);
	CHECK(st == -5 && deferred(pool2) == 0, "close dropped the entries on its pool (%d left, close %d)", deferred(pool2), st);

	/* a slot left open on a lost device (the fake still in place): umgpu_destroy must return */
	reset_lost(FAKE_LOST);
	CHECK(kopen(3) == 0 && kimport(3, 8) == 0, "slot 3 open with import 8");
	uint64_t t0 = now_ms();
	umgpu_destroy(gpu);
	printf("umgpu_destroy with a lost device and an open slot: %llu ms\n", (unsigned long long)(now_ms() - t0));

	/* second device, imports as shadow copies (MEMORY_INVALIDATE copies the shadow out to the guest pages) */
	setenv("UMGPU_FORCE_SHADOW", "1", 1);
	if (dev_up(16ull << 20)) {
		printf("FAIL: second device\n");
		return 1;
	}
	CHECK(kopen(1) == 0 && kimport(1, 9) == 0, "device 2: slot 1 open with import 9");

	/* MEMORY_INVALIDATE: with a real wait the shadow is copied out; with a failed wait it is not (it may be half
	   written), the client gets the error and the device is marked lost */
	uint8_t *g9 = ram + (32ull << 20) + 9 * LEN;
	pthread_mutex_lock(&gpu->lock);
	struct obj *o9 = objtab_get(&gpu->slots[1].tab, kid(9));
	struct mem *m9 = o9 && o9->type == OT_MEM ? o9->u.mem : NULL;
	pthread_mutex_unlock(&gpu->lock);
	CHECK(m9 && m9->kind == MEM_GUEST_SHADOW && m9->shadow, "import 9 is a shadow copy");
	if (m9 && m9->shadow) {
		memset(m9->shadow, 0x55, LEN);
		inval(1, kid(9));
		CHECK(g9[0] == 0x55 && g9[LEN - 1] == 0x55 && slot_st(1)->error == 0, "real wait: shadow copied out (%#x)", g9[0]);
		memset(m9->shadow, 0x66, LEN);
		PFN_vkWaitSemaphores real = gpu->vk.vkWaitSemaphores;
		__atomic_store_n(&fake_mode, FAKE_LOST, __ATOMIC_RELEASE);
		set_wait(fake_wait);
		inval(1, kid(9));
		CHECK(g9[0] == 0x55 && g9[LEN - 1] == 0x55, "failed wait: no copy-out (guest byte %#x)", g9[0]);
		CHECK(slot_st(1)->error == -5 && lost() && hdr->device_lost == 1, "failed wait: error %d to the client, lost",
		      slot_st(1)->error);
		printf("MEMORY_INVALIDATE: copied out with a real wait, kept back with a failed one (guest %#x, error %d)\n",
		       g9[0], slot_st(1)->error);
		set_wait(real);
		reset_lost(FAKE_LOST);
	}

	/* present (signals sem 71 = 1), a batch that waits for 71 >= 1 (and signals 2), then MEMORY_INVALIDATE, in one
	   stream. The completer signals a present's semaphore under d->lock: an invalidate that waited for that batch
	   while holding the lock never finished (and every client stopped with it) */
	struct umgpu_stream p = { 0 };
	struct umgpu_image_create *ic = UMGPU_REC(&p, struct umgpu_image_create, UMGPU_OP_IMAGE_CREATE);
	ic->id = 70; ic->type = VK_IMAGE_TYPE_2D; ic->format = VK_FORMAT_B8G8R8A8_UNORM; ic->width = 16; ic->height = 16;
	ic->depth = 1; ic->mip_levels = 1; ic->array_layers = 1; ic->samples = 1;
	ic->usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	struct umgpu_semaphore_create *sc = UMGPU_REC(&p, struct umgpu_semaphore_create, UMGPU_OP_SEMAPHORE_CREATE);
	sc->id = 71; sc->fence_index = 7;
	usend(1, &p);
	struct umgpu_stream q = { 0 };
	struct umgpu_present *pr = UMGPU_REC(&q, struct umgpu_present, UMGPU_OP_PRESENT);
	pr->image = 70; pr->signal.sem = 71; pr->signal.value = 1;
	const struct umgpu_sem_op w71 = { 71, 0, 1 }, s71 = { 71, 0, 2 };
	umgpu_enc_submit(&q, NULL, 0, &w71, 1, &s71, 1);
	struct umgpu_memory_range *ir = UMGPU_REC(&q, struct umgpu_memory_range, UMGPU_OP_MEMORY_INVALIDATE);
	ir->mem = kid(9); ir->offset = 0; ir->size = LEN;
	t0 = now_ms();
	usend(1, &q);   /* CHECKs that the host consumed all three within 10 s */
	while (__atomic_load_n(&slot_st(1)->timeline[7], __ATOMIC_ACQUIRE) < 2 && now_ms() - t0 < 10000)
		usleep(100);
	uint64_t pms = now_ms() - t0;
	CHECK(slot_st(1)->timeline[7] == 2 && __atomic_load_n(&presents, __ATOMIC_RELAXED) == 1,
	      "present -> batch waiting on its semaphore -> invalidate: finished (sem %llu, presents %d)",
	      (unsigned long long)slot_st(1)->timeline[7], presents);
	printf("present -> batch waiting on its semaphore -> MEMORY_INVALIDATE: done in %llu ms (sem 71 = %llu)\n",
	       (unsigned long long)pms, (unsigned long long)slot_st(1)->timeline[7]);

	struct umgpu_stream c2 = { 0 };
	cb_create(&c2, 60);
	usend(1, &c2);
	umgpu_idle(gpu, 2000000000ull);
	gpu->vk.vkDeviceWaitIdle = oom_idle;
	gpu->vk.vkFreeMemory = no_free_mem;
	gpu->vk.vkDestroyCommandPool = no_free_pool;
	gpu->vk.vkFreeCommandBuffers = no_free_cbs;
	gpu->vk.vkDestroyDevice = no_free_dev;
	t0 = now_ms();
	umgpu_destroy(gpu);
	uint64_t dms = now_ms() - t0;
	CHECK(idle_calls == 5 && free_calls == 0, "destroy without idle: 5 idle waits, nothing freed (%d, %d)", idle_calls,
	      free_calls);
	printf("umgpu_destroy with a device that does not go idle: %llu ms, %d idle waits, %d frees\n",
	       (unsigned long long)dms, idle_calls, free_calls);
	printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
	return fails ? 1 : 0;
}
