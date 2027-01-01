/*
 * test_ipdrop.c - giving mappings back at Linux's limit (user/fast/ipdrop.h). One file stands for guest RAM; its pages
 * are mapped one by one, far apart, more of them than Linux allows. A page that was given back comes back on a fault, as
 * XNU does it. Meanwhile private memory, a second file and the mappings inside [lo, hi) must stay as they are, and other
 * threads read the pages and change private memory. One more file is mapped both ways, as a copy and as Linux's own.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include "ipdrop.h"

#define P   4096ull
#define N   100000ull                           /* pages of the "user memory" */
#define FN  10000ull                            /* pages of the file; each has its number in it */
#define PAGE(i) ((N - 1 - (i)) % FN)            /* the file page at page i: no two neighbours follow each other */
#define AT  0x100000000000ull
#define OWN 0x110000000000ull                   /* private memory, changed all the time */
#define FIX 0x120000000000ull                   /* the second file; [lo, hi) starts 1 GiB above */
#define LO  (FIX + (1ull << 30))
#define BOTH 0x130000000000ull                  /* a third file: every second page is a copy */
#define NB  64ull
static int ram, other, both;
static struct um_drop_own own;
static int keep(void *ctx, uint64_t a, uint64_t z) { return um_drop_own_has(ctx, a, z); }
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;  /* every change of a mapping, as as->lock */
static _Atomic uint32_t drops, stop, bad, faults, err;
static _Atomic uint64_t most_ns;

static uint64_t now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void lock(void)
{
	while (pthread_mutex_trylock(&lk))
		sched_yield();
}

static struct um_drop_id id(int fd)
{
	struct stat st;
	if (fstat(fd, &st))
		return (struct um_drop_id){ 0 };
	return (struct um_drop_id){ major(st.st_dev), minor(st.st_dev), st.st_ino };
}

static uint32_t drop(void)
{
	struct um_drop d = { .ram_id = id(ram), .stay = { id(other) }, .files = 1, .lo = LO,
	    .hi = LO + (1ull << 30), .top = 1ull << 46, .keep = keep, .ctx = &own };
	const uint64_t t0 = now();
	const uint32_t n = um_drop_copies(&d), left = um_drop_count();
	const uint64_t ns = now() - t0;
	if (ns > atomic_load(&most_ns))
		atomic_store(&most_ns, ns);
	if (d.err || n < d.ram || n > d.ram + NB / 2 || d.kernel < 2 || left > d.own + d.kernel + NB / 2 + 1)
		atomic_fetch_add(&err, 1);
	atomic_fetch_add(&drops, 1);
	return n;
}

/* lk held */
static void map_one(uint64_t i)
{
	void *const p = (void *)(AT + i * P);
	for (int k = 0; mmap(p, P, PROT_READ, MAP_SHARED | MAP_FIXED, ram, (off_t)(PAGE(i) * P)) == MAP_FAILED; k++)
		if (errno != ENOMEM || k || !drop())
			_exit(20);
}

static void on_fault(int sig, siginfo_t *si, void *c)
{
	const uint64_t a = (uint64_t)si->si_addr;
	(void)sig;
	(void)c;
	if (a < AT || a >= AT + N * P)
		_exit(21);
	atomic_fetch_add(&faults, 1);
	lock();
	map_one((a - AT) / P);
	pthread_mutex_unlock(&lk);
}

static void *reader(void *arg)
{
	uint64_t i = (uint64_t)arg * 777;
	while (!atomic_load(&stop)) {
		i = (i + 61) % N;
		if (*(volatile uint64_t *)(AT + i * P) != PAGE(i))
			atomic_fetch_add(&bad, 1);
	}
	return NULL;
}

