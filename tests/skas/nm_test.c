/*
 * N:M ring mode test (x86_64; XNU_UM_SKAS_NM=1, also runs in plain ring mode for comparison). Many uthreads of one
 * task, each with its own FP/GPR canaries (nm_blob_x86_64.S), run by fewer vCPU threads in random order, the way XNU
 * schedules Darwin threads: a uthread runs on one vCPU at a time, any vCPU may run it next. In N:M mode most runs
 * then take over a stub thread another uthread used last, so its FP image moves through fpsave. Checked:
 *   - in-guest: ymm0-13 (both lanes), MXCSR and r12 are this uthread's after every syscall (blob reports via rdi);
 *   - driver: r12 in the returned registers, xmm0 in a returned XSAVE image;
 *   - uthreads destroyed and created again while others run; random kicks (uthread_kick and um_skas_kick_cpu);
 *   - N:M: with XNU_UM_SKAS_NM_STEAL_US=0 (take over any idle slot) the task has at most a few stub threads more
 *     than vCPUs (not one per uthread), and takeovers happened; with the default threshold (these uthreads are never
 *     idle that long) at most one stub thread per uthread (+ one per vCPU: recreated uthreads racing for a slot).
 *
 *   nm_test [uthreads] [vcpus] [runs per vcpu] [keep|mixed]
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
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
#define PHYS_SIZE (64ull << 20)
#define TEXT_VA   0x100000000ull
#define STACK_LO  0x700000000000ull
#define STACK_SZ  0x4000ull
#define PG        4096ull
#define T_NOP     0x2000505ull
#define MAXU      64
#define MAXV      8

extern const unsigned char nmblob_start[], nmblob_end[];
__asm__(".section .rodata\n.globl nmblob_start\nnmblob_start:\n.incbin \"" NMBLOB_PATH "\"\n.globl nmblob_end\nnmblob_end:\n.previous\n");

static struct um_hostops ops;
static uint8_t *physmap;
static uint64_t next_pa = PHYS_BASE;
static um_as_t AS;
static __thread uint32_t my_cpu = UINT32_MAX;
static uint32_t cpu_self(void) { return my_cpu; }
static int failures;
static int nu = 16, nv = 3, mixed;
static long runs_per = 100000;

#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static uint64_t alloc_pa(uint64_t size)
{
	uint64_t pa = next_pa;
	next_pa += size;
	if (next_pa > PHYS_BASE + PHYS_SIZE) { fprintf(stderr, "out of physmem\n"); exit(2); }
	memset(physmap + (pa - PHYS_BASE), 0, size);
	return pa;
}

static struct ut {
	pthread_mutex_t m;
	um_uthread_t _Atomic t;
	struct um_uregs u;
	uint64_t seed, runs, gen;
	int loaded;          /* its canaries are set (it made its first syscall; a kick can come before) */
} U[MAXU];

static _Atomic uint64_t n_sys, n_intr, n_bad_guest, n_bad_r12, n_bad_img, n_imgs, n_unexp, n_recreate, n_runerr;
static _Atomic int stop;

static void ut_start(int i)
{
	struct ut *x = &U[i];
	x->gen++;
	x->loaded = 0;
	x->seed = 0x5eed000000000000ull + (x->gen << 24) + ((uint64_t)i << 8) + (uint64_t)(x->gen + (uint64_t)i);
	memset(&x->u, 0, offsetof(struct um_uregs, xsave));
	x->u.rip = TEXT_VA;
	x->u.rsp = STACK_LO + (uint64_t)(i + 1) * STACK_SZ - 64;
	x->u.rflags = 0x202;
	x->u.rdi = x->seed;
	x->u.xsave_size = 0;
	um_uthread_t t;
	if (ops.uthread_create(AS, &t)) {
		fprintf(stderr, "uthread_create failed\n");
		exit(1);
	}
	atomic_store(&x->t, t);
}

