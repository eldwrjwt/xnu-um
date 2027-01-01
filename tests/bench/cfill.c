/*
 * cfill CASE MB ROUNDS: memory that XNU itself holds (not Linux, also with um_hosted=1), more of it than the guest has, with
 * content that compresses well but is not zero, so that the compressor takes it (and swap, when it is full).
 *   shared MB ROUNDS   MB of shared anonymous memory. A child writes every page; then, ROUNDS times, the parent and the
 *                      child each check all pages and rewrite every fourth one with the round's value. Nothing may be
 *                      wrong, and neither may end.
 *   cow MB ROUNDS      MB of private memory written before a fork: the child's copy-on-write pages are XNU's. The child
 *                      rewrites every other page, then both check their own view ROUNDS times.
 *   pipes MB ROUNDS    four pairs of threads each move MB through a pipe (the kernel's pipe buffers are zone memory in the
 *                      heap file), check every byte, then all sit idle for 10 s so that the host can trim the process;
 *                      again, ROUNDS times. No call may fail (EFAULT would mean a heap file range was remapped under it).
 * Give MB well over the guest's memory (MEM=1G: 1536). Lines: "@@CF ..."; the last one has PASS or FAIL. Watch the host
 * log's memlog lines (XNU_UM_MEMLOG_MAPS=1: " | maps N") for the kernel process's mappings.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
#define PG 512ul                        /* words of a page */
static uint64_t *m;
static size_t n;                        /* pages */

static uint64_t now_ms(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

/* one word in 64 carries the page and the value, the rest is one repeated word: compresses to little, never zero */
static void put(size_t p, uint64_t v)
{
	uint64_t *q = m + p * PG;
	for (size_t w = 0; w < PG; w++)
		q[w] = w % 64 == 0 ? (p << 24) ^ (w << 8) ^ v : 0x5a5a5a5a5a5a5a5aull;
}

static uint64_t check(size_t p, uint64_t v)
{
	const uint64_t *q = m + p * PG;
	uint64_t bad = 0;
	for (size_t w = 0; w < PG; w++)
		bad += q[w] != (w % 64 == 0 ? (p << 24) ^ (w << 8) ^ v : 0x5a5a5a5a5a5a5a5aull);
	return bad != 0;
}

/* the value of page p after round r (0: the first write); step: every step-th page is rewritten each round */
static uint64_t value(size_t p, uint64_t r, size_t step, uint64_t who)
{
	if (r == 0 || step == 0)
		return who;
	return p % step == 0 ? (r << 4) | who : who;
}

static uint64_t pass(const char *who, uint64_t rounds, size_t step, uint64_t tag)
{
	uint64_t bad = 0;
	for (uint64_t r = 1; r <= rounds; r++) {
		const uint64_t t0 = now_ms();
		uint64_t wrong = 0;
		for (size_t p = 0; p < n; p++) {
			wrong += check(p, value(p, r - 1, step, tag));
			if (step != 0 && p % step == 0)
				put(p, value(p, r, step, tag));
		}
		dprintf(1, "@@CF %s round %llu: %lu pages in %llu ms, wrong %llu\n", who, (unsigned long long)r, n,
		        (unsigned long long)(now_ms() - t0), (unsigned long long)wrong);
		bad += wrong;
	}
	return bad;
}

static int child_end(pid_t c)
{
	int st = 0;
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) {
		dprintf(1, "@@CF child ended by a signal or lost (status 0x%x)\n", st);
		return 1;
	}
	return WEXITSTATUS(st) != 0;
}

/* shared: the parent and the child rewrite different pages (p % 4 == 0 and p % 4 == 2), so that both values are known */
static int shared(uint64_t rounds)
{
	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	const uint64_t t0 = now_ms();
	for (size_t p = 0; p < n; p++)
		put(p, 1);
	dprintf(1, "@@CF shared: %lu pages written in %llu ms\n", n, (unsigned long long)(now_ms() - t0));
	const pid_t c = fork();
	if (c < 0)
		return 1;
	uint64_t bad = 0;
	const uint64_t me = c == 0 ? 2 : 0;         /* the pages this process rewrites: p % 4 == me */
	for (uint64_t r = 1; r <= rounds; r++) {
		const uint64_t t1 = now_ms();
		uint64_t wrong = 0;
		for (size_t p = 0; p < n; p++) {
			const uint64_t v = p % 4 == me ? (r == 1 ? 1 : ((r - 1) << 4) | 1) : 0;
			if (v != 0)
				wrong += check(p, v);
			else if (p % 2 == 1)
				wrong += check(p, 1);           /* nobody rewrites these */
			if (p % 4 == me)
				put(p, (r << 4) | 1);
		}
		dprintf(1, "@@CF shared %s round %llu: %llu ms, wrong %llu\n", c == 0 ? "child" : "parent", (unsigned long long)r,
		        (unsigned long long)(now_ms() - t1), (unsigned long long)wrong);
		bad += wrong;
	}
	if (c == 0)
		_exit(bad != 0);
	bad += (uint64_t)child_end(c);
	for (size_t p = 0; p < n; p++)             /* the end: every page as its last writer left it */
		bad += check(p, p % 2 == 1 ? 1 : (rounds << 4) | 1);
	return bad != 0;
}

