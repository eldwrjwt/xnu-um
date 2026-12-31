/*
 * Host-only test of the P-MTLT1 slow kernel record line (umgpu_core.c process_kring, measurement only).
 * An MTL-class slot with fake metal hooks: import 1 takes 1200 ms in the hook (as metald answering late), import 2
 * and the release answer at once. Expected on stderr: exactly one "umgpu: slow kernel record" line, for import 1
 * (op 0x12, slot 1, its bytes, rc 0, hook end >= 1200 ms after the bell), none for the fast records, and every record
 * answered with its usual status (the line changes nothing).
 * Usage: test_slowrec      (needs a Vulkan ICD, e.g. lavapipe; exit 77 = skipped)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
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
#define SLOW_MS 1200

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
static void doorbell(void *ctx) { (void)ctx; umgpu_notify(gpu, UMGPU_QUEUE_KERNEL); }
static void ring_wait(void *ctx) { (void)ctx; usleep(200); }

/* fake metal backend */
static int m_open(void *ctx, const struct umgpu_mtl_slot_info *si) { (void)ctx; (void)si; return 0; }
static int m_close(void *ctx, uint32_t slot) { (void)ctx; (void)slot; return 0; }   /* P-MTL-CTMO: 0 = closed */
static int m_import(void *ctx, uint32_t slot, const struct umgpu_k_memory_import *r)
{
	(void)ctx; (void)slot;
	if (r->id == UMGPU_KERNEL_ID_BASE + 1)
		usleep(SLOW_MS * 1000);
	return 0;
}
static int m_release(void *ctx, uint32_t slot, uint32_t id) { (void)ctx; (void)slot; (void)id; return 0; }
static void m_doorbell(void *ctx, uint32_t slot) { (void)ctx; (void)slot; }
static void m_gone(void *ctx) { (void)ctx; }
static const struct umgpu_mtl_ops mops = { .slot_open = m_open, .slot_close = m_close, .mem_import = m_import,
	.mem_release = m_release, .doorbell = m_doorbell, .device_gone = m_gone };

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static struct umgpu_ring_prod kprod;
static uint32_t ksent;
static int ksend(struct umgpu_stream s)
{
	__atomic_store_n(&hdr->kring_status, 0, __ATOMIC_RELEASE);
	umgpu_ring_push_stream(&kprod, s.buf, s.len, doorbell, ring_wait, NULL);
	umgpu_stream_free(&s);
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
static struct umgpu_stream rec_open(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_open *r = UMGPU_REC(&s, struct umgpu_k_slot_open, UMGPU_OP_K_SLOT_OPEN);
	r->slot = slot; r->pid = 4242; r->slot_class = UMGPU_SLOT_CLASS_MTL;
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

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(60);
	int fd = memfd_create("xnu-um-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.nslots = 4;
	gc.cmd_ring_size = 4096;
	gc.resp_ring_size = 4096;
	gc.mtl = &mops;
	struct umdev_env ge;
	memset(&ge, 0, sizeof(ge));
	ge.shm = ram; ge.shm_size = umgpu_shm_size(&gc); ge.shm_pa = PHYS_BASE; ge.pa_to_hva = pa_to_hva; ge.ram_fd = fd;
	ge.ram_phys_base = PHYS_BASE; ge.ram_size = RAM_SIZE; ge.raise_irq = raise_irq; ge.gpu_fd = -1;
	const char *why = "";
	if (umgpu_create(&ge, &gc, &gpu, &why)) {
		printf("SKIP: umgpu_create failed: %s\n", why);
		return 77;
	}
	hdr = (struct umgpu_shm_header *)ram;
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	ksent = hdr->kring_done;

	/* stderr into a memfd for the records, then back */
	int efd = memfd_create("slowrec-stderr", 0), saved = dup(2);
	if (efd < 0 || saved < 0 || dup2(efd, 2) < 0)
		return 2;
	uint64_t t0 = now_ms();
	int r_open = ksend(rec_open(1));
	int r_slow = ksend(rec_import(1, 1));
	uint64_t t_slow = now_ms() - t0;
	int r_fast = ksend(rec_import(1, 2));
	int r_rel = ksend(rec_release(1, 2));
	fflush(stderr);
	dup2(saved, 2);
	close(saved);

	char log[8192];
	ssize_t ln = pread(efd, log, sizeof(log) - 1, 0);
	log[ln > 0 ? ln : 0] = 0;
	printf("captured stderr:\n%s", log);

	CHECK(r_open == 0 && r_slow == 0 && r_fast == 0 && r_rel == 0, "answers unchanged: open %d import1 %d import2 %d "
	      "release %d", r_open, r_slow, r_fast, r_rel);
	CHECK(t_slow >= SLOW_MS, "slow import took %llu ms", (unsigned long long)t_slow);
	int nlines = 0;
	for (const char *p = log; (p = strstr(p, "umgpu: slow kernel record:")); p++)
		nlines++;
	CHECK(nlines == 1, "%d slow-record lines, want 1 (the slow import only)", nlines);
	const char *l = strstr(log, "umgpu: slow kernel record:");
	if (l) {
		char want[96];
		snprintf(want, sizeof(want), "op 0x12 slot 1 bytes %llu rc 0:", (unsigned long long)LEN);
		CHECK(strstr(l, want) != NULL, "line names the slow import (%s)", want);
		const char *hk = strstr(l, "hook +");
		double hs = -1, he = -1, ans = -1;
		CHECK(hk && sscanf(hk, "hook +%lf..+%lf", &hs, &he) == 2, "hook times present");
		const char *an = strstr(l, "answered +");
		CHECK(an && sscanf(an, "answered +%lf", &ans) == 1, "answer time present");
		CHECK(he - hs >= SLOW_MS - 1 && ans >= he && ans >= 1000.0 && hs >= 0,
		      "times: hook +%.1f..+%.1f answered +%.1f", hs, he, ans);
		CHECK(strstr(l, "op 0x13") == NULL, "fast release not reported");
	}
	umgpu_destroy(gpu);
	if (fails) {
		printf("test_slowrec: FAILED (%d failures)\n", fails);
		return 1;
	}
	printf("test_slowrec: PASSED (0 failures)\n");
	return 0;
}
