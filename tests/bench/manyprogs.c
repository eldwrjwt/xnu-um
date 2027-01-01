/*
 * manyprogs CASE N M: programs that share nothing, all at work on their own memory at once. None may have to wait for
 * another one in the kernel.
 *   work PROGRAMS ROUNDS   each program has two threads. A round maps 64 pages, writes them, gives a part back
 *                          (munmap), gives another part up (MADV_FREE) and writes it again, checks what must
 *                          be there, and unmaps the rest. Every 16th round forks a child that checks the same pages,
 *                          maps memory of its own and exits. When a program ends, a new one takes its
 *                          place, two times. The work is the same for every number of CPUs, so the times of two runs
 *                          can be compared.
 *   kill PROGRAMS ALL      ALL programs, PROGRAMS of them at a time. Each has two threads that fork without a pause,
 *                          with memory of which a part was never touched. They are killed in the middle of it, or exit
 *                          in the middle of it, while another thread has the kernel read their arguments out of their
 *                          memory. What they had must come back; it starts when the rest of the system is quiet.
 * Lines: "@@MP ..."; the last one has PASS or FAIL: wrong contents, or a program that ended in another way. Times are
 * only reported. A test kernel also gives its waits for the locks of these records, before and after
 * (machdep.um.hosted, @@LW).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int madvise(void *, size_t, int);
int sysctl(int *, unsigned int, void *, size_t *, void *, size_t);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
#define MADV_FREE_IT 5
#define PG 512ul                        /* words of a page */
#define PAGES 64ul
#define MOST 512ul
#define LIVES 3ul
/* longest round of each program in us, and how many rounds took over 20 ms */
static struct {
	volatile uint64_t bad, go, ready;
	uint64_t longest[MOST * LIVES], slow[MOST * LIVES], sum[MOST * LIVES];
} *g;
static size_t rounds, me;
static char text[16384];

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
		bad += check(a, 0, PAGES / 4, ~v) + check(a, PAGES / 4, PAGES / 2, v) +
		    check(a, PAGES / 4 * 3, PAGES, v);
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
	char *const b = text;
	size_t len = sizeof(text) - 1, i = 0, e;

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

/* ---- kill ---- */
static long figure(const char *tag)
{
	size_t n = sizeof(text) - 1;

	if (sysctlbyname("machdep.um.hosted", text, &n, NULL, 0) != 0)
		return -1;
	text[n] = 0;
	for (const char *p = text; *p != 0; p++) {
		size_t k = 0;
		while (tag[k] != 0 && p[k] == tag[k])
			k++;
		if (tag[k] == 0)
			return strtol(p + k, NULL, 10);
	}
	return -1;
}

static void *forker(void *arg)
{
	for (uint64_t r = 0;; r++) {
		const uint64_t v = (uint64_t)me << 40 | (uint64_t)(size_t)arg << 36 | (r & 0xfffffff) << 8;
		uint64_t *const a = new_pages(PAGES * 4);
		if (a == MAP_FAILED)
			_exit(20);
		write_pages(a, 0, PAGES, v);
		const pid_t c = fork();
		if (c == 0) {
			uint64_t bad = check(a, 0, PAGES, v);
			for (size_t i = PAGES; i < PAGES * 4; i++)
				bad += a[i * PG] != 0;
			write_pages(a, 0, PAGES * 2, ~v);
			bad += check(a, 0, PAGES * 2, ~v);
			__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
			_exit(0);
		}
		if (c < 0)
			_exit(22);
		(void)waitpid(c, NULL, 0);
		__atomic_fetch_add(&g->bad, check(a, 0, PAGES, v), __ATOMIC_RELAXED);
		(void)munmap(a, PAGES * 4 * PG * 8);
	}
	return arg;
}

static void victim(size_t id)
{
	pthread_t th[2];

	me = id;
	for (size_t k = 0; k < 2; k++)
		if (pthread_create(&th[k], NULL, forker, (void *)k) != 0)
			_exit(21);
	if (id % 3 == 0) {
		usleep((unsigned int)(id * 37 % 5000));
		_exit(0);
	}
	for (;;)
		usleep(1000000);
}

static volatile pid_t pids[MOST];
static volatile uint64_t copies, stop;

