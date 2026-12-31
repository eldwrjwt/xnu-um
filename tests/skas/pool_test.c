/*
 * The pool of ready address spaces switches off after 8 failures in a row and back on by itself (prom24, coordinator
 * 28 Dec; it used to stay off until restart, skas_x86_64.c pool_main):
 *   1. pool=4 warm: as_create + uthread_create ("fork") times are a queue pop; the cold time comes from a child
 *      process with the pool off (a burst past the pool is not cold: the pool thread refills during it)
 *   2. the process runs out of fds (soft RLIMIT_NOFILE lowered, the table filled with dups), the pool is drained:
 *      the pool thread fails 8 times and switches off (pool_off 1, pool_offs 1, pool_want reads 0)
 *   3. still out of fds for about 3.5 s: the retries (1 s, then 2 s) fail and the pause doubles (pool_pause_ms 4000)
 *   4. fds freed: the next retry succeeds, the pool switches on (pool_ons 1) and refills to pool_want
 *   5. forks are pool pops again: warm median below half the cold median (the ratio to step 1's is printed)
 *
 *   pool_test        (needs ptrace: run in the dev container with --cap-add SYS_PTRACE)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define POOL 4
#define NW 15

static struct um_hostops ops = { .version = UM_HOSTOPS_VERSION, .size = sizeof(ops) };
static int fails;

static uint64_t now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	fails += !ok;
}

static void info(struct um_skas_info *si) { um_skas_get_info(si); }

/* wait up to ms for the pool to be full (and no teardown pending); returns 1 if it got there */
static int settle(int ms)
{
	struct um_skas_info si;
	for (int i = 0; i < ms; i++) {
		info(&si);
		if (si.pool_want && si.pool_ready >= si.pool_want && !si.teardown_pending)
			return 1;
		usleep(1000);
	}
	return 0;
}

