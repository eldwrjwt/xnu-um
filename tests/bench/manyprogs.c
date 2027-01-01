/*
 * manyprogs PROGRAMS ROUNDS: programs that share nothing, all at work on their own memory at once. None may have to wait for
 * another one in the kernel.
 *   Each program has two threads. A round maps 64 pages, writes them, gives a part back (munmap), gives another part up
 *   (MADV_FREE) and writes it again, checks what must be there, and unmaps the rest. Every 16th round forks a child that
 *   checks the same pages, maps memory of its own and exits. When a program ends, a new one takes its place, two times.
 * The work is the same for every number of CPUs, so the times of two runs can be compared.
 * Lines: "@@MP ..."; the last one has PASS or FAIL: wrong contents, or a program that ended in another way. The times are only
 * reported. A test kernel also gives its waits for the locks of these records, before and after (machdep.um.hosted, @@LW).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int madvise(void *, size_t, int);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
#define MADV_FREE_IT 5
#define PG 512ul                        /* words of a page */
#define PAGES 64ul
#define MOST 512ul
#define LIVES 3ul
/* longest round of each program in us, and how many rounds took over 20 ms */
static struct { volatile uint64_t bad, go, ready; uint64_t longest[MOST * LIVES], slow[MOST * LIVES], sum[MOST * LIVES]; } *g;
static size_t rounds, me;

