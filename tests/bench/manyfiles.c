/*
 * manyfiles CASE PROGRAMS N: many programs at work on files, and one program beside them that does not touch a file. It
 * must not wait for them.
 *   calls PROGRAMS N   each program has a folder with one small file and does N times: stat, open, read 512 bytes,
 *                      close. These calls are short: what a switch costs for each of them shows here.
 *   own PROGRAMS N     each program makes N files in a folder of its own. For each: ask for the name (it must be
 *                      missing), make it, ask again in capitals where the folder does not tell them apart, give every
 *                      second one another name, and in the end remove all.
 *   same PROGRAMS N    the same, all programs in one folder. The time for a file must not grow with their number in the
 *                      folder: the rate of the first and of the last quarter of the files is printed.
 * The program beside them sleeps 1 ms, maps a page, writes it and unmaps it, again and again. Its longest round is what
 * a program feels while others wait for the disk.
 * Lines: "@@MF ..."; the last one has PASS or FAIL: a name that is there and was not found, or the other way round,
 * or a program that ended oddly. Times are only reported.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int unlink(const char *);
int rename(const char *, const char *);
int rmdir(const char *);
#define ENOENT 2
#define MOST 256ul
#define KINDS 4ul
enum { CALLS, OWN, SAME };
static struct {
	volatile uint64_t bad, go, ready, stop;
	uint64_t call_ns[KINDS], call_max[KINDS];       /* of "calls": stat, open, read, close */
	uint64_t first_us, last_us;                     /* of all programs: first and last quarter of the files */
	uint64_t rounds, longest_us, slow;              /* the program beside them */
} *g;
static char top[64];
static int folds;                                       /* the folder does not tell capitals apart */

static uint64_t now_ns(void)
{
	static struct mach_timebase_info tb;

	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom;
}

