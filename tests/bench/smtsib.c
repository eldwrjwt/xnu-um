/*
 * smtsib: Linux only. Does a busy SMT sibling explain the guest's 16-target indirect-call gap (natspeed icall-0.06 at
 * 1.19-1.26x Linux while int and the memory chases are 0.95-1.05x; P-PERF29 addendum B)? Hypothesis: the tight
 * indirect-call loop is front-end bound and shares the core's front end with the sibling hyperthread, where the ring
 * host has spinning threads; the int chain and the chase are latency bound and would not care.
 *   smtsib CPU SIB [ROUNDS 7]   benchmark thread pinned to CPU, sibling thread pinned to SIB
 * Arms, interleaved per round (coordinator 12-26 12:3x): idle (no thread on SIB), pause (SIB spins on a volatile flag
 * with pause, like host/user/skas/x86_64/skas_x86_64.c's MR_DONE spin), busy (SIB runs a plain integer loop). In every arm:
 *   icall16   natspeed's icall-0.06 loop: 20M indirect calls in random order to 16 one-instruction functions, one per page
 *   int       natspeed's int chain: 200M xorshift + multiply steps
 *   chase4    natspeed's anon-4 chase: 20M hops over a 4 MiB single random cycle of 64-byte nodes
 * Each is best of 3. Prints "@@PERF smt ARM CASE round R ns_per_op X" and "@@PERF smt ARM CASE best X ratio_to_idle Y".
 * Build: clang-19 -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-stack-protector -pthread (natspeed's flags).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef int (*fn_t)(void);
static volatile uint64_t sink;
static volatile int stop, ready;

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

static void pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	if (sched_setaffinity(0, sizeof s, &s) != 0) {
		dprintf(1, "@@PERF smt pin %d failed\n", cpu);
		exit(1);
	}
}

static int sib_cpu;
static void *spin_pause(void *a)
{
	(void)a;
	pin(sib_cpu);
	ready = 1;
	while (!stop)
		__builtin_ia32_pause();
	return NULL;
}

static void *spin_busy(void *a)
{
	(void)a;
	pin(sib_cpu);
	ready = 1;
	uint64_t x = 1;
	while (!stop)
		for (int i = 0; i < 64; i++)
			x = x * 6364136223846793005ULL + 1442695040888963407ULL;
	sink = x;
	return NULL;
}

__attribute__((noinline)) static double t_icall(fn_t *seq, size_t n)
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

__attribute__((noinline)) static double t_int(void)
{
	const uint64_t n = 200000000ULL;
	double best = 1e30;
	for (int k = 0; k < 3; k++) {
		uint64_t x = 88172645463325252ULL + (uint64_t)k, t0 = now_ns();
		for (uint64_t i = 0; i < n; i++) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
			x *= 0x2545f4914f6cdd1dULL;
		}
		sink = x;
		double d = (double)(now_ns() - t0);
		if (d / (double)n < best)
			best = d / (double)n;
	}
	return best;
}

__attribute__((noinline)) static double t_chase(const uint64_t *base)
{
	const uint64_t hops = 20000000ULL;
	double best = 1e30;
	for (int k = 0; k < 3; k++) {
		uint64_t off = 0, t0 = now_ns();
		for (uint64_t i = 0; i < hops; i++)
			off = base[off / 8];
		sink = off;
		double d = (double)(now_ns() - t0);
		if (d / (double)hops < best)
			best = d / (double)hops;
	}
	return best;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		dprintf(2, "usage: smtsib CPU SIB [ROUNDS]\n");
		return 2;
	}
	int cpu = atoi(argv[1]);
	sib_cpu = atoi(argv[2]);
	int rounds = argc > 3 ? atoi(argv[3]) : 7;
	pin(cpu);
	/* icall16: natspeed's layout */
	unsigned char *p = mmap(NULL, 16 * 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED)
		return 1;
	fn_t tab[16], seq[16];
	uint32_t ord[16];
	for (size_t i = 0; i < 16; i++) {
		unsigned char *f = p + i * 4096 + (i * 64) % 4096;
		f[0] = 0xb8; f[1] = (unsigned char)i; f[2] = 0; f[3] = 0; f[4] = 0; f[5] = 0xc3;
		tab[i] = (fn_t)(void *)f;
		ord[i] = (uint32_t)i;
	}
	rs = 0x9e3779b97f4a7c15ULL;
	for (size_t i = 15; i > 0; i--) {
		size_t j = (size_t)(rnd() % (i + 1));
		uint32_t t = ord[i]; ord[i] = ord[j]; ord[j] = t;
	}
	for (size_t i = 0; i < 16; i++)
		seq[i] = tab[ord[i]];
	/* chase4: one random cycle (Sattolo) over 4 MiB of 64-byte nodes, the next node's byte offset in each node */
	size_t len = 4u << 20, nn = len / 64;
	uint64_t *c = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	uint32_t *perm = malloc(nn * sizeof(uint32_t));
	if (c == MAP_FAILED || perm == NULL)
		return 1;
	for (size_t i = 0; i < nn; i++)
		perm[i] = (uint32_t)i;
	for (size_t i = nn - 1; i > 0; i--) {
		size_t j = (size_t)(rnd() % i);
		uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
	}
	for (size_t i = 0; i < nn; i++)
		c[(size_t)perm[i] * 8] = (uint64_t)perm[(i + 1) % nn] * 64;
	free(perm);
	static const char *const arm[] = { "idle", "pause", "busy" };
	static const char *const cs[] = { "icall16", "int", "chase4" };
	double best[3][3];
	for (int a = 0; a < 3; a++)
		for (int k = 0; k < 3; k++)
			best[a][k] = 1e30;
	t_icall(seq, 16); t_chase(c);   /* warm */
	for (int r = 1; r <= rounds; r++) {
		for (int a = 0; a < 3; a++) {
			pthread_t th;
			stop = 0; ready = 0;
			if (a > 0) {
				if (pthread_create(&th, NULL, a == 1 ? spin_pause : spin_busy, NULL) != 0)
					return 1;
				while (!ready)
					;
			}
			double x[3] = { t_icall(seq, 16), t_int(), t_chase(c) };
			if (a > 0) {
				stop = 1;
				pthread_join(th, NULL);
			}
			for (int k = 0; k < 3; k++) {
				dprintf(1, "@@PERF smt %s %s round %d ns_per_op %.3f\n", arm[a], cs[k], r, x[k]);
				if (x[k] < best[a][k])
					best[a][k] = x[k];
			}
		}
	}
	for (int a = 0; a < 3; a++)
		for (int k = 0; k < 3; k++)
			dprintf(1, "@@PERF smt %s %s best %.3f ratio_to_idle %.3f\n", arm[a], cs[k], best[a][k], best[a][k] / best[0][k]);
	return 0;
}