static void *vcpu(void *arg)
{
	my_cpu = (uint32_t)(uintptr_t)arg;
	unsigned seed = 4242u + my_cpu * 7u;
	struct um_uevent ev;
	for (long k = 0; k < runs_per; k++) {
		int i = (int)(rand_r(&seed) % (unsigned)nu);
		struct ut *x = &U[i];
		if (pthread_mutex_trylock(&x->m))
			continue;
		if (x->runs && rand_r(&seed) % 2000 == 0) {
			/* destroy and create again (its stub thread stays with the task, or goes back to it) */
			ops.uthread_destroy(atomic_load(&x->t));
			ut_start(i);
			atomic_fetch_add(&n_recreate, 1);
		}
		if (!mixed || (rand_r(&seed) & 1))
			x->u.xsave_size = 0;     /* keep: the FP state stays where the engine has it */
		memset(&ev, 0, sizeof(ev));
		if (ops.uthread_run(atomic_load(&x->t), &x->u, &ev)) {
			atomic_fetch_add(&n_runerr, 1);
			pthread_mutex_unlock(&x->m);
			continue;
		}
		if (x->u.xsave_size >= 832) {
			uint64_t q;
			memcpy(&q, x->u.xsave + 160, 8);
			atomic_fetch_add(&n_imgs, 1);
			if (x->loaded && q != x->seed)
				atomic_fetch_add(&n_bad_img, 1);
		}
		if (ev.kind == UM_UEV_SYSCALL && x->u.rax == T_NOP) {
			if (x->u.rdi)
				atomic_fetch_add(&n_bad_guest, 1);
			if (x->u.r12 != x->seed)
				atomic_fetch_add(&n_bad_r12, 1);
			x->u.rax = 0;
			x->u.rflags &= ~1ull;
			x->runs++;
			x->loaded = 1;
			atomic_fetch_add(&n_sys, 1);
		} else if (ev.kind == UM_UEV_INTERRUPT) {
			atomic_fetch_add(&n_intr, 1);
		} else {
			if (atomic_fetch_add(&n_unexp, 1) < 5)
				fprintf(stderr, "uthread %d: unexpected event kind %u rax %#lx rip %#lx\n", i, ev.kind,
					(unsigned long)x->u.rax, (unsigned long)x->u.rip);
		}
		pthread_mutex_unlock(&x->m);
	}
	return NULL;
}