/* takes a page of the copies for private memory, writes it, checks it and gives it back: a late munmap would show */
static void *owner(void *arg)
{
	uint64_t k = (uint64_t)arg;
	while (!atomic_load(&stop)) {
		volatile uint64_t *const p = (void *)(OWN + (k % 512) * 2 * P);
		lock();
		if (mmap((void *)p, P, PROT_READ, MAP_SHARED | MAP_FIXED, ram, 0) == MAP_FAILED ||
		    mmap((void *)p, P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
			drop();
		else
			k++;
		pthread_mutex_unlock(&lk);
		if (!k)
			continue;
		volatile uint64_t *const q = (void *)(OWN + ((k - 1) % 512) * 2 * P);
		*q = k;
		for (int i = 0; i < 50; i++)
			sched_yield();
		if (*q != k)
			atomic_fetch_add(&bad, 1);
	}
	return NULL;
}

/* the list against a plain array of pages: 200000 random changes */
static int own_wrong(void)
{
	static uint8_t is[256];
	struct um_drop_own o = { 0 };
	uint32_t s = 12345, wrong = 0;
	for (int k = 0; k < 200000; k++) {
		s = s * 1103515245u + 12345u;
		const uint32_t a = s >> 8 & 255, z = a + 1 + (s >> 16 & 15), on = s >> 28 & 1;
		um_drop_own_set(&o, a * P, z * P, (int)on);
		for (uint32_t i = a; i < z && i < 256; i++)
			is[i] = (uint8_t)on;
		const uint32_t p = s >> 20 & 255;
		wrong += um_drop_own_has(&o, p * P, (p + 1) * P) != is[p];
		for (uint32_t i = 0; i < o.n; i++)
			wrong += o.r[i][0] >= o.r[i][1] || (i && o.r[i - 1][1] > o.r[i][0]);
	}
	for (uint32_t i = 0; i < 256; i++)
		wrong += um_drop_own_has(&o, i * P, (i + 1) * P) != is[i];
	free(o.r);
	return (int)wrong;
}

static int mapped(uint64_t a)
{
	uint8_t v;
	return mincore((void *)a, P, &v) == 0;
}

int main(void)
{
	static uint8_t alt[65536];
	const stack_t ss = { .ss_sp = alt, .ss_size = sizeof(alt) };
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	static const char *const ln[] = { "7f12-7f13 r--s 0010 fd:0a 123456789 /x y", "10-20 rw-p 0 00:00 0 ", "10-20 rw-p 0 00:00 0", "junk", "1-2 r-", "" };
	static const int want[] = { 1, 1, 1, 0, 0, 0 };
	struct um_drop_map m;
	pthread_t t[3];

	for (int i = 0; i < 6; i++)
		if (um_drop_line(ln[i], &m) != want[i] || (i == 0 && (m.a != 0x7f12 || m.z != 0x7f13 || !m.shared || m.id.major != 0xfd ||
		    m.id.minor != 10 || m.id.ino != 123456789)) || (i == 1 && (m.shared || m.id.ino)))
			return printf("test_ipdrop: line %d is read wrongly\n", i), 1;
	ram = memfd_create("ram", MFD_CLOEXEC);
	other = memfd_create("other", MFD_CLOEXEC);
	both = memfd_create("both", MFD_CLOEXEC);
	if (own_wrong())
		return printf("test_ipdrop: the list of Linux's own ranges is wrong\n"), 1;
	if (ram < 0 || other < 0 || both < 0 || ftruncate(both, (off_t)(NB * P)) ||
	    ftruncate(ram, (off_t)(FN * P)) || ftruncate(other, (off_t)(4 * P)) || sigaltstack(&ss, NULL) ||
	    sigaction(SIGSEGV, &sa, NULL))
		return 2;
	for (uint64_t i = 0; i < FN; i++)
		if (pwrite(ram, &i, 8, (off_t)(i * P)) != 8)
			return 2;
	/* must stay: the second file, and RAM inside [lo, hi) */
	if (mmap((void *)FIX, P, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, other, 0) == MAP_FAILED ||
	    mmap((void *)LO, P, PROT_READ, MAP_SHARED | MAP_FIXED, ram, (off_t)(5 * P)) == MAP_FAILED ||
	    mmap((void *)(LO + 2 * P), P, PROT_READ, MAP_SHARED | MAP_FIXED, ram, (off_t)(7 * P)) == MAP_FAILED)
		return 2;
	*(volatile uint64_t *)FIX = 99;
	for (uint64_t i = 0; i < NB; i++) {             /* the last page first, so that no two become one mapping */
		if (mmap((void *)(BOTH + i * P), P, PROT_READ, MAP_SHARED | MAP_FIXED, both,
		    (off_t)((NB - 1 - i) * P)) == MAP_FAILED)
			return 2;
		um_drop_own_set(&own, BOTH + i * P, BOTH + (i + 1) * P, i & 1);
	}
	for (uint64_t i = 0; i < 2; i++)
		if (pthread_create(&t[i], NULL, i ? owner : reader, (void *)(i ? 0ul : 1ul)))
			return 2;
	if (pthread_create(&t[2], NULL, reader, (void *)2))
		return 2;
	for (uint64_t i = 0; i < N; i++) {
		lock();
		map_one(i);
		if (i % 30000 == 29999)                 /* also where the limit is higher than N */
			drop();
		pthread_mutex_unlock(&lk);
	}
	for (uint64_t i = 0; i < N; i++)
		if (*(volatile uint64_t *)(AT + i * P) != PAGE(i))
			atomic_fetch_add(&bad, 1);
	atomic_store(&stop, 1);
	for (int i = 0; i < 3; i++)
		pthread_join(t[i], NULL);
	for (uint64_t i = 0; i < NB; i++)
		if (mapped(BOTH + i * P) != (int)(i & 1))
			atomic_fetch_add(&bad, 1);
	if (*(volatile uint64_t *)FIX != 99 || *(volatile uint64_t *)LO != 5 || *(volatile uint64_t *)(LO + 2 * P) != 7)
		atomic_fetch_add(&bad, 1);
	printf("test_ipdrop: %u times given back (longest %llu us), %u faults, %u wrong, %u errors\n", atomic_load(&drops),
	       (unsigned long long)atomic_load(&most_ns) / 1000, atomic_load(&faults), atomic_load(&bad), atomic_load(&err));
	return atomic_load(&bad) || atomic_load(&err);
}
