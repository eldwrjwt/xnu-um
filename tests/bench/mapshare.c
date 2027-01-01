/*
 * mapshare CASE PROGRAMS N: shared memory and mapped files of programs that start, work together and end, N times.
 *   rounds PROGRAMS N  each round makes 8 MiB of shared memory and two files of 8 MiB, one mapped shared and one mapped
 *                      private, and forks PROGRAMS children. Every page of the three belongs to one child. It writes
 *                      its pages, waits for the others and checks theirs: what was shared must be there, what was
 *                      private must not. Then every second child goes on writing its pages and is killed in the
 *                      middle of it, the others exit. The parent checks all pages, and the files with pread. In the
 *                      end the memory the kernel has for such mappings must be what it was after the second round.
 *   tight PROGRAMS N   the same while another program holds so much memory that only about 560 MiB are left at the
 *                      host: unused pages of files go and macOS warns its programs all the time. Needs um_room=1.
 *   cut PROGRAMS N     each child maps one file private and changes every page; the parent cuts the file in half and
 *                      makes it long again. Every change must be there afterwards, also in the half that was cut off.
 *                      The cut may say EAGAIN; it must work in the end.
 *   storm PROGRAMS N   PROGRAMS programs that know nothing of each other, N times each: memory that was private and
 *                      written becomes shared with three children, which check it, write pages of their own and share it
 *                      on with a child; some are killed at any moment, others end while the rest unmaps. Another program asks for
 *                      the memory figures of them all without a pause. What is left must be right.
 *   refuse PROGRAMS N  storm, and the kernel refuses two of three objects when it is about to take them over. Needs a
 *                      test kernel (XNU_UM_TESTS=1); fails if no refused object was mapped by several programs.
 * Lines: "@@MS ..."; the last one has PASS or FAIL. Times are only reported. The memory check needs a test kernel
 * (machdep.um.shm, machdep.um.fs_check) and counts only what these switches have on.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int unlink(const char *);
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int minherit(void *, size_t, int);
int proc_pid_rusage(int, int, void *);
#define INHERIT_SHARE 0
#define PG 512ul                        /* words of a page */
#define PAGES 2048ul                    /* of each of the three */
#define BYTES (PAGES * PG * 8)
#define MOST 128ul
#define E_AGAIN 35
#define SLACK_KB 1024                   /* other programs of the guest have such memory too */
static struct {
	volatile uint64_t ready, checked, bad, end, done;
	volatile uint64_t turns[MOST];
} *g;
static char text[16384];

