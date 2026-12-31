/*
 * Row C test (26 Dec): an honest task (no forged slot) with a uthread really in user mode, reading a victim page in
 * a loop (fstop_blob entry 0x0c0), on its own vCPU thread. Then, on another thread, the host kills the task and the
 * kernel frees the page:
 *   fail    [rounds]  a batch fails in the stub (um_skas_test_fail_next + as_unmap of the page): the stub is killed,
 *                     as_unmap returns, the kernel frees the page
 *   destroy [rounds]  as_destroy while the uthread runs (no unmap first, like a task's exit), the kernel frees it
 * and writes a marker into the physical page (its next owner's data). The marker must never reach the task.
 * Usage: rowc_test MODE [rounds]   (ring mode; libumskas-test.a for the fail hook)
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
/* weak: the unfixed prom13 tree (baseline) has no such hook; its fail mode is then n/a */
extern void um_skas_test_fail_next(um_as_t as) __attribute__((weak));

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x110000000ull
#define STACK_VA  0x120000000ull
#define VIC_VA    0x130000000ull
#define TEXT_PA   (PHYS_BASE)
#define DATA_PA   (PHYS_BASE + 0x100000)
#define STACK_PA  (DATA_PA + PG)
#define VIC_PA    (DATA_PA + 12 * PG)

static struct um_hostops ops;
static uint8_t *physmap;
static int failures;
static _Thread_local uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static volatile uint64_t *G2H(uint64_t pa) { return (volatile uint64_t *)(physmap + (pa - PHYS_BASE)); }
static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

struct runner { um_uthread_t t; struct um_uregs u; struct um_uevent ev; int64_t rc; _Atomic int done; };

static void *run_main(void *arg)
{
	struct runner *r = arg;
	my_cpu = 1;
	r->rc = ops.uthread_run(r->t, &r->u, &r->ev);
	atomic_store(&r->done, 1);
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char *mode = argc > 1 ? argv[1] : "fail";
	const int m_fail = !strcmp(mode, "fail"), m_destroy = !strcmp(mode, "destroy");
	if (!m_fail && !m_destroy) {
		fprintf(stderr, "usage: rowc_test fail|destroy [rounds]\n");
		return 2;
	}
	unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 200;
	if (!rounds || rounds > 100000)
		return 2;
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
				      .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	FILE *bf = fopen(FSBLOB_PATH, "rb");
	if (!bf) { perror(FSBLOB_PATH); return 2; }
	size_t bl = fread((void *)G2H(TEXT_PA), 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION;
	ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0 && bl >= 0x100, "um_skas_install, blob %zu bytes", bl);
	struct um_skas_info S0;
	um_skas_get_info(&S0);
	if (S0.run_mode != UM_SKAS_RUN_RING) {
		printf("ring mode unavailable: n/a\nRESULT OK (0 failures)\n");
		return 0;
	}
	if (m_fail && !um_skas_test_fail_next) {
		printf("rowc fail: this tree has no um_skas_test_fail_next: n/a\nRESULT OK (0 failures)\n");
		return 0;
	}
	unsigned ran = 0, seen = 0, setup = 0, dead = 0;
	uint64_t op_ns = 0, op_max = 0;
	for (unsigned rd = 0; rd < rounds; rd++) {
		const uint64_t old = 0x01d0000000ull + rd, marker = 0x5ec2e70000000000ull + rd;
		volatile uint64_t *rep = G2H(DATA_PA);
		rep[0] = rep[1] = rep[2] = 0;
		*G2H(VIC_PA) = old;
		um_as_t as = 0;
		struct runner r;
		memset(&r, 0, sizeof(r));
		if (ops.as_create(&as)) {
			setup++;
			continue;
		}
		int64_t e = ops.as_map(as, TEXT_VA, TEXT_PA, PG, UM_PROT_READ | UM_PROT_EXEC);
		e |= ops.as_map(as, DATA_VA, DATA_PA, PG, UM_PROT_READ | UM_PROT_WRITE);
		e |= ops.as_map(as, STACK_VA, STACK_PA, 8 * PG, UM_PROT_READ | UM_PROT_WRITE);
		e |= ops.as_map(as, VIC_VA, VIC_PA, PG, UM_PROT_READ);
		if (e || ops.uthread_create(as, &r.t)) {
			setup++;
			ops.as_destroy(as);
			continue;
		}
		r.u.rip = TEXT_VA + 0x0c0;
		r.u.rsp = STACK_VA + 2 * PG;
		r.u.rflags = 0x202;
		r.u.rdi = VIC_VA;
		r.u.r8 = DATA_VA;
		pthread_t th;
		if (pthread_create(&th, NULL, run_main, &r)) {
			setup++;
			ops.uthread_destroy(r.t);
			ops.as_destroy(as);
			continue;
		}
		const uint64_t w0 = now_ns();
		while (rep[1] < 1000 && now_ns() - w0 < 2000000000ull)
			usleep(50);
		int destroyed = 0;
		if (rep[1] < 1000 || rep[0] != old) {
			setup++;                                /* the reader never ran */
		} else {
			ran++;
			const uint64_t t0 = now_ns();
			if (m_fail) {
				um_skas_test_fail_next(as);
				(void)ops.as_unmap(as, VIC_VA, PG);  /* the kernel's view: the page is free once this returns */
			} else {
				ops.as_destroy(as);                  /* a task's exit: every page it maps is free */
				destroyed = 1;
			}
			const uint64_t dt = now_ns() - t0;
			op_ns += dt;
			if (dt > op_max)
				op_max = dt;
			*G2H(VIC_PA) = marker;
			const uint64_t m0 = now_ns();
			while (now_ns() - m0 < 20000000ull && rep[0] != marker)
				;
			if (rep[0] == marker)
				seen++;
		}
		if (!destroyed)
			ops.as_destroy(as);
		pthread_join(th, NULL);
		if (r.rc == 0 && r.ev.kind == UM_UEV_DEAD)
			dead++;
		ops.uthread_destroy(r.t);
		*G2H(VIC_PA) = 0;
	}
	printf("rowc %s: %u rounds, reader in user mode %u, next owner's data seen by the task after the op returned %u, "
	       "run ended DEAD %u, setup errors %u; the op took %.1f us mean, %.1f us max\n", mode, rounds, ran, seen,
	       dead, setup, ran ? op_ns / 1e3 / ran : 0.0, op_max / 1e3);
	CHECK(seen == 0, "rowc %s: 0 of %u rounds broke isolation", mode, ran);
	CHECK(setup == 0 && ran == rounds, "every round ran, no setup errors");
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