/* the arguments of a program are on its stack: the kernel copies them out of its map */
static void *reader(void *arg)
{
	static char b[4096];

	for (size_t i = 0; stop == 0; i = (i + 1) % (size_t)arg) {
		int mib[3] = { 1, 49, pids[i] };        /* CTL_KERN, KERN_PROCARGS2 */
		size_t len = sizeof(b);
		copies += mib[2] > 0 && sysctl(mib, 3, b, &len, NULL, 0) == 0;
	}
	return arg;
}

/*
 * The figure is that of the whole system, and programs that still start make it grow. So wait until it has changed by
 * less than 1 MiB in 5 s, at most a minute. Returns it, and says so if it never was quiet.
 */
static long quiet(void)
{
	long used = figure("@@US used:");

	for (int i = 0; i < 12; i++) {
		usleep(5000000);
		const long now = figure("@@US used:"), d = now - used;
		used = now;
		if (d < 1l << 20 && d > -(1l << 20))
			return used;
	}
	dprintf(1, "@@MP the system was not quiet before the test\n");
	return used;
}

static int kill_them(size_t n, size_t all)
{
	const long used0 = quiet(), none0 = figure(" noslot:");
	uint64_t odd = 0, killed = 0;
	long used = 0, owed = 0;
	pthread_t th;

	for (size_t i = 0; i < n + all; i++) {
		const size_t at = i % n;
		if (i >= n) {
			int st = -1;
			usleep((unsigned int)(i * 7919 % 3000));
			(void)kill(pids[at], 9);
			if (waitpid(pids[at], &st, 0) != pids[at] ||
			    ((st & 0x7f) != 9 && !(st == 0 && (i - n) % 3 == 0)))
				odd++;
			killed += (st & 0x7f) == 9;
		}
		if (i < all) {
			const pid_t c = fork();
			if (c == 0)
				victim(i);
			if (c < 0) {
				dprintf(1, "@@MP no fork for program %lu\n@@MP kill %lu %lu: FAIL\n", i, n, all);
				for (size_t k = 0; k < n; k++)
					if (pids[k] > 0)
						(void)kill(pids[k], 9);
				return 1;
			}
			pids[at] = c;
		}
		if (i == n - 1 && pthread_create(&th, NULL, reader, (void *)n) != 0)
			return 1;
	}
	stop = 1;
	(void)pthread_join(th, NULL);
	for (int i = 0; i < 50; i++) {          /* children of killed programs still end */
		used = figure("@@US used:");
		owed = figure(" owed:");
		if (owed <= 0 && used - used0 < 32l << 20)
			break;
		usleep(100000);
	}
	const long none = figure(" noslot:") - none0;   /* programs that found no free record */
	const int bad = g->bad != 0 || odd != 0 || copies == 0 || owed > 0 || used - used0 >= 32l << 20 || none != 0;
	dprintf(1, "@@MP %lu killed, %lu ended by themselves, arguments read %lu times\n", killed,
	    all - killed, copies);
	dprintf(1, "@@MP memory held by Linux: %ld KiB before, %ld after; owed %ld, no free record %ld\n",
	    used0 >> 10, used >> 10, owed, none);
	dprintf(1, "@@MP wrong %lu, ended oddly %lu\n@@MP kill %lu %lu: %s\n", g->bad, odd, n, all,
	    bad ? "FAIL" : "PASS");
	return bad;
}

int main(int argc, char **argv)
{
	const size_t n = argc == 4 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	const int ending = argc == 4 && strcmp(argv[1], "kill") == 0;
	uint64_t odd = 0, longest = 0, slow = 0, sum = 0;
	size_t started = 0, ended = 0;

	rounds = argc == 4 ? (size_t)strtol(argv[3], NULL, 10) : 0;
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (n < 1 || n > MOST || rounds < 1 || rounds > 1u << 20 || g == MAP_FAILED ||
	    (ending ? rounds < n : strcmp(argv[1], "work") != 0)) {
		dprintf(2, "usage: manyprogs work PROGRAMS ROUNDS | kill PROGRAMS ALL\n");
		return 2;
	}
	if (ending)
		return kill_them(n, rounds);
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
	dprintf(1, "@@MP %lu programs, %lu rounds in %lu ms; a round: mean %lu us, longest %lu us, over 20 ms %lu\n",
	    started, r, ms, sum / (r != 0 ? r : 1), longest, slow);
	const int bad = g->bad != 0 || odd != 0 || !all || started != n * LIVES || ended != started;
	dprintf(1, "@@MP wrong %lu, ended oddly %lu\n@@MP work %lu %lu: %s\n", g->bad, odd, n, rounds,
	    bad ? "FAIL" : "PASS");
	return bad;
}