static void *kicker(void *arg)
{
	(void)arg;
	unsigned seed = 31337;
	while (!atomic_load(&stop)) {
		struct timespec ts = { 0, 30000 + (long)(rand_r(&seed) % 270) * 1000 };
		nanosleep(&ts, NULL);
		if (rand_r(&seed) & 1)
			um_skas_kick_cpu(rand_r(&seed) % (unsigned)nv);
		else
			ops.uthread_kick(atomic_load(&U[rand_r(&seed) % (unsigned)nu].t));
	}
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int pos = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "keep")) mixed = 0;
		else if (!strcmp(argv[i], "mixed")) mixed = 1;
		else if (pos == 0) { nu = atoi(argv[i]); pos++; }
		else if (pos == 1) { nv = atoi(argv[i]); pos++; }
		else runs_per = atol(argv[i]);
	}
	if (nu < 1 || nu > MAXU || nv < 1 || nv > MAXV) { fprintf(stderr, "1..%d uthreads, 1..%d vcpus\n", MAXU, MAXV); return 2; }
	__builtin_cpu_init();
	if (!__builtin_cpu_supports("avx2")) { printf("SKIP: host has no AVX2\n"); return 77; }

	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
		.cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING, .spin_ns = 5000, .stub_spin_ns = 5000 };
	int fd = memfd_create("physmem", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, fd, &cfg) == 0, "um_skas_install");
	struct um_skas_info si0, si1;
	um_skas_get_info(&si0);
	if (si0.run_mode != UM_SKAS_RUN_RING) { printf("SKIP: ring mode not available\n"); return 77; }
	const int nm = (int)si0.ring_nm;
	printf("nm_test: %d uthreads in one task on %d vCPUs, %ld runs per vCPU, input xsave %s, N:M %s, NAP %u ns\n", nu,
	       nv, runs_per, mixed ? "mixed" : "keep", nm ? "on" : "off", si0.nap_ns);
	CHECK(ops.as_create(&AS) == 0, "as_create");
	size_t bl = (size_t)(nmblob_end - nmblob_start);
	uint64_t tl = (bl + PG - 1) & ~(PG - 1);
	uint64_t tpa = alloc_pa(tl);
	memcpy(physmap + (tpa - PHYS_BASE), nmblob_start, bl);
	int64_t r = ops.as_map(AS, TEXT_VA, tpa, tl, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(AS, STACK_LO, alloc_pa((uint64_t)nu * STACK_SZ), (uint64_t)nu * STACK_SZ, UM_PROT_READ | UM_PROT_WRITE);
	CHECK(r == 0, "text (%zu bytes) and %d stacks mapped", bl, nu);
	for (int i = 0; i < nu; i++) {
		pthread_mutex_init(&U[i].m, NULL);
		ut_start(i);
	}
	pthread_t vt[MAXV], kt;
	pthread_create(&kt, NULL, kicker, NULL);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int v = 0; v < nv; v++)
		pthread_create(&vt[v], NULL, vcpu, (void *)(uintptr_t)v);
	for (int v = 0; v < nv; v++)
		pthread_join(vt[v], NULL);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	atomic_store(&stop, 1);
	pthread_join(kt, NULL);
	um_skas_get_info(&si1);
	const double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
	uint64_t minruns = UINT64_MAX;
	for (int i = 0; i < nu; i++)
		if (U[i].runs < minruns)
			minruns = U[i].runs;
	const uint64_t threads = si1.ring_threads - si0.ring_threads, reused = si1.ring_reused - si0.ring_reused;
	printf("%lu syscalls + %lu interrupts in %.2f s (%.2f us per run); %lu recreated; %lu XSAVE images returned; "
	       "stub threads made %lu, slot takeovers/reuses %lu\n", (unsigned long)n_sys, (unsigned long)n_intr, secs,
	       secs * 1e6 * nv / (double)(n_sys + n_intr ? n_sys + n_intr : 1), (unsigned long)n_recreate,
	       (unsigned long)n_imgs, (unsigned long)threads, (unsigned long)reused);
	CHECK(n_runerr == 0 && n_unexp == 0, "no run errors (%lu) or unexpected events (%lu)", (unsigned long)n_runerr,
	      (unsigned long)n_unexp);
	CHECK(n_bad_guest == 0, "in-guest canary checks (ymm0-13 both lanes, MXCSR, after every syscall): %lu bad",
	      (unsigned long)n_bad_guest);
	CHECK(n_bad_r12 == 0 && n_bad_img == 0, "driver checks: r12 %lu bad, xmm0 in returned images %lu bad",
	      (unsigned long)n_bad_r12, (unsigned long)n_bad_img);
	CHECK(minruns > 0, "every uthread ran (fewest syscalls: %lu)", (unsigned long)minruns);
	if (nm && !si1.nm_steal_us) {
		/* The property under test is "stub threads scale with vCPUs, not with uthreads". 2*nv+1 held when the host
		 * was quiet but failed under load (8 for 16 uthreads on 3 vCPUs, prom5 12-24): a preempted slot owner makes
		 * one more thread. Allow 3*nv, and still require fewer threads than uthreads when there are more of those. */
		CHECK(threads <= (uint64_t)(3 * nv) && (nu <= 3 * nv || threads < (uint64_t)nu),
		      "N:M: %lu stub threads for %d uthreads (+%lu recreated) on %d vCPUs (bound %d)", (unsigned long)threads,
		      nu, (unsigned long)n_recreate, nv, 3 * nv);
		CHECK(nu <= nv || reused > 0, "N:M: uthreads took over stub threads (%lu, %lu from an idle owner)",
		      (unsigned long)reused, (unsigned long)(si1.ring_stolen - si0.ring_stolen));
	} else if (nm) {
		CHECK(threads <= (uint64_t)(nu + nv), "N:M, steal after %u us idle: %lu stub threads for %d uthreads (+%lu "
		      "recreated) on %d vCPUs, %lu takeovers", si1.nm_steal_us, (unsigned long)threads, nu,
		      (unsigned long)n_recreate, nv, (unsigned long)(si1.ring_stolen - si0.ring_stolen));
	}
	for (int i = 0; i < nu; i++)
		ops.uthread_destroy(atomic_load(&U[i].t));
	ops.as_destroy(AS);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
