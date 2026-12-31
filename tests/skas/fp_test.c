/*
 * FP-state regression test for the SKAS engine (x86_64). Runs fp_blob_x86_64.S, which keeps canaries in
 * zmm0-31 (xmm0-15, ymm/zmm upper halves, zmm16-31), the x87 stack, FCW and MXCSR, and verifies them after
 * every trap: zero-fill fault, protect ("COW-style") permission fault, kick/INTERRUPT, plain syscall.
 *
 *   fp_test [precise|heuristic] [keep|full|mixed|fault] [iterations] [nobg]
 *
 * keep : every uthread_run input has xsave_size = 0 ("keep the stub thread's FP state"), like the machine layer.
 * full : the image returned by uthread_run is sent straight back.
 * mixed: random choice per call.
 * fault: image sent back only on the run right after a FAULT (machine layer with um_fp_resend_mask = FAULT).
 * Besides the kick the blob asks for (T_KICK), a background thread kicks at random times (every 20-300 us,
 * alternating uthread_kick / um_skas_kick_cpu) so kicks also land while the fake kernel handles a trap and
 * are then consumed at the next uthread_run entry; "nobg" disables it.
 * The driver also checks the returned XSAVE image (xmm0-15 + ymm upper halves + MXCSR) against the canaries.
 * Exit 0 = no mismatch, 1 = failure, 77 = skipped (no AVX-512 on this host).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (256ull << 20)
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x100100000ull
#define HEAP_VA   0x300000000ull
#define HEAP_SIZE (128ull << 20)
#define STACK_LO  0x700000000000ull
#define STACK_SZ  0x10000ull
#define PG 4096ull

extern const unsigned char fpblob_start[], fpblob_end[];
__asm__(".section .rodata\n.globl fpblob_start\nfpblob_start:\n.incbin \"" FPBLOB_PATH "\"\n.globl fpblob_end\nfpblob_end:\n.previous\n");

static struct um_hostops ops;
static uint8_t *physmap;
static uint64_t next_pa = PHYS_BASE;
static um_as_t AS;
static um_uthread_t T;
static __thread uint32_t my_cpu = UINT32_MAX;
static uint32_t cpu_self(void) { return my_cpu; }
static uint64_t results[32];
static int failures;

#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static uint64_t alloc_pa(uint64_t size)
{
	uint64_t pa = next_pa;
	next_pa += size;
	if (next_pa > PHYS_BASE + PHYS_SIZE) { fprintf(stderr, "out of physmem\n"); exit(2); }
	memset(physmap + (pa - PHYS_BASE), 0, size);
	return pa;
}

/* kicker: one kick per T_KICK, after a random 0-200 us delay; alternates uthread_kick / um_skas_kick_cpu */
static sem_t arm;
static _Atomic int stop_kicker;
static _Atomic uint64_t kicks_sent;
static _Atomic uint64_t bg_kicks;
static void *bg_kicker(void *arg)
{
	(void)arg;
	unsigned seed = 999;
	while (!atomic_load(&stop_kicker)) {
		struct timespec ts = { 0, 20000 + (long)(rand_r(&seed) % 280) * 1000 };
		nanosleep(&ts, NULL);
		if (atomic_fetch_add(&bg_kicks, 1) & 1) um_skas_kick_cpu(0);
		else ops.uthread_kick(T);
	}
	return NULL;
}

static void *kicker(void *arg)
{
	(void)arg;
	unsigned seed = 12345;
	for (;;) {
		sem_wait(&arm);
		if (atomic_load(&stop_kicker)) return NULL;
		unsigned d = rand_r(&seed) % 200;
		if (d > 100) {
			struct timespec ts = { 0, (long)(d - 100) * 2000 };
			nanosleep(&ts, NULL);
		} else if (d > 20) {
			for (volatile unsigned i = 0; i < d * 100; i++) {}
		}
		uint64_t k = atomic_fetch_add(&kicks_sent, 1);
		if (k & 1) um_skas_kick_cpu(0);
		else ops.uthread_kick(T);
	}
}

/* canary values (must match fp_blob_x86_64.S) */
static uint64_t zq(int r, int q) { return 0xa5c30000f00d0000ull + ((uint64_t)r << 8) + (uint64_t)q + ((uint64_t)q << 40); }