static uint64_t now_us(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

static uint64_t *new_pages(size_t pages)
{
	return mmap(NULL, pages * PG * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
}

static uint64_t check(const uint64_t *a, size_t from, size_t to, uint64_t v)
{
	uint64_t bad = 0;

	for (size_t i = from; i < to; i++)
		bad += a[i * PG] != v + i || a[i * PG + 511] != ~(v + i);
	return bad;
}

static void write_pages(uint64_t *a, size_t from, size_t to, uint64_t v)
{
	for (size_t i = from; i < to; i++) {
		a[i * PG] = v + i;
		a[i * PG + 511] = ~(v + i);
	}
}

static uint64_t child(const uint64_t *a, uint64_t v)
{
	uint64_t *const b = new_pages(PAGES);
	uint64_t bad = check(a, 0, PAGES, v);

	if (b == MAP_FAILED)
		return 1;
	for (size_t i = 0; i < PAGES; i++)
		bad += b[i * PG] != 0;
	write_pages(b, 0, PAGES, ~v);
	bad += check(b, 0, PAGES, ~v) + check(a, 0, PAGES, v);
	(void)munmap(b, PAGES * PG * 8);
	return bad;
}

static void *work(void *arg)
{
	const size_t k = (size_t)arg;
	uint64_t bad = 0, longest = 0, slow = 0, sum = 0;

	for (size_t r = 0; r < rounds; r++) {
		const uint64_t v = (uint64_t)me << 40 | (uint64_t)k << 36 | (uint64_t)r << 8, t0 = now_us();
		uint64_t *const a = new_pages(PAGES);
		if (a == MAP_FAILED)
			_exit(20);
		for (size_t i = 0; i < PAGES; i++)
			bad += a[i * PG] != 0;
		write_pages(a, 0, PAGES, v);
		const uint64_t t1 = now_us();
		if (r % 16 == k) {              /* not part of the time: a fork waits for its child */
			int st = -1;
			const pid_t c = fork();
			if (c == 0)
				_exit(child(a, v) != 0);
			bad += c < 0 || waitpid(c, &st, 0) != c || st != 0;
		}
		const uint64_t t2 = now_us();
		(void)munmap(a + PAGES / 2 * PG, PAGES / 4 * PG * 8);
		(void)madvise(a, PAGES / 4 * PG * 8, MADV_FREE_IT);
		write_pages(a, 0, PAGES / 4, ~v);
		bad += check(a, 0, PAGES / 4, ~v) + check(a, PAGES / 4, PAGES / 2, v) + check(a, PAGES / 4 * 3, PAGES, v);
		(void)munmap(a, PAGES / 2 * PG * 8);
		(void)munmap(a + PAGES / 4 * 3 * PG, PAGES / 4 * PG * 8);
		const uint64_t us = t1 - t0 + now_us() - t2;
		sum += us;
		longest = us > longest ? us : longest;
		slow += us > 20000;
	}
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->sum[me], sum, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->slow[me], slow, __ATOMIC_RELAXED);
	for (uint64_t o = __atomic_load_n(&g->longest[me], __ATOMIC_RELAXED); o < longest;)
		if (__atomic_compare_exchange_n(&g->longest[me], &o, longest, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
			break;
	return arg;
}

static void program(size_t id)
{
	pthread_t th[2];

	me = id;
	__atomic_fetch_add(&g->ready, 1, __ATOMIC_RELAXED);
	while (g->go == 0)
		usleep(1000);
	for (size_t k = 0; k < 2; k++)
		if (pthread_create(&th[k], NULL, work, (void *)k) != 0)
			_exit(21);
	for (int k = 0; k < 2; k++)
		(void)pthread_join(th[k], NULL);
	_exit(0);
}

/* the part of the report from "@@LW" to the next "@@" */
static void waits(const char *when)
{
	static char b[16384];
	size_t len = sizeof(b) - 1, i = 0, e;

	if (sysctlbyname("machdep.um.hosted", b, &len, NULL, 0) != 0)
		return;
	while (i + 4 < len && !(b[i] == '@' && b[i + 1] == '@' && b[i + 2] == 'L' && b[i + 3] == 'W'))
		i++;
	if (i + 4 >= len)
		return;
	for (e = i + 4; e + 1 < len && !(b[e] == '@' && b[e + 1] == '@'); e++)
		;
	b[e] = 0;
	dprintf(1, "@@MP %s: %s\n", when, b + i + 2);
}

int main(int argc, char **argv)
{
	const size_t n = argc == 3 ? (size_t)strtol(argv[1], NULL, 10) : 0;
	uint64_t odd = 0, longest = 0, slow = 0, sum = 0;
	size_t started = 0, ended = 0;

	rounds = argc == 3 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (n < 1 || n > MOST || rounds < 1 || rounds > 1u << 20 || g == MAP_FAILED) {
		dprintf(2, "usage: manyprogs PROGRAMS ROUNDS\n");
		return 2;
	}
	for (; started < n; started++) {
		const pid_t c = fork();
		if (c == 0)
			program(started);
		if (c < 0) {
			dprintf(1, "@@MP no more than %lu programs\n", started);
			break;
		}
	}
	while (g->ready < started)
		usleep(1000);
	waits("before");
	const uint64_t t0 = now_us();
	g->go = 1;
	const int all = started == n;
	while (ended < started) {
		int st = -1;
		if (waitpid(-1, &st, 0) < 0)
			break;
		ended++;
		odd += st != 0;
		if (all && started < n * LIVES) {
			const pid_t c = fork();
			if (c == 0)
				program(started);
			if (c < 0)
				odd++;
			else
				started++;
		}
	}
	const uint64_t ms = (now_us() - t0) / 1000;
	waits("after");
	for (size_t i = 0; i < started; i++) {
		sum += g->sum[i];
		slow += g->slow[i];
		longest = g->longest[i] > longest ? g->longest[i] : longest;
	}
	const uint64_t r = started * 2 * rounds;
	dprintf(1, "@@MP %lu programs, %lu rounds in %lu ms; a round: mean %lu us, longest %lu us, over 20 ms %lu\n", started,
	    r, ms, sum / (r != 0 ? r : 1), longest, slow);
	const int bad = g->bad != 0 || odd != 0 || !all || started != n * LIVES || ended != started;
	dprintf(1, "@@MP wrong %lu, ended oddly %lu\n@@MP %lu %lu: %s\n", g->bad, odd, n, rounds, bad ? "FAIL" : "PASS");
	return bad;
}
