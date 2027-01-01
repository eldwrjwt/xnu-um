/*
 * manymaps CASE N: programs that need more mappings in Linux than it allows a process (vm.max_map_count, 65530 unless
 * changed).
 *   copies N    N pages of shared memory, written in a scattered order, so that each lies somewhere else in guest RAM.
 *               Then four threads and a child write and check all of them. Nothing may be lost, and nothing ends.
 *   rights N    N pages of private memory: every other page read-only, then all writable again, then every third one
 *               unmapped. What stays must have its content.
 *   pieces N    a child does "rights" with so many pages that its memory alone is over the limit: XNU may end it
 *               (SIGKILL), or it finishes. This program and the guest go on.
 *   change N    two threads go over N scattered pages of shared memory again and again, so that mappings are given back
 *               all the time. Two others take a page of shared memory, give it back, and take private memory, mostly at
 *               the same address: what they write there must stay until they unmap it.
 *   limit N     like change, but with a fixed amount of work and N mappings for certain: every other page of the shared
 *               memory is read-only, so no two neighbours can be one mapping, however guest RAM was handed out. Two
 *               threads go over all pages three times. With N well over the limit (80000), the host must give mappings
 *               back in each pass; it says so in its log ("near Linux's limit of mappings").
 *   race N      N rounds each: three threads map, fill, check and unmap ranges side by side; one puts new memory over
 *               its own range at a fixed address; one forks children that check what they got and map memory
 *               themselves, one in ten of them under a size limit that must refuse it; one frees 32 MiB and reads its
 *               footprint, which must fall within two seconds. At the end it must be what it was at the start.
 *   files N     N pages of a file that um_fs leaves to XNU (its first word is that of a fat Mach-O file). The file is
 *               mapped again and again, and every other page may not be touched: each page between two of these is a
 *               mapping of its own for certain. Beside it a plain file, which belongs to Linux with um_fs=1, is mapped
 *               shared and changed. Both must be right all the time, and the plain file when it is read, too. Needs a
 *               test kernel and um_fs=1: FAIL when the kernel does not say that only the plain file had a range of
 *               Linux.
 * Lines: "@@ML ..."; the last one of a case has PASS or FAIL.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int mprotect(void *, size_t, int);
int proc_pid_rusage(int, int, void *);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int setrlimit(int, const uint64_t *);
#define MAP_FIXED 0x10
#define RLIMIT_AS 5
#define PROT_NONE 0
int unlink(const char *);
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
#define PG 512ul                        /* words of a page */
static struct { volatile uint64_t bad, stop, turns, same, passes, late, late_us; } *g;
static uint64_t *m;
static size_t n;

