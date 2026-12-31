/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors.
 *
 * discard_bench: cost of returning guest-free pages to the host by punching holes in the physmem memfd
 * (the host side of free-page reporting, um_skas_phys_discard). Models the real layout: the host maps all of
 * guest RAM (physmap) and touches it; N stub-like children map scattered single pages of it (one VMA each, like
 * SKAS stubs do), so the punch has to walk a large i_mmap tree and zap the host's PTE.
 *
 *   discard_bench [MiB] [stubs] [pages-per-stub] [vcpu-threads]
 *
 * Prints per-call cost for: single resident pages (random order), already-punched pages, 2 MiB runs, and the
 * memfd's allocated size before/after (st_blocks), plus a correctness check: a punched page reads back as zero
 * through the host mapping, and a page that was not punched keeps its data.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ull

static uint64_t now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t rnd_state = 88172645463325252ull;
static uint64_t rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return rnd_state;
}

static long alloc_kib(int fd)
{
	struct stat st;
	return fstat(fd, &st) == 0 ? (long)(st.st_blocks / 2) : -1;
}

static _Atomic int stop;
static volatile uint8_t *gmap;
static uint64_t gsize;
static void *toucher(void *a)
{
	(void)a;
	uint64_t x = 0;
	while (!atomic_load(&stop))  /* keeps a CPU in the host mm, so a PTE zap needs a TLB shootdown IPI */
		x += gmap[gsize / 4 * 3 + (rnd() % (gsize / 4 / PG)) * PG];  /* last quarter: never punched */
	return (void *)(uintptr_t)x;
}

int main(int argc, char **argv)
{
	uint64_t mib = argc > 1 ? strtoull(argv[1], NULL, 0) : 512;
	int nstub = argc > 2 ? atoi(argv[2]) : 16;
	int per = argc > 3 ? atoi(argv[3]) : 8000;
	int nthr = argc > 4 ? atoi(argv[4]) : 2;
	uint64_t size = mib << 20, npg = size / PG;
	int fd = memfd_create("xnu-um-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)size) < 0)
		return perror("memfd"), 1;
	uint8_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED)
		return perror("mmap"), 1;
	for (uint64_t i = 0; i < npg; i++)
		m[i * PG] = (uint8_t)(i | 1);
	gmap = m;
	gsize = size;
	printf("discard_bench: %lu MiB guest RAM, %d stubs x %d single-page VMAs, %d host threads touching\n",
	       (unsigned long)mib, nstub, per, nthr);
	printf("memfd allocated after touch: %ld KiB\n", alloc_kib(fd));

	int pp[2];
	if (pipe(pp) < 0)
		return 1;
	pid_t kids[256];
	for (int s = 0; s < nstub && s < 256; s++) {
		kids[s] = fork();
		if (kids[s] == 0) {
			munmap(m, size);
			for (int i = 0; i < per; i++) {
				uint64_t off = (npg / 2 + rnd() % (npg / 2)) * PG;  /* second half: like a stub, never maps free pages */
				void *va = (void *)(uintptr_t)(0x100000000ull + (uint64_t)i * 2 * PG);  /* gaps: no VMA merge */
				volatile uint8_t *p = mmap(va, PG, PROT_READ, MAP_SHARED | MAP_FIXED, fd, (off_t)off);
				if (p != MAP_FAILED)
					(void)p[0];
			}
			char c = 1;
			if (write(pp[1], &c, 1) < 0)
				_exit(1);
			pause();
			_exit(0);
		}
	}
	for (int s = 0; s < nstub; s++) {
		char c;
		if (read(pp[0], &c, 1) != 1)
			return 1;
	}
	pthread_t th[64];
	for (int i = 0; i < nthr && i < 64; i++)
		pthread_create(&th[i], NULL, toucher, NULL);

	/* 1: single resident pages, random order (pmap_recycle_page calls one page at a time) */
	int n1 = (int)(npg / 4 < 20000 ? npg / 4 : 20000);
	uint64_t *offs = malloc(sizeof(uint64_t) * (size_t)n1);
	uint8_t *used = calloc(npg, 1);
	for (int i = 0; i < n1; i++) {
		uint64_t p;
		do
			p = rnd() % (npg / 2);  /* first half only: the second half stays for the run test */
		while (used[p]);
		used[p] = 1;
		offs[i] = p * PG;
	}
	uint64_t t0 = now();
	for (int i = 0; i < n1; i++)
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)offs[i], PG) < 0)
			return perror("fallocate"), 1;
	uint64_t t1 = now();
	printf("single resident page: %d calls, %.2f us/call\n", n1, (t1 - t0) / 1e3 / n1);
	/* 2: the same pages again (already holes) */
	t0 = now();
	for (int i = 0; i < n1; i++)
		fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)offs[i], PG);
	t1 = now();
	printf("single page, already a hole: %d calls, %.2f us/call\n", n1, (t1 - t0) / 1e3 / n1);
	/* 3: 2 MiB runs in the second half */
	int nr = 0;
	t0 = now();
	for (uint64_t off = size / 2; off + (2u << 20) <= size && nr < 64; off += 4u << 20, nr++)
		fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, 2u << 20);
	t1 = now();
	printf("2 MiB run: %d calls, %.1f us/call (%.3f us/page)\n", nr, (t1 - t0) / 1e3 / nr, (t1 - t0) / 1e3 / nr / 512);
	printf("memfd allocated after punching: %ld KiB (expected about %lu KiB less)\n", alloc_kib(fd),
	       (unsigned long)((uint64_t)n1 * 4 + (uint64_t)nr * 2048));
	atomic_store(&stop, 1);
	for (int i = 0; i < nthr && i < 64; i++)
		pthread_join(th[i], NULL);
	/* correctness */
	int bad = 0;
	for (int i = 0; i < n1 && i < 1000; i++)
		bad += m[offs[i]] != 0;
	uint64_t keep = (npg / 2 - 1) * PG;  /* never punched unless chosen in test 1 */
	int kept_ok = used[npg / 2 - 1] ? 1 : m[keep] == (uint8_t)((npg / 2 - 1) | 1);
	printf("check: punched pages read zero: %s; untouched page kept its data: %s\n", bad ? "FAIL" : "ok",
	       kept_ok ? "ok" : "FAIL");
	for (int s = 0; s < nstub; s++) {
		kill(kids[s], SIGKILL);
		waitpid(kids[s], NULL, 0);
	}
	printf("RESULT %s\n", bad || !kept_ok ? "FAIL" : "OK");
	return bad || !kept_ok;
}