static int cmpu(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* one "fork": as_create + uthread_create; ns, or 0 on failure */
static uint64_t fork1(um_as_t *as, um_uthread_t *th)
{
	uint64_t a = now();
	if (ops.as_create(as))
		return 0;
	if (ops.uthread_create(*as, th)) {
		ops.as_destroy(*as);
		return 0;
	}
	return now() - a + 1;
}

static void unfork(um_as_t as, um_uthread_t th)
{
	ops.uthread_destroy(th);
	ops.as_destroy(as);
}

/* median warm fork time: one fork from a full pool at a time */
static uint64_t warm_median(void)
{
	uint64_t t[NW];
	for (int i = 0; i < NW; i++) {
		settle(5000);
		um_as_t as;
		um_uthread_t th;
		t[i] = fork1(&as, &th);
		if (t[i])
			unfork(as, th);
	}
	qsort(t, NW, sizeof(t[0]), cmpu);
	return t[NW / 2];
}

/* cold baseline: a child process installs skas with the pool off (-1) and reports its median fork time. A burst past
   the pool in this process is not cold: the pool thread refills during the burst (seen: "cold" 2.0 us). */
static uint64_t cold_median(void)
{
	int pp[2];
	if (pipe(pp))
		return 0;
	pid_t pid = fork();
	if (pid < 0)
		return 0;
	if (pid == 0) {
		close(pp[0]);
		struct um_skas_config c = { .size = sizeof(c), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .pool = -1 };
		int fd = memfd_create("physmem-cold", MFD_CLOEXEC);
		uint64_t m = 0;
		if (fd >= 0 && ftruncate(fd, PHYS_SIZE) == 0 && um_skas_install(&ops, fd, &c) == 0) {
			uint64_t t[NW];
			for (int i = 0; i < NW; i++) {
				um_as_t as;
				um_uthread_t th;
				t[i] = fork1(&as, &th);
				if (t[i])
					unfork(as, th);
				usleep(2000);
			}
			qsort(t, NW, sizeof(t[0]), cmpu);
			m = t[0] ? t[NW / 2] : 0;   /* any failed fork (0) sorts first: report no baseline */
		}
		if (write(pp[1], &m, sizeof(m)) != (ssize_t)sizeof(m))
			_exit(1);
		_exit(0);
	}
	close(pp[1]);
	uint64_t m = 0;
	if (read(pp[0], &m, sizeof(m)) != (ssize_t)sizeof(m))
		m = 0;
	close(pp[0]);
	waitpid(pid, NULL, 0);
	return m;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	uint64_t c0 = cold_median();   /* before this process installs skas (single-threaded fork) */
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .pool = POOL };
	int pfd = memfd_create("physmem", MFD_CLOEXEC);
	if (pfd < 0 || ftruncate(pfd, PHYS_SIZE) < 0) {
		perror("memfd");
		return 2;
	}
	if (um_skas_install(&ops, pfd, &cfg)) {
		printf("install failed\n");
		return 2;
	}
	struct um_skas_info si;
	check(settle(10000), "pool fills to its target at start");
	uint64_t w0 = warm_median();
	printf("warm fork median %.1f us, cold (pool off, child process) median %.1f us\n", w0 / 1e3, c0 / 1e3);
	check(c0 > 0 && w0 * 2 < c0, "warm forks are a pool pop (median below half the cold one)");

	/* 2: out of fds */
	settle(5000);
	struct rlimit rl0, rl;
	getrlimit(RLIMIT_NOFILE, &rl0);
	rl = rl0;
	rl.rlim_cur = 4096;
	if (rl.rlim_cur > rl0.rlim_max)
		rl.rlim_cur = rl0.rlim_max;
	setrlimit(RLIMIT_NOFILE, &rl);
	int *fill = calloc(rl.rlim_cur, sizeof(int)), nf = 0;
	for (;;) {
		int d = dup(pfd);
		if (d < 0)
			break;
		fill[nf++] = d;
	}
	printf("filled %d fds up to the soft limit %llu (errno %d)\n", nf, (unsigned long long)rl.rlim_cur, errno);
	um_as_t held[POOL];
	um_uthread_t hth[POOL];
	int nh = 0;
	for (int i = 0; i < POOL; i++)   /* drain the pool: pops need no fd */
		if (fork1(&held[nh], &hth[nh]))
			nh++;
	printf("drained %d ready address spaces\n", nh);
	int off = 0;
	for (int i = 0; i < 3000 && !off; i++) {
		info(&si);
		off = si.pool_off == 1;
		usleep(1000);
	}
	info(&si);
	uint64_t t_off = now();
	check(off && si.pool_offs == 1 && si.pool_want == 0 && si.pool_pause_ms == 1000,
	      "out of fds: the pool switches off after its failures (pool_off 1, pool_offs 1, want 0, pause 1000 ms)");
	/* 3: stay out of fds for 3.5 s: retries at +1 s and +3 s fail */
	usleep(3500000);
	info(&si);
	printf("after 3.5 s off: pause %u ms, offs %llu ons %llu\n", si.pool_pause_ms, (unsigned long long)si.pool_offs,
	       (unsigned long long)si.pool_ons);
	check(si.pool_off == 1 && si.pool_pause_ms == 4000 && si.pool_ons == 0,
	      "failed retries double the pause (1 s, 2 s, now 4 s), one attempt at a time, still off");
	/* 4: free the fds */
	for (int i = 0; i < nf; i++)
		close(fill[i]);
	free(fill);
	setrlimit(RLIMIT_NOFILE, &rl0);
	for (int i = 0; i < nh; i++)
		unfork(held[i], hth[i]);
	int on = settle(15000);
	info(&si);
	printf("on again %.1f s after it went off: offs %llu ons %llu ready %u want %u\n", (now() - t_off) / 1e9,
	       (unsigned long long)si.pool_offs, (unsigned long long)si.pool_ons, si.pool_ready, si.pool_want);
	check(on && si.pool_off == 0 && si.pool_ons == 1 && si.pool_offs == 1 && si.pool_pause_ms == 0,
	      "fds free: the next retry succeeds, the pool switches on (pause reset) and refills");
	/* 5 */
	uint64_t w1 = warm_median();
	printf("warm fork median after: %.1f us (before %.1f us)\n", w1 / 1e3, w0 / 1e3);
	/* the pass test is pop vs create (cold is 40-100x warm); the before/after ratio is printed only: under host load
	   (make check on a busy machine) a 15-sample median of a ~10 us pop moved to 59 us once while cold stayed 445 us */
	printf("after/before %.1fx, cold/after %.1fx\n", w0 ? (double)w1 / (double)w0 : 0.0, w1 ? (double)c0 / (double)w1 : 0.0);
	check(w1 > 0 && w1 * 2 < c0, "forks are pool pops again (warm median below half the cold one)");
	printf("pool_test: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
