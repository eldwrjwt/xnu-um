/*
 * icallvar: Linux only. Why is natspeed's icall-0.06 case (indirect calls in random order to 16 one-instruction
 * functions, one per 4 KiB page) 1.2-1.26x slower in the guest than on Linux (P-PERF29 addendum B)? The timed loop and
 * the speculation controls are the same on both sides; what differs is where the callees live. This program runs the
 * natspeed loop unchanged with the 16 callees placed differently, ONE variable changed from the Linux baseline at a time
 * (coordinator 12-26 12:4x), plus the guest-like combination as a check:
 *   base    private anonymous RWX mapping, kernel-chosen address (0x7f..., far from the PIE caller): natspeed's Linux case
 *   shared  MAP_SHARED mapping of a memfd (as the guest's stub maps guest RAM), kernel-chosen address
 *   low     private anonymous at 0x110000000 (the guest's region), still more than 4 GiB from the caller
 *   near    private anonymous within 256 MiB above the caller's code (the guest's caller-callee distance)
 *   guest   shared + low (0x111000000, next to "low"; + the caller distance that gives)
 * Same page layout, same callee offsets ((i * 64) % 4096), same random order for every variant. Rounds alternate the
 * variants (ROUNDS, default 7); each round is best of 3 runs of 20M calls. Prints per round and the minimum:
 *   "@@PERF iv VARIANT addr 0x... caller 0x... dist_mb D round R ns_per_op X" and "@@PERF iv VARIANT best X"
 * Build: clang-19 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector (natspeed's flags).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define NPAGES 16
#define LEN (NPAGES * 4096)

typedef int (*fn_t)(void);
static volatile uint64_t sink;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static uint64_t rs;
static uint64_t rnd(void)
{
	rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
	return rs;
}

/* natspeed's case_icall timed loop, kept out of line so every variant runs the same caller code */
__attribute__((noinline)) static double timed(fn_t *seq, size_t n)
{
	const uint64_t calls = 20000000ULL;
	double best = 1e30;
	uint64_t s = 0;
	for (int k = 0; k < 3; k++) {
		uint64_t t0 = now_ns();
		size_t j = 0;
		for (uint64_t i = 0; i < calls; i++) {
			s += (uint64_t)seq[j]();
			if (++j == n)
				j = 0;
		}
		double d = (double)(now_ns() - t0);
		if (d / (double)calls < best)
			best = d / (double)calls;
	}
	sink = s;
	return best;
}

static unsigned char *place(const char *v)
{
	int prot = PROT_READ | PROT_WRITE | PROT_EXEC;
	void *p = MAP_FAILED;
	if (v[0] == 'b') {
		p = mmap(NULL, LEN, prot, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	} else if (v[0] == 's' || v[0] == 'g') {
		int fd = (int)syscall(SYS_memfd_create, "icallvar", 0);
		if (fd < 0 || ftruncate(fd, LEN) != 0)
			return NULL;
		p = mmap(v[0] == 'g' ? (void *)0x111000000UL : NULL, LEN, prot,
		    MAP_SHARED | (v[0] == 'g' ? MAP_FIXED_NOREPLACE : 0), fd, 0);
		close(fd);
	} else if (v[0] == 'l') {
		p = mmap((void *)0x110000000UL, LEN, prot, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
	} else if (v[0] == 'n') {
		uintptr_t c = ((uintptr_t)(void *)timed & ~(uintptr_t)0xfffff) + 0x10000000UL;
		p = mmap((void *)c, LEN, prot, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
	}
	return p == MAP_FAILED ? NULL : (unsigned char *)p;
}

int main(int argc, char **argv)
{
	static const char *const var[] = { "base", "shared", "low", "near", "guest" };
	const int nv = 5, rounds = argc > 1 ? atoi(argv[1]) : 7;
	static fn_t seq[5][NPAGES];
	static unsigned char *area[5];
	double best[5];
	for (int v = 0; v < nv; v++) {
		unsigned char *p = place(var[v]);
		if (p == NULL) {
			dprintf(1, "@@PERF iv %s mmap failed\n", var[v]);
			return 1;
		}
		area[v] = p;
		fn_t tab[NPAGES];
		uint32_t ord[NPAGES];
		for (size_t i = 0; i < NPAGES; i++) {
			unsigned char *f = p + i * 4096 + (i * 64) % 4096;
			f[0] = 0xb8;
			f[1] = (unsigned char)i; f[2] = 0; f[3] = 0; f[4] = 0;
			f[5] = 0xc3;
			tab[i] = (fn_t)(void *)f;
			ord[i] = (uint32_t)i;
		}
		rs = 0x9e3779b97f4a7c15ULL;   /* the same order for every variant */
		for (size_t i = NPAGES - 1; i > 0; i--) {
			size_t j = (size_t)(rnd() % (i + 1));
			uint32_t t = ord[i]; ord[i] = ord[j]; ord[j] = t;
		}
		for (size_t i = 0; i < NPAGES; i++)
			seq[v][i] = tab[ord[i]];
		uint64_t s = 0;
		for (size_t i = 0; i < NPAGES; i++)
			s += (uint64_t)seq[v][i]();
		sink = s;
		best[v] = 1e30;
	}
	uintptr_t caller = (uintptr_t)(void *)timed;
	for (int r = 1; r <= rounds; r++) {
		for (int v = 0; v < nv; v++) {
			double x = timed(seq[v], NPAGES);
			uintptr_t a = (uintptr_t)area[v];
			unsigned long dist = (unsigned long)((a > caller ? a - caller : caller - a) >> 20);
			dprintf(1, "@@PERF iv %s addr 0x%lx caller 0x%lx dist_mb %lu round %d ns_per_op %.3f\n", var[v],
			    (unsigned long)a, (unsigned long)caller, dist, r, x);
			if (x < best[v])
				best[v] = x;
		}
	}
	for (int v = 0; v < nv; v++)
		dprintf(1, "@@PERF iv %s best %.3f ratio_to_base %.3f\n", var[v], best[v], best[v] / best[0]);
	return 0;
}