static int image_ok(const struct um_uregs *u)
{
	if (u->xsave_size < 832) return 1;  /* no image returned: nothing to check */
	const uint8_t *x = u->xsave;
	uint32_t mxcsr; memcpy(&mxcsr, x + 24, 4);
	uint16_t fcw; memcpy(&fcw, x, 2);
	if (mxcsr != 0x9fc0 || fcw != 0x0c7f) return 0;
	uint64_t bv; memcpy(&bv, x + 512, 8);
	for (int r = 0; r < 16; r++) {
		uint64_t q[4];
		memcpy(q, x + 160 + 16 * r, 16);
		if (bv & 4) memcpy(q + 2, x + 576 + 16 * r, 16); else q[2] = q[3] = 0;
		for (int i = 0; i < 4; i++)
			if (q[i] != zq(r, i)) return 0;
	}
	return 1;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	int policy = 0;  /* 0 keep, 1 full, 2 mixed, 3 fault */
	int bg = 1;
	uint64_t iters = 8000;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "heuristic")) cfg.fault_mode = UM_SKAS_FAULT_HEURISTIC;
		else if (!strcmp(argv[i], "precise")) cfg.fault_mode = UM_SKAS_FAULT_PRECISE;
		else if (!strcmp(argv[i], "keep")) policy = 0;
		else if (!strcmp(argv[i], "full")) policy = 1;
		else if (!strcmp(argv[i], "mixed")) policy = 2;
		else if (!strcmp(argv[i], "fault")) policy = 3;
		else if (!strcmp(argv[i], "nobg")) bg = 0;
		else iters = strtoull(argv[i], NULL, 0);
	}
	const char *pn[] = { "keep", "full", "mixed", "fault" };
	printf("fp_test: fault=%s input-xsave=%s iterations=%lu background-kicks=%s\n", cfg.fault_mode ? "heuristic" : "precise",
	       pn[policy], (unsigned long)iters, bg ? "on" : "off");
	__builtin_cpu_init();
	if (!__builtin_cpu_supports("avx512f")) { printf("SKIP: host has no AVX-512\n"); return 77; }
	if (iters / 4 * PG > HEAP_SIZE) { fprintf(stderr, "too many iterations for the heap window\n"); return 2; }

	int fd = memfd_create("physmem", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, fd, &cfg) == 0, "um_skas_install");
	CHECK(ops.as_create(&AS) == 0, "as_create");
	size_t bl = (size_t)(fpblob_end - fpblob_start);
	uint64_t tl = (bl + PG - 1) & ~(PG - 1);
	uint64_t tpa = alloc_pa(tl);
	memcpy(physmap + (tpa - PHYS_BASE), fpblob_start, bl);
	int64_t r = ops.as_map(AS, TEXT_VA, tpa, tl, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(AS, DATA_VA, alloc_pa(2 * PG), 2 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(AS, STACK_LO, alloc_pa(STACK_SZ), STACK_SZ, UM_PROT_READ | UM_PROT_WRITE);
	CHECK(r == 0, "text (%zu bytes), data, stack mapped", bl);
	CHECK(ops.uthread_create(AS, &T) == 0, "uthread_create");

	sem_init(&arm, 0, 0);
	pthread_t kt, bt;
	pthread_create(&kt, NULL, kicker, NULL);
	if (bg) pthread_create(&bt, NULL, bg_kicker, NULL);

	my_cpu = 0;
	static struct um_uregs u;
	struct um_uevent ev;
	u.rip = TEXT_VA; u.rsp = STACK_LO + STACK_SZ - 64; u.rflags = 0x202;
	u.rdi = iters; u.r14 = DATA_VA; u.r13 = HEAP_VA;
	uint64_t nev[8] = { 0 }, bad_image = 0, images = 0, unexpected = 0;
	int steady = 0, done = 0, last_fault = 0;
	unsigned seed = 777;
	uint64_t t0 = 0;
	while (!done) {
		if (policy == 0 || (policy == 2 && (rand_r(&seed) & 1)) || (policy == 3 && !last_fault)) u.xsave_size = 0;
		last_fault = 0;
		if (ops.uthread_run(T, &u, &ev)) { printf("uthread_run failed\n"); failures++; break; }
		if (steady && u.xsave_size) { images++; if (!image_ok(&u)) bad_image++; }
		switch (ev.kind) {
		case UM_UEV_SYSCALL:
			u.rflags &= ~1ull;
			switch (u.rax) {
			case 0x2000500:
				if (u.rdi < 32) results[u.rdi] = u.rsi;
				u.rax = 0;
				break;
			case 0x2000502:
				u.rax = (uint64_t)ops.as_protect(AS, u.rdi, PG, (uint32_t)u.rsi);
				nev[1]++;
				break;
			case 0x200050a:
				sem_post(&arm);
				u.rax = 0;
				break;
			case 0x2000505:
				if (!steady) { steady = 1; t0 = clock(); }  /* canaries loaded before the first event */
				nev[3]++;
				u.rax = 0;
				break;
			case 0x2000001:
				done = 1;
				break;
			default:
				printf("unexpected syscall %#lx\n", (unsigned long)u.rax);
				unexpected++;
				u.rax = 78; u.rflags |= 1;
			}
			break;
		case UM_UEV_FAULT: {
			uint64_t a = ev.addr & ~(PG - 1);
			steady = 1;
			last_fault = 1;
			if (a >= HEAP_VA && a < HEAP_VA + HEAP_SIZE && ev.not_present) {
				r = ops.as_map(AS, a, alloc_pa(PG), PG, UM_PROT_READ | UM_PROT_WRITE);
				nev[0]++;
			} else if (a == DATA_VA + PG) {
				r = ops.as_protect(AS, a, PG, UM_PROT_READ | UM_PROT_WRITE);
				nev[4]++;
			} else {
				printf("unexpected fault at %#lx rip=%#lx\n", (unsigned long)ev.addr, (unsigned long)u.rip);
				unexpected++; done = 1;
			}
			if (r) { printf("map/protect failed %ld\n", (long)r); unexpected++; done = 1; }
			break;
		}
		case UM_UEV_INTERRUPT:
			u.r9 = 1;
			nev[2]++;
			break;
		default:
			printf("unexpected event kind %u signo %d at rip=%#lx\n", ev.kind, ev.host_signo, (unsigned long)u.rip);
			unexpected++; done = 1;
		}
	}
	double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
	atomic_store(&stop_kicker, 1);
	sem_post(&arm);
	pthread_join(kt, NULL);
	if (bg) pthread_join(bt, NULL);

	printf("events: zero-fill faults %lu, protect syscalls %lu + permission faults %lu, interrupts %lu, nop syscalls %lu; "
	       "kicks sent: requested %lu + background %lu; %.2f s host CPU in driver thread\n",
	       (unsigned long)nev[0], (unsigned long)nev[1], (unsigned long)nev[4], (unsigned long)nev[2],
	       (unsigned long)nev[3], (unsigned long)atomic_load(&kicks_sent), (unsigned long)atomic_load(&bg_kicks), secs);
	printf("in-guest mismatches by event: zero-fill %lu, protect %lu, kick %lu, syscall %lu\n", (unsigned long)results[10],
	       (unsigned long)results[11], (unsigned long)results[12], (unsigned long)results[13]);
	CHECK(unexpected == 0, "no unexpected events");
	CHECK(results[20] == iters, "blob completed %lu/%lu iterations", (unsigned long)results[20], (unsigned long)iters);
	CHECK(nev[0] == iters / 4 && nev[4] >= iters / 4 && nev[2] >= iters / 4 && nev[3] >= iters / 4,
	      "every event kind exercised >= %lu times", (unsigned long)(iters / 4));
	CHECK(results[1] == 0, "in-guest FP canary mismatches (zmm0-31, x87 st0-2, FCW, MXCSR): %lu", (unsigned long)results[1]);
	CHECK(bad_image == 0, "returned XSAVE images with wrong xmm/ymm/MXCSR/FCW: %lu of %lu", (unsigned long)bad_image,
	      (unsigned long)images);
	CHECK(ops.uthread_destroy(T) == 0 && ops.as_destroy(AS) == 0, "teardown");
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
