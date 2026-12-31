/*
 * memlimit CASE: private memory that belongs to Linux (um_hosted=1), at and beyond what the guest and the container have.
 *   over MB ROUNDS     more than XNU has, less than the container: each round a child writes MB, checks it, gives half back by munmap and the
 *                      rest by its exit. It must not be ended, and "used" (what Linux holds for all programs) must fall back each time.
 *   endless THREADS ROUNDS   each round a child takes memory without end with THREADS threads. XNU must end it (SIGKILL); a second program
 *                      works on meanwhile, with memory of its own, and must neither end nor see a wrong byte; "used" must fall back.
 * Run it in a container whose limit is above MB plus what the guest needs, and below what the machine has free.
 * Lines: "@@ML ..."; the last one of a case has PASS or FAIL. Needs a test kernel for "used" (machdep.um.hosted).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
#define PG 512u                         /* words of a page */
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
static char g_buf[8192];
struct shared {
	volatile uint64_t pages, stop, turns, bad, late;        /* late: longest turn of the second program, us */
};
static struct shared *g;

static uint64_t now_us(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

static uint64_t *mem(size_t sz)
{
	uint64_t *const p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED)
		_exit(20);
	return p;
}

static long used_mb(void)
{
	static const char tag[] = "@@US used:";
	size_t n = sizeof(g_buf) - 1;

	if (sysctlbyname("machdep.um.hosted", g_buf, &n, NULL, 0) != 0)
		return -1;
	g_buf[n] = 0;
	for (const char *p = g_buf; *p != 0; p++) {
		size_t k = 0;
		while (tag[k] != 0 && p[k] == tag[k])
			k++;
		if (tag[k] == 0)
			return strtol(p + k, NULL, 10) >> 20;
	}
	return -1;
}

static void room(void)
{
	size_t n = sizeof(g_buf) - 1;

	if (sysctlbyname("machdep.um.hosted_room", g_buf, &n, NULL, 0) == 0) {
		g_buf[n] = 0;
		dprintf(1, "@@ML room %s\n", g_buf);
	}
}

static int over(long mb, long rounds)
{
	const size_t half = (size_t)mb << 19;
	int bad = 0;

	for (long r = 0; r < rounds; r++) {
		int st = -1;
		const long u0 = used_mb();
		const pid_t c = fork();
		if (c == 0) {
			uint64_t *const a = mem(half), *const b = mem(half);
			for (size_t i = 0; i < half / 8; i += PG) {
				a[i] = i + (size_t)r;
				b[i] = ~i;
			}
			const long u1 = used_mb();
			for (size_t i = 0; i < half / 8; i += PG)
				if (a[i] != i + (size_t)r || b[i] != ~i || a[i + 1] != 0)
					_exit(21);
			(void)munmap(a, half);
			dprintf(1, "@@ML over round %ld used_mb before %ld written %ld half %ld\n", r, u0, u1, used_mb());
			_exit(0);
		}
		if (c < 0 || waitpid(c, &st, 0) != c || st != 0)
			bad++;
		const long u3 = used_mb();
		bad += u3 > u0 + 32;
		dprintf(1, "@@ML over round %ld after_exit_mb %ld status %d\n", r, u3, st);
	}
	return bad;
}

static void *taker(void *arg)
{
	for (;;) {
		uint64_t *const p = mem(16u << 20);
		for (size_t i = 0; i < (16u << 20) / 8; i += PG) {
			p[i] = 1;
			__atomic_fetch_add(&g->pages, 1, __ATOMIC_RELAXED);
		}
	}
	return arg;
}

/* the second program: 32 MiB of its own, written and checked again and again, a page of new memory each turn */
static void second(void)
{
	const size_t n = (32u << 20) / 8;
	uint64_t *const p = mem(n * 8);

	for (uint64_t k = 0; g->stop == 0; k++) {
		const uint64_t t0 = now_us();
		for (size_t i = 0; i < n; i += PG) {
			if (k != 0 && p[i] != k - 1 + i)
				g->bad++;
			p[i] = k + i;
		}
		uint64_t *const q = mem(PG * 8);
		if (*q != 0)
			g->bad++;
		*q = k;
		(void)munmap(q, PG * 8);
		const uint64_t t = now_us() - t0;
		if (t > g->late)
			g->late = t;
		g->turns++;
		usleep(1000);
	}
	_exit(0);
}

static int endless(long threads, long rounds)
{
	int bad = 0;

	for (long r = 0; r < rounds; r++) {
		int st = -1, s2 = -1;
		g->pages = g->stop = g->turns = g->bad = g->late = 0;
		const long u0 = used_mb();
		const pid_t b = fork();
		if (b == 0)
			second();
		usleep(200000);
		const uint64_t t0 = now_us();
		const pid_t c = fork();
		if (c == 0) {
			pthread_t th;
			for (long i = 1; i < threads; i++)
				if (pthread_create(&th, NULL, taker, NULL) != 0)
					_exit(22);
			(void)taker(NULL);
		}
		if (b < 0 || c < 0 || waitpid(c, &st, 0) != c)
			return bad + 1;
		const uint64_t t1 = now_us();
		const uint64_t before = g->turns;
		usleep(500000);
		const uint64_t after = g->turns;
		g->stop = 1;
		if (waitpid(b, &s2, 0) != b)
			return bad + 1;
		const long u1 = used_mb();
		const int f = (st & 0177) != 9 || s2 != 0 || g->bad != 0 || before == 0 || after == before || u1 > u0 + 32;
		dprintf(1, "@@ML endless round %ld threads %ld: status %d after %lu MiB and %lu ms; second program: status %d, turns %lu then %lu, wrong %lu, "
		    "longest turn %lu us; used_mb %ld then %ld: %s\n", r, threads, st, g->pages / 256, (t1 - t0) / 1000, s2, before, after - before, g->bad,
		    g->late, u0, u1, f ? "FAIL" : "ok");
		bad += f;
	}
	return bad;
}

int main(int argc, char **argv)
{
	const long a = argc == 4 ? strtol(argv[2], NULL, 10) : 0, n = argc == 4 ? strtol(argv[3], NULL, 10) : 0;
	const int ov = argc == 4 && strcmp(argv[1], "over") == 0;

	if (a < 1 || n < 1 || (!ov && (strcmp(argv[1], "endless") != 0 || a > 256))) {
		dprintf(2, "usage: memlimit over MB ROUNDS | endless THREADS ROUNDS\n");
		return 2;
	}
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (g == MAP_FAILED)
		return 3;
	const int bad = ov ? over(a, n) : endless(a, n);
	room();
	dprintf(1, "@@ML %s %ld %ld: %s\n", argv[1], a, n, bad ? "FAIL" : "PASS");
	return bad != 0;
}