static uint64_t now_us(void)
{
	static struct mach_timebase_info tb;

	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

/* the number behind tag in a report of the kernel, -1: not there */
static long figure(const char *name, const char *tag)
{
	size_t n = sizeof(text) - 1;
	int e;

	/* one reader at a time: the kernel says EBUSY to the others */
	for (int i = 0; (e = sysctlbyname(name, text, &n, NULL, 0)) != 0 && i < 200; i++) {
		usleep(500);
		n = sizeof(text) - 1;
	}
	if (e != 0)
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

static void wait_for(volatile uint64_t *v, uint64_t n)
{
	while (__atomic_load_n(v, __ATOMIC_ACQUIRE) < n)
		usleep(200);
}

static void add(volatile uint64_t *v, uint64_t n)
{
	if (n != 0)
		__atomic_fetch_add(v, n, __ATOMIC_ACQ_REL);
}

static uint64_t mark(size_t kind, size_t round, size_t page)
{
	return (kind + 1) << 60 | (uint64_t)round << 32 | page;
}

static int new_file(const char *name, size_t round)
{
	static uint64_t b[64 * PG];
	const int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);

	for (size_t p = 0; fd >= 0 && p < PAGES; p += 64) {
		for (size_t i = 0; i < 64 * PG; i++)
			b[i] = mark(3, round, p + i / PG);
		if (pwrite(fd, b, sizeof(b), (off_t)(p * PG * 8)) != (ssize_t)sizeof(b))
			return -1;
	}
	return fd;
}

static uint64_t *map(int fd, int flags)
{
	return mmap(NULL, BYTES, PROT_READ | PROT_WRITE, fd < 0 ? flags | MAP_ANON : flags, fd, 0);
}

/* the first and the last word of a page */
static void put(uint64_t *at, uint64_t v)
{
	at[0] = v;
	at[PG - 1] = ~v;
}

static uint64_t wrong(const uint64_t *at, uint64_t v)
{
	return at[0] != v || at[PG - 1] != ~v;
}

static void child(size_t me, size_t n, size_t round, uint64_t *s, uint64_t *f, uint64_t *p)
{
	uint64_t bad = 0;

	for (size_t k = me; k < PAGES; k += n) {
		put(s + k * PG, mark(0, round, k));
		put(f + k * PG, mark(1, round, k));
		put(p + k * PG, mark(2, round, k));
	}
	add(&g->ready, 1);
	wait_for(&g->ready, n);
	for (size_t k = 0; k < PAGES; k++) {
		bad += wrong(s + k * PG, mark(0, round, k));
		bad += wrong(f + k * PG, mark(1, round, k));
		bad += k % n == me ? wrong(p + k * PG, mark(2, round, k)) : p[k * PG] != mark(3, round, k);
	}
	add(&g->bad, bad);
	add(&g->checked, 1);
	while (me % 2 != 0)                     /* until it is killed */
		for (size_t k = me; k < PAGES; k += n, g->turns[me]++) {
			put(s + k * PG, mark(0, round, k));
			put(f + k * PG, mark(1, round, k));
			put(p + k * PG, mark(2, round, k));
		}
	_exit(0);
}

static uint64_t one(size_t n, size_t round)
{
	static const char fn[] = "/private/var/tmp/mapshare.f", pn[] = "/private/var/tmp/mapshare.p";
	static uint64_t b[PG];
	pid_t pid[MOST];
	uint64_t bad = 0;
	const int fd = new_file(fn, round), pd = new_file(pn, round);
	uint64_t *const s = map(-1, MAP_SHARED), *const f = map(fd, MAP_SHARED), *const p = map(pd, MAP_PRIVATE);

	if (fd < 0 || pd < 0 || (void *)s == MAP_FAILED || (void *)f == MAP_FAILED || (void *)p == MAP_FAILED) {
		dprintf(1, "@@MS no memory or no file: %s\n", strerror(errno));
		return 1;
	}
	g->ready = g->checked = g->bad = 0;
	for (size_t i = 0; i < n; i++) {
		g->turns[i] = 0;
		pid[i] = fork();
		if (pid[i] == 0)
			child(i, n, round, s, f, p);
		if (pid[i] < 0) {
			dprintf(1, "@@MS fork: %s\n", strerror(errno));
			_exit(1);
		}
	}
	wait_for(&g->checked, n);
	for (size_t i = 0; i < n; i++) {
		int st = -1;
		if (i % 2 != 0) {
			wait_for(&g->turns[i], 1);
			(void)kill(pid[i], SIGKILL);
		}
		bad += waitpid(pid[i], &st, 0) != pid[i] || (i % 2 != 0 ? (st & 0177) != SIGKILL : st != 0);
	}
	bad += g->bad;
	for (size_t k = 0; k < PAGES; k++) {    /* a killed child only wrote the same words again */
		bad += wrong(s + k * PG, mark(0, round, k)) + wrong(f + k * PG, mark(1, round, k));
		bad += p[k * PG] != mark(3, round, k);
		bad += pread(fd, b, sizeof(b), (off_t)(k * PG * 8)) != (ssize_t)sizeof(b) || wrong(b, mark(1, round, k)) ||
		    b[1] != mark(3, round, k);
		bad += pread(pd, b, sizeof(b), (off_t)(k * PG * 8)) != (ssize_t)sizeof(b) || b[0] != mark(3, round, k);
	}
	(void)munmap(s, BYTES);
	(void)munmap(f, BYTES);
	(void)munmap(p, BYTES);
	(void)close(fd);
	(void)close(pd);
	(void)unlink(fn);
	(void)unlink(pn);
	return bad;
}

/* a figure of the whole system, once no program that starts or ends has changed it for 6 s; at most a minute */
static long steady(const char *name, const char *tag, int shift)
{
	long was = -1, v = figure(name, tag);

	for (int i = 0, same = 0; i < 30 && same < 3; i++) {
		was = v;
		usleep(2000000);
		v = figure(name, tag);
		same = v >> shift == was >> shift ? same + 1 : 0;
	}
	return v;
}

static uint64_t rounds(size_t n, size_t times, int tight)
{
	static const char *const what[4] = { "shared_kb", "ranges", "shared_maps", "own_mb" };
	long v[4][2];
	uint64_t bad = 0, sum = 0, longest = 0;

	if (!tight)
		(void)steady("machdep.um.hosted", "@@US used:", 21);
	for (size_t r = 0; r < times; r++) {
		const uint64_t t = now_us(), b = one(n, r);
		const uint64_t d = now_us() - t;
		sum += d;
		longest = d > longest ? d : longest;
		bad += b;
		if (b != 0)
			dprintf(1, "@@MS round %lu: wrong %lu\n", r, b);
		if (r != 1 && r != times - 1)
			continue;
		usleep(3000000);                /* what ended is given back beside the programs */
		const int i = r != 1;
		v[0][i] = figure("machdep.um.shm", " present_kb:");
		v[1][i] = figure("machdep.um.fs_check", " ranges ");
		v[2][i] = figure("machdep.um.shm", " maps:");
		v[3][i] = figure("machdep.um.hosted", "@@US used:");
		v[3][i] = v[3][i] < 0 ? -1 : v[3][i] >> 20;
	}
	for (int k = 0; k < 4; k++)
		dprintf(1, "@@MS memory %s: after round 2 %ld, at the end %ld\n", what[k], v[k][0], v[k][1]);
	/* one object of each round that stays would be 8 MiB a round */
	if (times > 2 && (v[0][1] - v[0][0] > SLACK_KB || v[1][1] - v[1][0] > 8 || (!tight && v[3][1] - v[3][0] > 16))) {
		dprintf(1, "@@MS memory GREW\n");
		bad++;
	}
	dprintf(1, "@@MS rounds: mean %lu us, longest %lu us, wrong %lu\n", sum / times, longest, bad);
	return bad;
}

static long left_mb(void)
{
	return figure("machdep.um.hosted_room", " now_mb:");
}

static uint64_t tight(size_t n, size_t times)
{
	const size_t step = 16u << 20;
	long low = 1 << 30;
	int st = -1;

	if (left_mb() <= 0) {
		dprintf(1, "@@MS tight: needs um_room=1\n");
		return 1;
	}
	g->end = 0;
	const pid_t c = fork();
	if (c == 0) {
		while (g->end == 0) {
			if (left_mb() > 560) {
				uint64_t *const p = mmap(NULL, step, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
				for (size_t i = 0; (void *)p != MAP_FAILED && i < step / 8; i += PG)
					p[i] = 1;
			}
			usleep(20000);
		}
		_exit(7);
	}
	for (int i = 0; i < 3000 && (low = left_mb()) > 640; i++)
		usleep(20000);
	uint64_t bad = c < 0 || low > 640;
	dprintf(1, "@@MS tight: %ld MiB left at the start\n", low);
	bad += rounds(n, times, 1);
	low = left_mb();
	g->end = 1;
	bad += waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7;
	dprintf(1, "@@MS tight: %ld MiB left at the end, the other program %s\n", low, WIFEXITED(st) ? "lived" : "was ENDED");
	return bad;
}

static uint64_t cut(size_t n, size_t times)
{
	static const char name[] = "/private/var/tmp/mapshare.c";
	uint64_t bad = 0, again = 0, never = 0;

	for (size_t r = 0; r < times; r++) {
		const int fd = new_file(name, r);
		pid_t pid[MOST];
		uint64_t tries = 0;

		if (fd < 0)
			return 1;
		g->ready = g->bad = g->end = 0;
		for (size_t i = 0; i < n; i++) {
			pid[i] = fork();
			if (pid[i] < 0)
				_exit(1);
			if (pid[i] != 0)
				continue;
			uint64_t *const p = map(fd, MAP_PRIVATE), w = (i + 1) << 56;
			uint64_t b = (void *)p == MAP_FAILED;
			for (size_t k = 0; b == 0 && k < PAGES; k++)
				put(p + k * PG, mark(2, r, k) ^ w);
			add(&g->ready, 1);
			wait_for(&g->end, 1);
			for (size_t k = 0; (void *)p != MAP_FAILED && k < PAGES; k++)
				b += wrong(p + k * PG, mark(2, r, k) ^ w);
			add(&g->bad, b);
			_exit(0);
		}
		wait_for(&g->ready, n);
		while (ftruncate(fd, BYTES / 2) != 0) {
			if (errno != E_AGAIN || ++tries == 500) {
				never++;
				break;
			}
			usleep(2000);
		}
		again += tries;
		bad += ftruncate(fd, BYTES) != 0;
		g->end = 1;
		for (size_t i = 0; i < n; i++) {
			int st = -1;
			bad += waitpid(pid[i], &st, 0) != pid[i] || st != 0;
		}
		bad += g->bad;
		(void)close(fd);
		(void)unlink(name);
	}
	dprintf(1, "@@MS cut: wrong %lu, EAGAIN %lu times, never cut %lu\n", bad, again, never);
	return bad + never;
}

#define ST_PAGES 96ul
#define KIDS 3ul
/* each word is the old or the new one: a child can be between the two of a page, or was killed there */
static uint64_t st_odd(const uint64_t *at, size_t round, size_t k)
{
	const uint64_t o = mark(0, round, k), w = mark(1, round, k), a = at[0], z = ~at[PG - 1];

	return (a != o && a != w) || (z != o && z != w);
}

/* page 0 is the parent's, k % (KIDS + 1) == kid + 1 is that child's */
static uint64_t st_child(uint64_t *p, size_t kid, size_t round)
{
	uint64_t bad = 0;

	for (size_t k = 0; k < ST_PAGES; k++)   /* another child may have written its own by now */
		bad += k % (KIDS + 1) == 0 || k % (KIDS + 1) == kid + 1 ? wrong(p + k * PG, mark(0, round, k)) :
		    st_odd(p + k * PG, round, k);
	for (size_t k = kid + 1; k < ST_PAGES; k += KIDS + 1)
		put(p + k * PG, mark(1, round, k));
	return bad;
}

static uint64_t st_round(size_t me, size_t round)
{
	uint64_t *const p = mmap(NULL, ST_PAGES * PG * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	pid_t pid[KIDS];
	uint64_t bad = 0;

	if ((void *)p == MAP_FAILED)
		return 1;
	for (size_t k = 0; k < ST_PAGES; k++)
		put(p + k * PG, mark(0, round, k));
	if (minherit(p, ST_PAGES * PG * 8, INHERIT_SHARE) != 0)
		return 1;
	for (size_t i = 0; i < KIDS; i++) {
		pid[i] = fork();
		if (pid[i] < 0)
			return bad + 1;
		if (pid[i] != 0)
			continue;
		const uint64_t b = st_child(p, i, round);
		const pid_t c = (round + i) % 2 == 0 ? fork() : -1;
		if (c == 0) {
			add(&g->bad, wrong(p, mark(0, round, 0)));
			_exit(0);                       /* often after its parent */
		}
		if ((round + i) % 3 == 0)
			(void)munmap(p + PG * (ST_PAGES / 2), ST_PAGES / 2 * PG * 8);
		_exit(b != 0);
	}
	const size_t victim = (round + me) % (2 * KIDS);        /* in every second round nobody */
	if (victim < KIDS) {
		usleep((unsigned int)((round * 37 + me * 101) % 900));
		(void)kill(pid[victim], SIGKILL);
	}
	for (size_t i = 0; i < KIDS; i++) {
		int st = -1;
		bad += waitpid(pid[i], &st, 0) != pid[i] || (st != 0 && !(i == victim && (st & 0177) == SIGKILL));
	}
	for (size_t k = 0; k < ST_PAGES; k++) {
		const size_t kid = k % (KIDS + 1);
		const uint64_t old = wrong(p + k * PG, mark(0, round, k)), new = wrong(p + k * PG, mark(1, round, k));
		bad += kid == 0 ? old : kid - 1 == victim ? st_odd(p + k * PG, round, k) : new;
	}
	(void)munmap(p, ST_PAGES * PG * 8);
	return bad;
}

/* how many were refused so far; nth >= 0: refuse all but one of nth from now on */
static long refused(int nth)
{
	uint64_t v = 0;
	size_t len = sizeof(v);

	return sysctlbyname("machdep.um.shm_refuse", &v, &len, nth < 0 ? NULL : &nth, nth < 0 ? 0 : sizeof(nth)) ? -1 : (long)v;
}

static uint64_t storm(size_t n, size_t times, int nth)
{
	static uint64_t ru[64];
	pid_t pid[MOST];
	uint64_t bad = 0, asked = 0;
	const long m0 = steady("machdep.um.shm", " live:", 0), r0 = nth ? refused(nth) : 0;
	const uint64_t t = now_us();
	uint64_t said = t;

	g->bad = g->end = g->ready = g->done = 0;
	for (size_t i = 0; i < n; i++) {
		pid[i] = fork();
		if (pid[i] < 0)
			_exit(1);
		if (pid[i] == 0) {
			uint64_t b = 0;
			for (size_t r = 0; r < times; r++) {
				b += st_round(i, r);
				add(&g->done, 1);
			}
			add(&g->bad, b);
			add(&g->ready, 1);
			_exit(0);
		}
	}
	for (size_t i = 0; __atomic_load_n(&g->ready, __ATOMIC_ACQUIRE) < n; i++) {
		if (i % 64 == 0 && now_us() - said > 10000000) {
			said = now_us();
			dprintf(1, "@@MS storm: %lu of %lu rounds after %lu s\n", g->done, n * times, (said - t) / 1000000);
		}
		if (i % 64 == 0 && now_us() - t > 240000000) {
			dprintf(1, "@@MS storm: %lu of %lu programs ready after 240 s\n", g->ready, n);
			for (size_t k = 0; k < n; k++)
				(void)kill(pid[k], SIGKILL);
			break;
		}
		asked += proc_pid_rusage(pid[i % n], 0, ru) == 0;       /* has the footprint: the kernel settles first */
		if (i % 64 == 63)
			usleep(100);
	}
	for (size_t i = 0; i < n; i++) {
		int st = -1;
		bad += waitpid(pid[i], &st, 0) != pid[i] || st != 0;
	}
	bad += g->bad;
	const long r1 = nth ? refused(0) : 0;
	usleep(3000000);
	const long m1 = figure("machdep.um.shm", " live:");
	dprintf(1, "@@MS storm: wrong %lu, figures read %lu times, shared objects %ld then %ld\n", bad, asked, m0, m1);
	if (nth)
		dprintf(1, "@@MS refuse: %ld objects of several programs refused\n", r1 - r0);
	return bad + (m1 - m0 > 16) + (nth && (r0 < 0 || r1 <= r0));
}

int main(int argc, char **argv)
{
	const size_t n = argc == 4 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	const size_t times = argc == 4 ? (size_t)strtol(argv[3], NULL, 10) : 0;
	const int c = argc == 4 && strcmp(argv[1], "cut") == 0, ti = argc == 4 && strcmp(argv[1], "tight") == 0;
	const int re = argc == 4 && strcmp(argv[1], "refuse") == 0, so = re || (argc == 4 && strcmp(argv[1], "storm") == 0);

	if (n < 1 || n > MOST || times < 2 || times > 4096 || (!c && !ti && !so && strcmp(argv[1], "rounds") != 0)) {
		dprintf(2, "usage: mapshare rounds | tight | cut | storm | refuse, then PROGRAMS N\n");
		return 2;
	}
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if ((void *)g == MAP_FAILED)
		return 3;
	const uint64_t t = now_us();
	const uint64_t bad = c ? cut(n, times) : ti ? tight(n, times) : so ? storm(n, times, re ? 3 : 0) : rounds(n, times, 0);
	dprintf(1, "@@MS %s %lu %lu: %s %lu ms\n", argv[1], n, times, bad ? "FAIL" : "PASS", (now_us() - t) / 1000);
	return bad != 0;
}