static uint64_t now_us(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

static size_t gcd(size_t a, size_t b)
{
	while (b != 0) {
		const size_t t = a % b;
		a = b;
		b = t;
	}
	return a;
}

static size_t far_step(void)            /* i * step % n visits every page, neighbours far apart */
{
	size_t s = n / 3 * 2 + 1;
	while (gcd(s, n) != 1)
		s++;
	return s;
}

/* thread k of 5 owns word k + 1 of each page; word 0 stays */
static void *work(void *arg)
{
	const size_t k = (size_t)arg, s = far_step();
	uint64_t bad = 0;

	for (uint64_t r = 1; r <= 3; r++)
		for (size_t i = 0, j = k * (n / 5); i < n; i++, j = (j + s) % n) {
			uint64_t *const p = m + j * PG;
			bad += p[0] != ~j || p[k + 1] != (r == 1 ? 0 : j * 8 + r - 1);
			p[k + 1] = j * 8 + r;
		}
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
	return arg;
}

static int copies(void)
{
	const size_t s = far_step();
	pthread_t th[4];
	int st = -1;
	const uint64_t t0 = now_us();

	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	for (size_t i = 0, j = 0; i < n; i++, j = (j + s) % n)
		m[j * PG] = ~j;
	const uint64_t t1 = now_us();
	const pid_t c = fork();
	if (c == 0) {
		(void)work((void *)4);
		_exit(0);
	}
	for (size_t k = 0; k < 4; k++)
		if (pthread_create(&th[k], NULL, work, (void *)k) != 0)
			return 1;
	for (int k = 0; k < 4; k++)
		(void)pthread_join(th[k], NULL);
	const int w = c < 0 || waitpid(c, &st, 0) != c || st != 0;
	dprintf(1, "@@ML copies: written in %lu ms, checked in %lu ms, wrong %lu, child %d\n", (t1 - t0) / 1000,
	    (now_us() - t1) / 1000, g->bad, st);
	(void)munmap(m, n * PG * 8);
	return w || g->bad != 0;
}

static void *walk(void *arg)
{
	const size_t s = far_step();
	uint64_t bad = 0;

	for (size_t j = (size_t)arg * (n / 2); g->stop == 0; __atomic_fetch_add(&g->passes, 1, __ATOMIC_RELAXED))
		for (size_t i = 0; i < n && g->stop == 0; i++, j = (j + s) % n)
			bad += m[j * PG] != ~j;
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
	return arg;
}

static void *swap(void *arg)
{
	const size_t sz = 4 * PG * 8;
	uint64_t bad = 0, same = 0, k = 1;

	for (; g->stop == 0; k++) {
		uint64_t *const a = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
		if (a == MAP_FAILED)
			_exit(20);
		for (size_t i = 0; i < 4; i++)
			a[i * PG] = 1;
		(void)munmap(a, sz);
		uint64_t *const b = mmap(a, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (b == MAP_FAILED)
			_exit(20);
		same += a == b;
		for (size_t i = 0; i < 4; i++) {
			bad += b[i * PG] != 0;
			b[i * PG] = k + i;
		}
		if (k % 16 == 0)
			usleep(200);
		for (size_t i = 0; i < 4; i++)
			bad += b[i * PG] != k + i;
		(void)munmap(b, sz);
	}
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->same, same, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->turns, k - 1, __ATOMIC_RELAXED);
	return arg;
}

static int change(void)
{
	const size_t s = far_step();
	pthread_t th[4];

	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	for (size_t i = 0, j = 0; i < n; i++, j = (j + s) % n)
		m[j * PG] = ~j;
	for (size_t k = 0; k < 4; k++)
		if (pthread_create(&th[k], NULL, k < 2 ? walk : swap, (void *)(k % 2)) != 0)
			return 1;
	for (int i = 0; i < 20; i++)
		usleep(1000000);
	g->stop = 1;
	for (int k = 0; k < 4; k++)
		(void)pthread_join(th[k], NULL);
	dprintf(1, "@@ML change: %lu turns, %lu at the same address, %lu passes, wrong %lu\n", g->turns, g->same, g->passes,
	    g->bad);
	(void)munmap(m, n * PG * 8);
	return g->bad != 0 || g->same < g->turns / 10 || g->passes < 4;
}

/* thread k of 2: even pages are read, odd ones also written, in word k + 1 */
static void *round_trip(void *arg)
{
	const size_t k = (size_t)arg, s = far_step();
	uint64_t bad = 0;

	for (uint64_t r = 1; r <= 3; r++) {
		for (size_t i = 0, j = k * (n / 2); i < n; i++, j = (j + s) % n) {
			uint64_t *const p = m + j * PG;
			bad += p[0] != ~j || p[k + 1] != (j % 2 == 0 || r == 1 ? 0 : j * 8 + r - 1);
			if (j % 2 != 0)
				p[k + 1] = j * 8 + r;
		}
		__atomic_fetch_add(&g->passes, 1, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
	return arg;
}

static int limit(void)
{
	pthread_t th[4];
	uint64_t bad = 0;
	int st = -1;

	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	const pid_t c = fork();         /* a child writes the pages: this process has no mapping of them yet */
	if (c == 0) {
		for (size_t i = 0; i < n; i++)
			m[i * PG] = ~i;
		_exit(0);
	}
	if (c < 0 || waitpid(c, &st, 0) != c || st != 0)
		return 1;
	for (size_t i = 0; i < n; i += 2)
		if (mprotect(m + i * PG, PG * 8, PROT_READ) != 0)
			return 1;
	const uint64_t t0 = now_us();
	for (size_t k = 0; k < 4; k++)
		if (pthread_create(&th[k], NULL, k < 2 ? round_trip : swap, (void *)(k % 2)) != 0)
			return 1;
	for (int k = 0; k < 2; k++)
		(void)pthread_join(th[k], NULL);
	g->stop = 1;
	for (int k = 2; k < 4; k++)
		(void)pthread_join(th[k], NULL);
	for (size_t i = 0; i < n; i++) {
		const uint64_t *const p = m + i * PG;
		const uint64_t want = i % 2 != 0 ? i * 8 + 3 : 0;
		bad += p[0] != ~i || p[1] != want || p[2] != want;
	}
	dprintf(1, "@@ML limit: %lu passes in %lu ms, %lu turns, %lu at the same address, wrong %lu, at the end %lu\n",
	    g->passes, (now_us() - t0) / 1000, g->turns, g->same, g->bad, bad);
	(void)munmap(m, n * PG * 8);
	return g->bad != 0 || bad != 0 || g->passes != 6 || g->turns == 0;
}

#define HELD 256ul                      /* pages that only change before the threads start */
static uint64_t *new_pages(void *at, size_t pages)
{
	return mmap(at, pages * PG * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | (at != NULL ? MAP_FIXED : 0), -1, 0);
}

/* new memory reads as zero, and keeps what is written */
static uint64_t fill(uint64_t *a, size_t pages, uint64_t v)
{
	uint64_t bad = 0;

	for (size_t i = 0; i < pages; i++) {
		bad += a[i * PG] != 0 || a[i * PG + 511] != 0;
		a[i * PG] = v + i;
	}
	for (size_t i = 0; i < pages; i++)
		bad += a[i * PG] != v + i;
	return bad;
}

static void *beside(void *arg)
{
	uint64_t bad = 0;

	for (size_t r = 0; r < n; r++) {
		uint64_t *const a = new_pages(NULL, 16);
		if (a == MAP_FAILED)
			_exit(21);
		bad += fill(a, 16, r << 8);
		(void)munmap(a + 8 * PG, 8 * PG * 8);
		usleep(r % 64 == 0);
		for (size_t i = 0; i < 8; i++)
			bad += a[i * PG] != (r << 8) + i;
		(void)munmap(a, 8 * PG * 8);
	}
	__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
	return arg;
}

static void *over(void *arg)
{
	uint64_t *const a = new_pages(NULL, 32), bad = 0;

	for (size_t r = 0; r < n && a != MAP_FAILED; r++) {
		if (new_pages(a + r % 3 * 8 * PG, 16) == MAP_FAILED)
			_exit(22);
		bad += fill(a + r % 3 * 8 * PG, 16, ~r << 8);
	}
	__atomic_fetch_add(&g->bad, bad + (a == MAP_FAILED), __ATOMIC_RELAXED);
	return arg;
}

static int child(size_t r)
{
	uint64_t lim[2] = { 0, ~0ul >> 1 };
	uint64_t bad = 0;

	for (size_t i = 0; i < HELD; i++)
		bad += m[i * PG] != ~i;
	if (r % 10 == 0) {
		uint64_t no = 0, yes = 1ul << 48;       /* the lowest limit XNU takes is what is mapped now */
		while (yes - no > 4096) {
			lim[0] = no + (yes - no) / 2;
			if (setrlimit(RLIMIT_AS, lim) == 0)
				yes = lim[0];
			else
				no = lim[0];
		}
		lim[0] = yes;
		bad += setrlimit(RLIMIT_AS, lim) != 0;
		for (int i = 0; i < 20; i++)
			bad += new_pages(NULL, 16) != MAP_FAILED;
		lim[0] = lim[1];
		bad += setrlimit(RLIMIT_AS, lim) != 0;
	}
	for (int i = 0; i < 20; i++) {
		uint64_t *const a = new_pages(NULL, 16);
		bad += a == MAP_FAILED || fill(a, 16, r) != 0;
	}
	return bad != 0;
}

static void *forks(void *arg)
{
	for (size_t r = 0; r < n / 50; r++) {
		int st = -1;
		const pid_t c = fork();
		if (c == 0)
			_exit(child(r));
		if (c < 0 || waitpid(c, &st, 0) != c || st != 0)
			__atomic_fetch_add(&g->turns, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&g->passes, 1, __ATOMIC_RELAXED);
	}
	return arg;
}

static uint64_t footprint(void)
{
	static uint64_t b[64];         /* one thread calls this; no call of bzero, which the stand-in library does not have */

	return proc_pid_rusage(getpid(), 1, b) == 0 ? b[9] : 0;         /* struct rusage_info_v1: ri_phys_footprint */
}

/* only a test kernel has this: what of this process's memory Linux holds, and what is on its way to XNU */
static void books(const char *when)
{
	static char b[4096];
	size_t len = sizeof(b) - 1;

	if (sysctlbyname("machdep.um.hosted_me", b, &len, NULL, 0) == 0)
		dprintf(1, "@@ML race: %s: %s\n", when, b);
}

static void *reads(void *arg)
{
	const uint64_t sz = 32ul << 20;

	for (size_t r = 0; r < n / 50; r++) {
		uint64_t *const a = new_pages(NULL, sz / 4096);
		if (a == MAP_FAILED)
			_exit(23);
		const uint64_t bad = fill(a, sz / 4096, r), f = footprint();
		(void)munmap(a, sz);
		const uint64_t f2 = footprint();
		__atomic_fetch_add(&g->bad, bad, __ATOMIC_RELAXED);
		/* the others have under 1 MiB */
		/*
		 * A fork beside can be moving this range while it is unmapped. What it has moved stays in use until the fork
		 * has ended, so the figure may fall later, but it has to fall.
		 */
		const uint64_t t0 = now_us();
		uint64_t f3 = f2, us = 0;
		if (f3 + sz / 8 * 7 > f)
			books("too much after the unmap");
		while (f3 + sz / 8 * 7 > f && us < 2000000) {
			usleep(1000);
			f3 = footprint();
			us = now_us() - t0;
		}
		if (us != 0)
			books("later");
		g->late += us != 0;
		g->late_us = us > g->late_us ? us : g->late_us;
		if (f < sz || f3 + sz / 8 * 7 > f) {
			dprintf(1, "@@ML race: footprint %lu KiB with %lu KiB in use, %lu KiB after, %lu KiB in the end\n",
			    f >> 10, sz >> 10, f2 >> 10, f3 >> 10);
			__atomic_fetch_add(&g->same, 1, __ATOMIC_RELAXED);
		}
	}
	return arg;
}

static int race(void)
{
	static void *(*const fn[6])(void *) = { beside, beside, beside, over, forks, reads };
	pthread_t th[6];
	const uint64_t t0 = now_us();

	m = new_pages(NULL, HELD);
	if (m == MAP_FAILED)
		return 1;
	for (size_t i = 0; i < HELD; i++)
		m[i * PG] = ~i;
	const uint64_t f0 = footprint();
	for (int k = 0; k < 6; k++)
		if (pthread_create(&th[k], NULL, fn[k], NULL) != 0)
			return 1;
	for (int k = 0; k < 6; k++)
		(void)pthread_join(th[k], NULL);
	/* nothing may stay behind; the stacks of the threads and what "over" had is less than 2 MiB */
	usleep(100000);
	const uint64_t f1 = footprint();
	g->same += f1 > f0 + (2ul << 20);
	books("at the end");
	dprintf(1, "@@ML race: footprint %lu KiB before, %lu KiB at the end; fell late %lu times, longest %lu us\n",
	    f0 >> 10, f1 >> 10, g->late, g->late_us);
	dprintf(1, "@@ML race: %lu ms, %lu forks, children wrong %lu, wrong %lu, footprint wrong %lu\n",
	    (now_us() - t0) / 1000, g->passes, g->turns, g->bad, g->same);
	return g->bad != 0 || g->turns != 0 || g->same != 0 || g->passes != n / 50;
}

static int rights(void)
{
	uint64_t bad = 0;
	const uint64_t t0 = now_us();

	m = mmap(NULL, n * PG * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (m == MAP_FAILED)
		return 1;
	for (size_t i = 0; i < n; i++)
		m[i * PG] = ~i;
	for (size_t i = 0; i < n; i += 2)
		bad += mprotect(m + i * PG, PG * 8, PROT_READ) != 0;
	for (size_t i = 0; i < n; i++)
		bad += m[i * PG] != ~i;
	for (size_t i = 1; i < n; i += 2)
		m[i * PG + 1] = i;
	const uint64_t t1 = now_us();
	for (size_t i = 0; i < n; i += 2)
		bad += mprotect(m + i * PG, PG * 8, PROT_READ | PROT_WRITE) != 0;
	for (size_t i = 0; i < n; i += 3)
		bad += munmap(m + i * PG, PG * 8) != 0;
	for (size_t i = 0; i < n; i++) {
		if (i % 3 != 0) {
			bad += m[i * PG] != ~i || m[i * PG + 1] != (i % 2 != 0 ? i : 0);
			m[i * PG + 2] = i;
		}
	}
	dprintf(1, "@@ML rights: %lu ms, then %lu ms, wrong %lu\n", (t1 - t0) / 1000, (now_us() - t1) / 1000, bad);
	(void)munmap(m, n * PG * 8);
	return bad != 0;
}

/* how many ranges of this file have belonged to Linux; -1: the kernel does not say */
static long ranges(int fd)
{
	uint64_t v = 0;
	size_t z = sizeof(v);

	return sysctlbyname("machdep.um.fs_file", &v, &z, &fd, sizeof(fd)) == 0 ? (long)(v >> 32) : -1;
}

static int newfile(const char *name, size_t pages, uint64_t first)
{
	(void)unlink(name);
	const int fd = open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
	for (size_t i = 0; fd >= 0 && i < pages; i++) {
		const uint64_t v[2] = { i == 0 ? first : 0, ~i };
		if (pwrite(fd, v, 16, (off_t)(i * PG * 8)) != 16)
			return -1;
	}
	return fd >= 0 && ftruncate(fd, (off_t)(pages * PG * 8)) == 0 ? fd : -1;
}

static int files(void)
{
	const size_t fp = 8192, pp = 64;        /* pages of the two files */
	const size_t maps = (2 * n + fp - 1) / fp, s = far_step();
	const int a = newfile("/private/var/tmp/manymaps.a", fp, 0xbebafeca);
	const int b = newfile("/private/var/tmp/manymaps.b", pp, 0);
	uint64_t **const at = mmap(NULL, maps * 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint64_t *const q = mmap(NULL, pp * PG * 8, PROT_READ | PROT_WRITE, MAP_SHARED, b, 0);
	uint64_t bad = 0, v = 0;
	const uint64_t t0 = now_us();

	if (a < 0 || b < 0 || (void *)at == MAP_FAILED || q == MAP_FAILED)
		return 1;
	for (size_t i = 0; i < maps; i++) {
		at[i] = mmap(NULL, fp * PG * 8, PROT_READ, MAP_SHARED, a, 0);
		if (at[i] == MAP_FAILED)
			return 1;
		for (size_t k = 1; k < fp; k += 2)
			if (mprotect(at[i] + k * PG, PG * 8, PROT_NONE) != 0)
				return 1;
	}
	for (size_t i = 0; i < pp; i++)
		q[i * PG + 2] = i;
	const uint64_t t1 = now_us();
	for (int k = 0; k < 3; k++)
		for (size_t i = 0, j = 0; i < n; i++, j = (j + s) % n) {
			const size_t f = 2 * j % fp;
			bad += at[2 * j / fp][f * PG + 1] != ~f;
			bad += q[i % pp * PG + 1] != ~(i % pp) || q[i % pp * PG + 2] % pp != i % pp;
			q[i % pp * PG + 2] = i;
		}
	const uint64_t t2 = now_us();
	for (size_t i = 0; i < pp; i++)
		bad += pread(b, &v, 8, (off_t)((i * PG + 2) * 8)) != 8 || v != q[i * PG + 2] || v + pp < n;
	const long ra = ranges(a), rb = ranges(b);
	dprintf(1, "@@ML files: mapped in %lu ms, read three times in %lu ms, wrong %lu, ranges of Linux: %ld, plain file %ld\n",
	    (t1 - t0) / 1000, (t2 - t1) / 1000, bad, ra, rb);
	for (size_t i = 0; i < maps; i++)
		(void)munmap(at[i], fp * PG * 8);
	(void)unlink("/private/var/tmp/manymaps.a");
	(void)unlink("/private/var/tmp/manymaps.b");
	return bad != 0 || ra != 0 || rb < 1;
}

static int pieces(void)
{
	int st = -1;
	const pid_t c = fork();

	if (c == 0)
		_exit(rights());
	if (c < 0 || waitpid(c, &st, 0) != c)
		return 1;
	dprintf(1, "@@ML pieces: child status %d\n", st);
	return st != 0 && (st & 0177) != 9;
}

int main(int argc, char **argv)
{
	int bad = 1;

	n = argc == 3 ? (size_t)strtol(argv[2], NULL, 10) : 0;
	g = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (n < 16 || n > 1u << 20 || g == MAP_FAILED) {
		dprintf(2, "usage: manymaps copies PAGES | rights PAGES | pieces PAGES | change PAGES | limit PAGES |"
		    " race ROUNDS | files PAGES\n");
		return 2;
	}
	if (strcmp(argv[1], "copies") == 0)
		bad = copies();
	else if (strcmp(argv[1], "rights") == 0)
		bad = rights();
	else if (strcmp(argv[1], "pieces") == 0)
		bad = pieces();
	else if (strcmp(argv[1], "change") == 0)
		bad = change();
	else if (strcmp(argv[1], "limit") == 0)
		bad = limit();
	else if (strcmp(argv[1], "race") == 0)
		bad = race();
	else if (strcmp(argv[1], "files") == 0)
		bad = files();
	dprintf(1, "@@ML %s %lu: %s\n", argv[1], n, bad ? "FAIL" : "PASS");
	return bad != 0;
}