static int cow(uint64_t rounds)
{
	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	for (size_t p = 0; p < n; p++)
		put(p, 1);
	const pid_t c = fork();
	if (c < 0)
		return 1;
	if (c == 0) {
		for (size_t p = 0; p < n; p += 2)
			put(p, 2);
		uint64_t bad = 0;
		for (uint64_t r = 1; r <= rounds; r++) {
			uint64_t wrong = 0;
			const uint64_t t1 = now_ms();
			for (size_t p = 0; p < n; p++)
				wrong += check(p, p % 2 == 0 ? 2 : 1);
			dprintf(1, "@@CF cow child round %llu: %llu ms, wrong %llu\n", (unsigned long long)r,
			        (unsigned long long)(now_ms() - t1), (unsigned long long)wrong);
			bad += wrong;
		}
		_exit(bad != 0);
	}
	uint64_t bad = pass("cow parent", rounds, 0, 1);
	bad += (uint64_t)child_end(c);
	return bad != 0;
}

struct pp {
	int fd[2];
	uint64_t mb, rounds;
	volatile uint64_t bad;
};
static volatile uint64_t g_turn, g_done;
static struct pp g_pp[4];
static uint64_t g_wbuf[4][8192], g_rbuf[4][8192];
static void *pipe_w(void *arg)
{
	const size_t k = (size_t)arg;
	struct pp *q = &g_pp[k];
	for (uint64_t r = 1; r <= q->rounds; r++) {
		while (g_turn < r)
			usleep(1000);
		for (uint64_t o = 0; o < q->mb * 16; o++) {             /* 64 KiB at a time */
			for (size_t w = 0; w < 8192; w++)
				g_wbuf[k][w] = (r << 40) ^ (o << 16) ^ w ^ k;
			for (size_t d = 0; d < sizeof(g_wbuf[k]);) {
				const ssize_t n = write(q->fd[1], (char *)g_wbuf[k] + d, sizeof(g_wbuf[k]) - d);
				if (n <= 0) {
					dprintf(1, "@@CF pipes: write failed: %s\n", strerror(errno));
					q->bad++;
					return NULL;
				}
				d += (size_t)n;
			}
		}
	}
	return NULL;
}
static void *pipe_r(void *arg)
{
	const size_t k = (size_t)arg;
	struct pp *q = &g_pp[k];
	for (uint64_t r = 1; r <= q->rounds; r++) {
		for (uint64_t o = 0; o < q->mb * 16; o++) {
			for (size_t d = 0; d < sizeof(g_rbuf[k]);) {
				const ssize_t n = read(q->fd[0], (char *)g_rbuf[k] + d, sizeof(g_rbuf[k]) - d);
				if (n <= 0) {
					dprintf(1, "@@CF pipes: read failed: %s\n", n < 0 ? strerror(errno) : "end");
					q->bad++;
					return NULL;
				}
				d += (size_t)n;
			}
			for (size_t w = 0; w < 8192; w++)
				q->bad += g_rbuf[k][w] != ((r << 40) ^ (o << 16) ^ w ^ k);
		}
		__atomic_add_fetch(&g_done, 1, __ATOMIC_SEQ_CST);
	}
	return NULL;
}
static int pipes(uint64_t mb, uint64_t rounds)
{
	pthread_t t[8];
	for (size_t k = 0; k < 4; k++) {
		g_pp[k].mb = mb;
		g_pp[k].rounds = rounds;
		if (pipe(g_pp[k].fd))
			return 1;
		if (pthread_create(&t[2 * k], NULL, pipe_w, (void *)k) || pthread_create(&t[2 * k + 1], NULL, pipe_r, (void *)k))
			return 1;
	}
	for (uint64_t r = 1; r <= rounds; r++) {
		const uint64_t t0 = now_ms();
		g_turn = r;
		while (g_done < 4 * r)
			usleep(10000);
		uint64_t bad = 0;
		for (size_t k = 0; k < 4; k++)
			bad += g_pp[k].bad;
		dprintf(1, "@@CF pipes round %llu: 4 x %llu MB in %llu ms, wrong %llu; idle 10 s\n", (unsigned long long)r,
		        (unsigned long long)mb, (unsigned long long)(now_ms() - t0), (unsigned long long)bad);
		if (bad)
			break;
		usleep(10000000);
	}
	uint64_t bad = 0;
	for (size_t k = 0; k < 4; k++)
		bad += g_pp[k].bad;
	if (bad)
		return 1;                       /* the threads may still wait: the program ends them */
	for (size_t k = 0; k < 8; k++)
		pthread_join(t[k], NULL);
	return 0;
}

int main(int argc, char **argv)
{
	const long mb = argc == 4 ? strtol(argv[2], NULL, 10) : 0, rounds = argc == 4 ? strtol(argv[3], NULL, 10) : 0;
	if (mb < 16 || mb > 65536 || rounds < 1 || rounds > 1000) {
		dprintf(2, "usage: cfill shared MB ROUNDS | cow MB ROUNDS | pipes MB ROUNDS\n");
		return 2;
	}
	n = (size_t)mb * 256;
	int bad = 1;
	if (strcmp(argv[1], "shared") == 0)
		bad = shared((uint64_t)rounds);
	else if (strcmp(argv[1], "cow") == 0)
		bad = cow((uint64_t)rounds);
	else if (strcmp(argv[1], "pipes") == 0)
		bad = pipes((uint64_t)mb, (uint64_t)rounds);
	dprintf(1, "@@CF %s %ld MB: %s\n", argv[1], mb, bad ? "FAIL" : "PASS");
	return bad != 0;
}