static void most(uint64_t *at, uint64_t v)
{
	uint64_t o = __atomic_load_n(at, __ATOMIC_RELAXED);

	while (o < v && !__atomic_compare_exchange_n(at, &o, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

static int there(const char *path)
{
	uint64_t st[32];                                /* struct stat has 144 bytes */

	if (stat(path, st) == 0)
		return 1;
	return errno == ENOENT ? 0 : -1;
}

static int make(const char *path)
{
	static const char b[512] = "manyfiles";
	const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	const int ok = fd >= 0 && write(fd, b, sizeof(b)) == (ssize_t)sizeof(b);

	return fd >= 0 && close(fd) == 0 && ok;
}

static void begin(void)
{
	__atomic_fetch_add(&g->ready, 1, __ATOMIC_RELAXED);
	while (g->go == 0)
		usleep(1000);
}

static void calls(size_t id, size_t n)
{
	uint64_t ns[KINDS] = { 0 }, max[KINDS] = { 0 }, t[KINDS + 1], bad = 0, st[32];
	char dir[96], path[128], b[512];

	(void)snprintf(dir, sizeof(dir), "%s/c%lu", top, id);
	(void)snprintf(path, sizeof(path), "%s/file", dir);
	bad += mkdir(dir, 0700) != 0 || !make(path);
	begin();
	for (size_t i = 0; i < n; i++) {
		t[0] = now_ns();
		bad += stat(path, st) != 0;
		t[1] = now_ns();
		const int fd = open(path, O_RDONLY);
		t[2] = now_ns();
		bad += fd < 0 || read(fd, b, sizeof(b)) != (ssize_t)sizeof(b) || b[0] != 'm';
		t[3] = now_ns();
		bad += close(fd) != 0;
		t[4] = now_ns();
		for (size_t k = 0; k < KINDS; k++) {
			ns[k] += t[k + 1] - t[k];
			max[k] = t[k + 1] - t[k] > max[k] ? t[k + 1] - t[k] : max[k];
		}
	}
	for (size_t k = 0; k < KINDS; k++) {
		__atomic_fetch_add(&g->call_ns[k], ns[k], __ATOMIC_RELAXED);
		most(&g->call_max[k], max[k]);
	}
	bad += unlink(path) != 0 || rmdir(dir) != 0;
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
}

static void files(size_t id, size_t n, int own)
{
	char dir[96], a[160], b[160], big[160];
	uint64_t bad = 0;

	(void)snprintf(dir, sizeof(dir), own ? "%s/o%lu" : "%s/all", top, id);
	if (own)
		bad += mkdir(dir, 0700) != 0;
	begin();
	uint64_t t0 = now_ns();
	for (size_t i = 0; i < n; i++) {
		(void)snprintf(a, sizeof(a), "%s/name-%lu-%lu", dir, id, i);
		(void)snprintf(big, sizeof(big), "%s/NAME-%lu-%lu", dir, id, i);
		(void)snprintf(b, sizeof(b), "%s/other-%lu-%lu", dir, id, i);
		bad += there(a) != 0;
		bad += !make(a);
		bad += there(folds ? big : a) != 1;
		if (i % 2 == 1)
			bad += rename(a, b) != 0 || there(a) != 0 || there(b) != 1;
		if (i + 1 == n / 4)
			__atomic_fetch_add(&g->first_us, (now_ns() - t0) / 1000, __ATOMIC_RELAXED);
		if (i + 1 == n - n / 4)
			t0 = now_ns();
	}
	__atomic_fetch_add(&g->last_us, (now_ns() - t0) / 1000, __ATOMIC_RELAXED);
	for (size_t i = 0; i < n; i++) {
		(void)snprintf(a, sizeof(a), "%s/%s-%lu-%lu", dir, i % 2 == 1 ? "other" : "name", id, i);
		bad += unlink(a) != 0 || there(a) != 0;
	}
	if (own)
		bad += rmdir(dir) != 0;
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
}

static void beside(void)
{
	while (g->go == 0)
		usleep(1000);
	while (g->stop == 0) {
		const uint64_t t0 = now_ns();

		usleep(1000);
		char *const p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED)
			_exit(20);
		*(volatile char *)p = 1;
		(void)munmap(p, 4096);
		const uint64_t us = (now_ns() - t0) / 1000;
		g->rounds++;
		g->longest_us = us > g->longest_us ? us : g->longest_us;
		g->slow += us > 20000;
	}
}

int main(int argc, char **argv)
{
	static const char *const name[] = { "calls", "own", "same" };
	const size_t n = argc == 4 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	const size_t each = argc == 4 ? (size_t)strtol(argv[3], NULL, 10) : 0;
	char all[96], low[96], high[96];
	size_t started = 0, kind = 0;
	uint64_t odd = 0;

	while (argc == 4 && kind < 3 && strcmp(argv[1], name[kind]) != 0)
		kind++;
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (kind > SAME || n < 1 || n > MOST || each < 4 || each > 1u << 20 || g == MAP_FAILED) {
		dprintf(2, "usage: manyfiles calls|own|same PROGRAMS N\n");
		return 2;
	}
	(void)snprintf(top, sizeof(top), "/private/var/tmp/manyfiles-%d", getpid());
	(void)snprintf(all, sizeof(all), "%s/all", top);
	(void)snprintf(low, sizeof(low), "%s/case", top);
	(void)snprintf(high, sizeof(high), "%s/CASE", top);
	if (mkdir(top, 0700) != 0 || mkdir(all, 0700) != 0 || !make(low)) {
		dprintf(1, "@@MF no folder\n@@MF %s %lu %lu: FAIL\n", argv[1], n, each);
		return 1;
	}
	folds = there(high) == 1;
	const pid_t other = fork();
	if (other == 0) {
		beside();
		_exit(0);
	}
	for (; started < n; started++) {
		const pid_t c = fork();
		if (c == 0) {
			if (kind == CALLS)
				calls(started, each);
			else
				files(started, each, kind == OWN);
			_exit(0);
		}
		if (c < 0)
			break;
	}
	while (g->ready < started)
		usleep(1000);
	const uint64_t t0 = now_ns();
	g->go = 1;
	for (size_t i = 0; i < started; i++) {
		int st = -1;
		pid_t c;
		do {
			c = waitpid(-1, &st, 0);
		} while (c == other && ++odd != 0);     /* the one beside them must not end yet */
		odd += c < 0 || st != 0;
	}
	const uint64_t ms = (now_ns() - t0) / 1000000;
	g->stop = 1;
	if (other > 0 && odd == 0) {
		int st = -1;
		odd += waitpid(other, &st, 0) != other || st != 0;
	}
	odd += unlink(low) != 0 || rmdir(all) != 0 || rmdir(top) != 0;
	const uint64_t total = (started != 0 ? started : 1) * each;
	if (kind == CALLS) {
		dprintf(1, "@@MF %lu rounds in %lu ms; ns mean/longest: stat %lu/%lu open %lu/%lu "
		    "read %lu/%lu close %lu/%lu\n",
		    total, ms, g->call_ns[0] / total, g->call_max[0], g->call_ns[1] / total, g->call_max[1],
		    g->call_ns[2] / total, g->call_max[2], g->call_ns[3] / total, g->call_max[3]);
	} else {
		dprintf(1, "@@MF %lu files in %lu ms; us for a file, as its program sees it: first quarter %lu, "
		    "last %lu; capitals %s\n", total, ms, g->first_us / (total / each * (each / 4)),
		    g->last_us / (total / each * (each / 4)), folds ? "are the same" : "differ");
	}
	dprintf(1, "@@MF beside them: %lu rounds, longest %lu us, over 20 ms %lu\n", g->rounds, g->longest_us, g->slow);
	const int bad = g->bad != 0 || odd != 0 || other < 0 || started != n || g->rounds == 0;
	dprintf(1, "@@MF wrong %lu, ended oddly %lu\n@@MF %s %lu %lu: %s\n", g->bad, odd, argv[1], n, each,
	    bad ? "FAIL" : "PASS");
	return bad;
}
