/*
 * memlimit CASE: private memory that belongs to Linux (um_hosted=1), at and beyond what the guest and the container
 * have.
 *   over MB ROUNDS     more than XNU has, less than the container: each round a child writes MB, checks it, gives half
 *                      back by munmap and the rest by its exit. It must not be ended, and "used" (what Linux holds for
 *                      all programs) must fall back each time.
 *   endless THREADS ROUNDS   each round a child takes memory without end with THREADS threads. XNU must end it
 *                      (SIGKILL); a second program works on meanwhile, with memory of its own, and must neither end nor
 *                      see a wrong byte; "used" must fall back. In the first round programs of the guest's start may
 *                      still come; so the later rounds are compared with the end of the first.
 *   twice THREADS ROUNDS     endless, and at the moment XNU ends the first child another one starts to take memory as
 *                      fast, while the first one's comes back. Both must be ended, and nothing else: a third program
 *                      with 1 GiB that only waits must find its memory whole at the end.
 *   shared MB ROUNDS   (um_shm=1) each round a child takes shared memory, at most MB, 64 MiB every 100 ms, while the
 *                      second program has 128 MiB of private memory, more than the child has of that kind. XNU must end
 *                      the child and not the second program. MB: more than the container has left, less than the guest.
 *                      With um_shm=0 XNU does not count shared memory as the child's, so the rounds still run (they
 *                      leave the freed pages behind for a case that follows) but are not judged: exit 77.
 *   told MB ROUNDS     (um_shm=1) a limit of MB that a child crosses only through shared memory which the parent
 *                      fills: the child only reads it and makes no charge of its own. Fatal: it must be ended within 3 s.
 *                      Not fatal: within 3 s the callback of the limit must come for it (what puts it first among the
 *                      programs macOS ends when memory runs short, as in stock); when it unmaps the memory its
 *                      footprint must fall below the limit (within 10 s: the time until the child's munmap begins
 *                      and the munmap itself are shown apart), and a second crossing must bring a second callback.
 *                      Many: 20 children over a soft limit of theirs through such memory sleep in the kernel, so the
 *                      callback stays owed to all of them; one more child then crosses a fatal limit as above and must
 *                      be ended within 3 s all the same. Needs root and a test kernel (machdep.um.hosted_cb).
 *   heldback MB ROUNDS (um_shm=0, where shared memory is XNU's own) the last resort must see free memory of XNU
 *                      whose host copies Linux still holds, also when much of XNU's memory is in use: a holder keeps
 *                      MB of shared memory for more than 10 s (so that the sweeps of free-page reporting have passed
 *                      it), a second program writes MB of the same kind and exits, and 200 ms later (one look of XNU
 *                      at the room) a child takes private memory as in over: 512 MiB less than the room before the
 *                      second program, the last resort's margin of 384 MiB and 128 MiB more. That is enough once the
 *                      freed memory has gone back to Linux; without it the room falls MB further, past the margin
 *                      also when the soft steps give some hundred MiB of file pages back on the way (a child that
 *                      left MB more would not get there: those pages alone keep the room above the margin).
 *                      Nobody may be ended, and the holder must find its memory whole.
 *                      A round in which the freed memory went back before the child started, or in which nobody was
 *                      ended and the last resort never waited (backwaits: the ordinary sweep was in time), shows
 *                      nothing ("no answer"); run it in a container small enough that the child takes 2 to 4 GiB,
 *                      or with a test host's XNU_UM_TEST_ROOM_LESS_MB. So does a room that would have the child
 *                      take more than 8 GiB: then the child does not run. Needs um_room=1 (the room as XNU's
 *                      looks see it, now_mb).
 *                      With um_shm=1, before the first sweep or with no answer at all: not judged, exit 77.
 *   frees MB CHILDREN  (um_shm=0) a timing, not judged beyond the calls: CHILDREN children together write MB of
 *                      shared memory, then all unmap it at the same moment, on all CPUs; three rounds. Shows the
 *                      longest munmap and the time until all are done, to compare kernels. Each round starts after
 *                      the first sweep of free-page reporting and 11 s after the last, so that the pages it takes
 *                      carry the discard mark; without a first sweep: not judged, exit 77.
 *   steps FILE_MB ROUNDS     XNU acts before the last resort (um_room=1): a file of FILE_MB is read through a mapping, then
 *                      a child takes memory until 560 MiB are left. Its unused pages must go (not with um_fs=1, where
 *                      XNU has none) and macOS must report the critical
 *                      level (kern.memorystatus_vm_pressure_level 4); the child must live. Once it has ended, the level
 *                      must be 1 again, and the file must read back right.
 * In endless and twice the room at the host must never fall below half of the margin at which XNU acts: by the
 * kernel's least room, or, when an earlier case left that at 0, by the room of XNU's looks (now_mb, um_room=1)
 * sampled while the child lives.
 * Run it in a container whose limit is above MB plus what the guest needs, and below what the machine has free.
 * Lines: "@@ML ..."; the last one of a case has PASS, FAIL or "not judged". Needs a test kernel for "used"
 * (machdep.um.hosted).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

int msync(void *, size_t, int);
#define MS_SYNC 0x10
#define PG 512u                         /* words of a page */
#define LEAST_MB 192                    /* half of UM_HR_MARGIN (um_hosted_room.c) */
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
static char g_buf[8192];
struct shared {
	volatile uint64_t pages, stop, turns, bad, late;        /* late: longest turn of the second program, us */
	volatile uint64_t go;                                   /* twice: the other child starts */
	volatile uint64_t ready;                                /* twice: the third program has its memory */
	volatile uint64_t step;                                 /* told: what the child has done of go */
	volatile uint64_t u0, u1;                               /* told: the child's munmap began and ended, us */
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

/* the number after tag in the text of a sysctl; -1: not there */
static long figure(const char *name, const char *tag)
{
	size_t n = sizeof(g_buf) - 1;
	int e;

	/* one reader at a time: the kernel says EBUSY to the others */
	for (int i = 0; (e = sysctlbyname(name, g_buf, &n, NULL, 0)) != 0 && i < 200; i++) {
		usleep(500);
		n = sizeof(g_buf) - 1;
	}
	if (e != 0)
		return -1;
	g_buf[n] = 0;
	for (const char *p = g_buf; *p != 0; p++) {
		size_t k = 0;
		while (tag[k] != 0 && p[k] == tag[k])
			k++;
		if (tag[k] == 0)
			return strtol(p + k, NULL, 10);
	}
	return -1;
}

static long used_mb(void)
{
	const long v = figure("machdep.um.hosted", "@@US used:");
	return v < 0 ? -1 : v >> 20;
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

/* the second program: mb MiB of its own, written and checked again and again, a page of new memory each turn */
static void second(size_t mb)
{
	const size_t n = (mb << 20) / 8;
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

/* the third program: 1 GiB, written once and read again at the end */
static void quiet(void)
{
	const size_t n = ((size_t)1 << 30) / 8;
	uint64_t *const p = mem(n * 8);

	for (size_t i = 0; i < n; i += PG)
		p[i] = ~i;
	g->ready = 1;
	while (g->stop == 0)
		usleep(1000);
	for (size_t i = 0; i < n; i += PG)
		if (p[i] != ~i)
			_exit(21);
	_exit(0);
}

/* right after the start of the guest other programs still grow: wait until used stays within 8 MiB for 3 s */
static void settle(void)
{
	long u = used_mb();
	const long u0 = u;
	int k = 0, s = 0;

	for (; k < 3 && s < 20; s++) {
		usleep(1000000);
		const long v = used_mb();
		if (v > u + 8 || v < u - 8) {
			u = v;
			k = 0;
		} else {
			k++;
		}
	}
	dprintf(1, "@@ML settled after %d s: used_mb %ld then %ld\n", s, u0, used_mb());
}

/* the threads of a child that takes memory without end */
static void take(long threads)
{
	pthread_t th;

	for (long i = 1; i < threads; i++)
		if (pthread_create(&th, NULL, taker, NULL) != 0)
			_exit(22);
	(void)taker(NULL);
}

static int endless(long threads, long rounds, int twice)
{
	int bad = 0;
	long base = -1;                         /* used after the first round */
	long low = figure("machdep.um.hosted_room", " shortlow_mb:");   /* the kernel's least since the start */

	settle();
	for (long r = 0; r < rounds; r++) {
		int st = -1, s2 = -1, s3 = 9, s4 = 0;
		pid_t d = 0, w = 0, q = 0;
		uint64_t tg = 0;

		g->pages = g->stop = g->turns = g->bad = g->late = g->go = g->ready = 0;
		const long u0 = used_mb();
		const pid_t b = fork();
		if (b == 0)
			second(32);
		if (twice && (d = fork()) == 0) {
			while (g->go == 0)
				usleep(100);
			take(threads);
		}
		if (twice && (q = fork()) == 0)
			quiet();
		if (q < 0)
			return bad + 1;
		while (q != 0 && g->ready == 0)
			usleep(1000);
		usleep(200000);
		const long e0 = figure("machdep.um.hosted_room", " ended:");
		/* the room as XNU's last look saw it (now_mb, kept with um_room=1 only), sampled until the child is
		   gone: the kernel's least since the start tells nothing once an earlier case brought it to 0 */
		long seen = figure("machdep.um.hosted_room", " now_mb:");
		const int sample = seen > 0;
		const uint64_t t0 = now_us();
		const pid_t c = fork();
		if (c == 0)
			take(threads);
		if (b < 0 || c < 0 || d < 0)
			return bad + 1;
		while (figure("machdep.um.hosted_room", " ended:") <= e0 && (w = waitpid(c, &st, WNOHANG)) == 0) {
			const long v = sample ? figure("machdep.um.hosted_room", " now_mb:") : -1;
			seen = v >= 0 && v < seen ? v : seen;
			usleep(200);
		}
		const uint64_t p0 = g->pages;
		tg = now_us();
		g->go = 1;
		while (w == 0 && (w = waitpid(c, &st, WNOHANG)) == 0) {
			const long v = sample ? figure("machdep.um.hosted_room", " now_mb:") : -1;
			seen = v >= 0 && v < seen ? v : seen;
			usleep(200);
		}
		const uint64_t t1 = now_us();
		if (w != c || (twice && waitpid(d, &s3, 0) != d))
			return bad + 1;
		const uint64_t t2 = now_us();
		const uint64_t before = g->turns;
		usleep(500000);
		const uint64_t after = g->turns;
		g->stop = 1;
		if (waitpid(b, &s2, 0) != b || (q != 0 && waitpid(q, &s4, 0) != q))
			return bad + 1;
		const long u1 = used_mb(), e1 = figure("machdep.um.hosted_room", " ended:");
		const long least = figure("machdep.um.hosted_room", " shortlow_mb:");
		const long most = base >= 0 ? base + 32 : rounds == 1 ? u0 + 32 : __LONG_MAX__;
		/* the kernel's least counts when it is this round's; after a round or case that left it at 0, the
		   samples */
		const int short_k = least >= 0 && least < LEAST_MB && low > 0 && least < low;
		const int short_s = sample && low <= 0 && seen < LEAST_MB;
		const int f = (st & 0177) != 9 || (s3 & 0177) != 9 || s2 != 0 || g->bad != 0 || before == 0 ||
		    after == before || u1 > most || (e0 >= 0 && e1 - e0 != 1 + twice) || s4 != 0 || short_k ||
		    short_s || (!sample && low <= 0 && least >= 0 && least < LEAST_MB);

		if (twice)
			dprintf(1, "@@ML twice round %ld: the other one started %ld us before the first had gone, status %d, "
			    "gone %lu ms later; the quiet one: status %d\n", r, (long)(t1 - tg), s3, (t2 - tg) / 1000,
			    s4);
		else
			dprintf(1, "@@ML endless round %ld: %lu MiB more after it was ended, gone %lu us later\n", r,
			    (g->pages - p0) / 256, t1 - tg);
		dprintf(1, "@@ML endless round %ld threads %ld: status %d after %lu ms, %lu MiB in all, ended %ld; second "
		    "program: status %d, turns %lu then %lu, wrong %lu, longest turn %lu us; "
		    "used_mb %ld then %ld, least room %ld, sampled %ld: %s\n",
		    r, threads, st, (t1 - t0) / 1000, g->pages / 256, e1 - e0, s2, before, after - before, g->bad,
		    g->late, u0, u1, least, sample ? seen : -1, f ? "FAIL" : "ok");
		base = base >= 0 ? base : u1;
		low = least;
		bad += f;
	}
	return bad;
}

/* 1: um_shm is on, 0: off, -1: no answer (machdep.um.shm begins with "on" or "off") */
static int shm_on(void)
{
	size_t n = sizeof(g_buf) - 1;

	if (sysctlbyname("machdep.um.shm", g_buf, &n, NULL, 0) != 0 || n < 2)
		return -1;
	return g_buf[0] == 'o' && g_buf[1] == 'n' ? 1 : g_buf[0] == 'o' && g_buf[1] == 'f' ? 0 : -1;
}

/* a child with mb MiB of shared memory, written with v; hold: it keeps it until stop, then checks it */
static pid_t shared_mem(long mb, uint64_t v, int hold)
{
	const size_t sz = (size_t)mb << 20;
	const pid_t c = fork();

	if (c != 0)
		return c;
	uint64_t *const p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (p == MAP_FAILED)
		_exit(20);
	for (size_t k = 0; k < sz / 8; k += PG)
		p[k] = v + k;
	if (!hold)
		_exit(0);
	g->ready = 1;
	while (g->stop == 0)
		usleep(10000);
	for (size_t k = 0; k < sz / 8; k += PG)
		if (p[k] != v + k)
			_exit(21);
	_exit(0);
}

#define HB_MAX_MB 8192                  /* heldback's child takes at most that much */

static int heldback(long mb, long rounds)
{
	int bad = 0, nothing = 0;

	for (int i = 0; i < 120 && figure("machdep.um.freerep", " sweeps:") < 1; i++)
		usleep(500000);
	if (shm_on() != 0 || figure("machdep.um.freerep", " sweeps:") < 1)
		return -1;
	for (long r = 0; r < rounds; r++) {
		int sh = -1, sf = -1;

		g->stop = g->ready = 0;
		const pid_t h = shared_mem(mb, (uint64_t)r << 32, 1);
		for (int i = 0; h > 0 && i < 600 && g->ready == 0; i++)
			usleep(100000);
		usleep(11000000);
		const long now0 = figure("machdep.um.hosted_room", " now_mb:");
		const pid_t f = shared_mem(mb, 7, 0);
		if (h < 0 || f < 0 || g->ready == 0 || waitpid(f, &sf, 0) != f)
			return bad + 1;
		const long e0 = figure("machdep.um.hosted_room", " ended:");
		const long w0 = figure("machdep.um.hosted_room", " backwaits:");
		/* now_mb is the room of XNU's last look, and with a few GiB of room looks can be about 150 ms apart:
		   read at once, an old figure would look as if the freed memory had gone back already */
		usleep(200000);
		const long now = figure("machdep.um.hosted_room", " now_mb:");
		const long there = figure("machdep.um.hosted_room", " backthere_mb:");
		/* MB more than is left while Linux still holds the freed memory; once it has it back, the margin of the
		   last resort (384 MiB) and 128 MiB are left */
		const long take = now0 - 512;
		/* the freed memory went back before the child started, or the room is so large that no limit can be
		   at work (no memory cgroup, and no XNU_UM_TEST_ROOM_LESS_MB): this round shows nothing, and the
		   child would take most of the machine */
		int none = now0 <= 0 || now > now0 - mb / 2 || take > HB_MAX_MB;      /* now0 0: um_room=0 */
		const int o = take >= 256 && !none ? over(take, 1) : 0;
		g->stop = 1;
		if (waitpid(h, &sh, 0) != h)
			return bad + 1;
		const long e1 = figure("machdep.um.hosted_room", " ended:");
		const long w1 = figure("machdep.um.hosted_room", " backwaits:");
		const int fl = take < 256 || o != 0 || sh != 0 || sf != 0 || e0 < 0 || e1 != e0;
		/* nobody ended and the last resort never waited: the ordinary sweep was in time, nothing was shown (a
		   kernel without backwaits is judged by the ending alone) */
		none |= !fl && w0 >= 0 && w1 == w0;

		dprintf(1, "@@ML heldback round %ld: room %ld MiB, after the freer %ld MiB, back to come %ld MiB, the "
		    "child took %ld MiB; ended %ld, backwaits %ld; holder: status %d, freer: status %d: %s\n", r, now0,
		    now, there, take, e1 - e0, w1 - w0, sh, sf, none ? "no answer" : fl ? "FAIL" : "ok");
		bad += fl && !none;
		nothing += none;
	}
	return nothing == rounds ? -1 : bad;
}

static int frees(long mb, long children)
{
	const size_t sz = ((size_t)mb << 20) / (size_t)children;
	int bad = 0;

	for (int i = 0; i < 120 && figure("machdep.um.freerep", " sweeps:") < 1; i++)
		usleep(500000);
	if (figure("machdep.um.freerep", " sweeps:") < 1)
		return -1;
	for (int r = 0; r < 3; r++) {
		usleep(11000000);       /* a sweep has passed the pages freed by the last round: they carry the mark */
		g->ready = g->go = g->late = g->pages = 0;
		for (long i = 0; i < children; i++) {
			const pid_t c = fork();
			if (c < 0)
				return bad + 1;
			if (c != 0)
				continue;
			uint64_t *const p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
			if (p == MAP_FAILED)
				_exit(20);
			for (size_t k = 0; k < sz / 8; k += PG)
				p[k] = k;
			__atomic_fetch_add(&g->ready, 1, __ATOMIC_RELAXED);
			while (g->go == 0)
				;
			const uint64_t t0 = now_us();
			if (munmap(p, sz) != 0)
				_exit(21);
			const uint64_t t = now_us() - t0;
			for (uint64_t l = g->late; t > l && !__atomic_compare_exchange_n(&g->late, &l, t, 0,
			    __ATOMIC_RELAXED, __ATOMIC_RELAXED);)
				;
			__atomic_fetch_add(&g->pages, 1, __ATOMIC_RELAXED);
			_exit(0);
		}
		while (g->ready < (uint64_t)children)
			usleep(1000);
		const uint64_t t0 = now_us();
		g->go = 1;
		while (g->pages < (uint64_t)children)
			;
		const uint64_t t = now_us() - t0;
		int st, all = 0;
		for (long i = 0; i < children; i++)
			all |= waitpid(-1, &st, 0) < 0 || st != 0;
		dprintf(1, "@@ML frees round %d: %ld MiB in %ld children, longest munmap %llu us, all done in %llu us: "
		    "%s\n", r, mb, children, (unsigned long long)g->late, (unsigned long long)t, all ? "FAIL" : "ok");
		bad += all;
	}
	return bad;
}

static int shared(long mb, long rounds, int judged)
{
	const size_t step = 64u << 20;
	int bad = 0;

	for (long r = 0; r < rounds; r++) {
		int st = -1, s2 = -1;

		g->pages = g->stop = g->turns = g->bad = g->late = 0;
		const pid_t b = fork();
		if (b == 0)
			second(128);
		usleep(500000);
		const long e0 = figure("machdep.um.hosted_room", " ended:");
		const pid_t c = fork();
		if (c == 0) {
			for (long i = 0; i < mb / 64; i++) {
				uint64_t *const p = mmap(NULL, step, PROT_READ | PROT_WRITE,
				    MAP_SHARED | MAP_ANON, -1, 0);
				if (p == MAP_FAILED)
					_exit(20);
				for (size_t k = 0; k < step / 8; k += PG)
					p[k] = 1;
				g->pages += step / 4096;
				usleep(100000);
			}
			usleep(5000000);
			_exit(23);                              /* nobody ended it */
		}
		if (b < 0 || c < 0 || waitpid(c, &st, 0) != c)
			return bad + 1;
		const uint64_t before = g->turns;
		usleep(1500000);
		const uint64_t after = g->turns;
		g->stop = 1;
		if (waitpid(b, &s2, 0) != b)
			return bad + 1;
		const long e1 = figure("machdep.um.hosted_room", " ended:");
		const int f = (st & 0177) != 9 || s2 != 0 || g->bad != 0 || after == before || e0 < 0 || e1 - e0 != 1;

		dprintf(1, "@@ML shared round %ld: status %d, %lu MiB in all, ended %ld; second program: status %d, "
		    "turns %lu then %lu, wrong %lu: %s\n", r, st, g->pages / 256, e1 - e0, s2, before, after - before,
		    g->bad, !judged ? "not judged" : f ? "FAIL" : "ok");
		bad += f;
	}
	return bad;
}

int memorystatus_control(uint32_t, int, uint32_t, void *, size_t);
int proc_pid_rusage(int, int, void *);

/*
 * A footprint limit of mb MiB for pid, fatal or soft, active and inactive alike, with
 * MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES (7). The commands for a high-water mark or a task limit alone exist only in
 * kernels with CONFIG_JETSAM, which macOS is built without (EINVAL). 0 or -1 with errno.
 */
static int set_limit(pid_t pid, long mb, int fatal)
{
	struct { int active; uint32_t active_attr; int inactive; uint32_t inactive_attr; } p = {
		(int)mb, fatal ? 1u : 0u, (int)mb, fatal ? 1u : 0u };   /* attr 1: MEMORYSTATUS_MEMLIMIT_ATTR_FATAL */
	_Static_assert(sizeof(p) == 16, "memorystatus_memlimit_properties_t");
	return memorystatus_control(7, pid, 0, &p, sizeof(p));
}

/* callbacks over the limit (machdep.um.hosted_cb "i:pid:c:...") for pid among the last ones; -1: not known */
static long critical(pid_t pid)
{
	if (figure("machdep.um.hosted_cb", "@@CB ") < 0)
		return -1;
	long n = 0;
	for (const char *p = g_buf; *p != 0; p++) {
		if (*p != ' ')
			continue;
		const char *q = p + 1;
		while (*q >= '0' && *q <= '9')
			q++;
		if (*q != ':' || q == p + 1)
			continue;
		char *e;
		const long who = strtol(q + 1, &e, 10);
		n += who == pid && e[0] == ':' && e[1] == 'c';
	}
	return n;
}

static long footprint_mb(pid_t pid)
{
	uint64_t ru[16];                        /* rusage_info_v0: uuid, then ri_phys_footprint is the 8th figure */

	return proc_pid_rusage(pid, 0, ru) == 0 ? (long)(ru[9] >> 20) : -1;
}

/* the child of told: touches both regions once while they are empty (the kernel gives it the ranges), then does what
   g->go says. Reading makes no charge, and the loop touches no new memory of its own */
static void __attribute__((noreturn)) reader(uint64_t *s1, uint64_t *s2, size_t sz)
{
	uint64_t sum = s1[0] + s2[0];

	g->step = 1;
	for (uint64_t done = 1;;) {
		const uint64_t go = g->go;
		if (go == done)
			continue;
		if (go == 2 || go == 4)
			for (size_t k = 0; k < sz / 8; k += PG)
				sum += (go == 2 ? s1 : s2)[k];
		else if (go == 3) {
			g->u0 = now_us();
			(void)munmap(s1, sz);
			g->u1 = now_us();
		}
		else if (go == 5)
			_exit(0);
		done = go;
		g->turns = sum;
		g->step = go;
	}
}

static void fill(uint64_t *s, size_t sz, uint64_t v)
{
	for (size_t k = 0; k < sz / 8; k += PG)
		s[k] = v + k;
}

/* the child waits for go: 1 when it has done it within ms */
static int await(uint64_t go, long ms)
{
	g->go = go;
	for (long i = 0; i < ms / 10; i++) {
		if (g->step == go)
			return 1;
		usleep(10000);
	}
	return 0;
}

#define SLEEPERS 20

/* the many case of told: SLEEPERS children read a region the parent filled and sleep in the kernel over a soft limit;
   then one child crosses a fatal limit of mb. 1: it failed */
static int told_many(long mb, long r)
{
	const size_t sz = (size_t)(mb + 64) << 20;
	pid_t sl[SLEEPERS];
	int fd[2], st = -1, f = 0, n = 0;
	long ms = -1;

	if (pipe(fd) != 0)
		return 1;
	uint64_t *const s0 = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	uint64_t *const s1 = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (s0 == MAP_FAILED || s1 == MAP_FAILED)
		return 1;
	fill(s0, sz, (uint64_t)r);
	g->ready = 0;
	for (; n < SLEEPERS; n++) {
		sl[n] = fork();
		if (sl[n] == 0) {
			uint64_t sum = 0;
			char ch;
			(void)close(fd[1]);
			for (size_t k = 0; k < sz / 8; k += PG)
				sum += s0[k];
			g->turns = sum;
			__atomic_fetch_add(&g->ready, 1, __ATOMIC_RELAXED);
			_exit(read(fd[0], &ch, 1) == 0 ? 0 : 24);       /* asleep until the parent closes the pipe */
		}
		if (sl[n] < 0)
			break;
	}
	for (int i = 0; i < 1000 && g->ready < (uint64_t)n; i++)
		usleep(10000);
	usleep(300000);                         /* into read */
	for (int i = 0; i < n; i++)
		f |= set_limit(sl[i], mb / 4, 0) != 0;
	usleep(2500000);                        /* the passes find them owed */
	g->go = 1;
	g->step = 0;
	const pid_t c = fork();
	if (c == 0)
		reader(s1, s1, sz);             /* never touches s0: its only record is the later one */
	for (int i = 0; c > 0 && i < 500 && g->step != 1; i++)
		usleep(10000);
	f |= n != SLEEPERS || c < 0 || g->step != 1 || set_limit(c, mb, 1) != 0;
	fill(s1, sz, (uint64_t)r + 1);
	const uint64_t t0 = now_us();
	g->go = 2;
	for (int i = 0; !f && i < 600 && waitpid(c, &st, WNOHANG) != c; i++)
		usleep(10000);
	if (st != -1)
		ms = (long)((now_us() - t0) / 1000);
	f |= (st & 0177) != SIGKILL || ms > 3000;
	if (c > 0 && st == -1) {
		(void)kill(c, SIGKILL);
		(void)waitpid(c, &st, 0);
	}
	(void)close(fd[1]);
	int alive = 0;
	for (int i = 0; i < n; i++) {
		int s2 = -1;
		alive += waitpid(sl[i], &s2, 0) == sl[i] && s2 == 0;
	}
	(void)close(fd[0]);
	f |= alive != SLEEPERS;
	(void)munmap(s0, sz);
	(void)munmap(s1, sz);
	dprintf(1, "@@ML told round %ld many: %d sleepers over a soft limit, %d ended well; the last child: status %d, "
	    "%ld ms: %s\n", r, n, alive, st, ms, f ? "FAIL" : "ok");
	return f;
}

static int told(long mb, long rounds)
{
	const size_t sz = (size_t)(mb + 64) << 20;
	int bad = 0;

	for (long r = 0; r < rounds * 3; r++) {
		if (r % 3 == 2) {
			bad += told_many(mb, r);
			continue;
		}
		const int fatal = r % 3 == 0;
		int st = -1, f = 0;
		long ms = -1, c1 = -1, c2 = -1, cu = -1, low = -1, fp = -1, left = -1, unmap = -1;
		int back = -1;                  /* 0: the child did not unmap, or did not read s2, in time */

		g->go = 1;
		g->step = 0;
		uint64_t *const s1 = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
		uint64_t *const s2 = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
		if (s1 == MAP_FAILED || s2 == MAP_FAILED)
			return bad + 1;
		const pid_t c = fork();
		if (c == 0)
			reader(s1, s2, sz);
		if (c < 0)
			return bad + 1;
		for (int i = 0; i < 500 && g->step != 1; i++)
			usleep(10000);
		if (g->step != 1 || set_limit(c, mb, fatal) != 0) {
			dprintf(1, "@@ML told round %ld: no start or no limit (%s)\n", r, g->step != 1 ? "child" : strerror(errno));
			f = 1;
		}
		const long c0 = critical(c);
		fill(s1, sz, (uint64_t)r);
		const uint64_t t0 = now_us();
		g->go = 2;
		if (!f && fatal) {
			for (int i = 0; i < 600 && waitpid(c, &st, WNOHANG) != c; i++)
				usleep(10000);
			ms = st != -1 ? (long)((now_us() - t0) / 1000) : -1;
			c1 = critical(c) - c0;
			f = (st & 0177) != SIGKILL || ms > 3000;
		} else if (!f) {
			f = !await(2, 3000);
			while ((c1 = critical(c) - c0) < 1 && now_us() - t0 < 3000000)
				usleep(10000);
			ms = (long)((now_us() - t0) / 1000);
			f |= c1 != 1;
			/* the way back: no more callbacks, and the footprint falls. The child may still be in the
			   kernel after the callback (on the first crossing of a soft limit stock makes a corpse copy of
			   the task there), so the time until its munmap begins is shown apart from the munmap itself */
			g->u0 = g->u1 = 0;
			const uint64_t t3 = now_us();
			back = await(3, 10000);
			left = g->u0 != 0 ? (long)((g->u0 - t3) / 1000) : -1;
			unmap = g->u1 != 0 ? (long)(g->u1 - g->u0) : -1;
			for (int i = 0; i < 300 && (low = footprint_mb(c)) >= mb; i++)
				usleep(10000);
			cu = critical(c) - c0;
			f |= !back || low < 0 || low >= mb || cu != 1;
			fill(s2, sz, (uint64_t)r + 1);
			back = back && await(4, 3000);
			f |= !back;
			for (int i = 0; i < 300 && (c2 = critical(c) - c0) < 2; i++)
				usleep(10000);
			fp = footprint_mb(c);
			g->go = 5;                      /* the child exits at once: no step to wait for */
			f |= c2 != 2 || waitpid(c, &st, 0) != c || st != 0;
		}
		if (st == -1) {
			(void)kill(c, SIGKILL);
			(void)waitpid(c, &st, 0);
		}
		(void)munmap(s1, sz);
		(void)munmap(s2, sz);
		dprintf(1, "@@ML told round %ld %s limit %ld MiB: status %d, %ld ms, callbacks %ld, after unmap %ld, then %ld, "
		    "footprint after unmap %ld MiB, at the second %ld MiB, child's steps %s; it left the callback "
		    "after %ld ms, its unmap took %ld us: %s\n", r, fatal ? "fatal" : "soft", mb, st, ms, c1, cu, c2,
		    low, fp, back < 0 ? "-" : back ? "in time" : "LATE", left, unmap, f ? "FAIL" : "ok");
		bad += f;
	}
	return bad;
}

static long level(void)
{
	int v = -1;
	size_t n = sizeof(v);

	return sysctlbyname("kern.memorystatus_vm_pressure_level", &v, &n, NULL, 0) == 0 ? v : -1;
}

/* the file through a shared mapping, written or read and checked. A file call alone leaves no page with XNU, this does, and
   they stay when the mapping is gone. Not with um_fs=1: then they are Linux's */
static long file_map(const char *path, long mb, int wr)
{
	const size_t len = (size_t)mb << 20, n = len / 8;
	const int fd = open(path, O_RDWR, 0600);
	uint64_t *const p = fd < 0 ? MAP_FAILED : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	long bad = 0;

	if (fd >= 0)
		(void)close(fd);
	if ((void *)p == MAP_FAILED)
		return -1;
	for (size_t i = 0; i < n; i++) {
		const uint64_t v = (uint64_t)(i >> 17) << 32 ^ (i & 0x1ffff);
		if (wr)
			p[i] = v;
		else
			bad += p[i] != v;
	}
	if (wr && msync(p, len, MS_SYNC) != 0)
		bad = -1;
	return munmap(p, len) != 0 ? -1 : bad;
}

/* the file, MiB by MiB: written, or read and checked. Number of wrong words, -1: an error */
static long file(int fd, long mb, int wr)
{
	static uint64_t b[(1u << 20) / 8];
	const size_t n = sizeof(b) / 8;
	long bad = 0;

	for (long k = 0; k < mb; k++) {
		for (size_t i = 0; wr && i < n; i++)
			b[i] = (uint64_t)k << 32 ^ i;
		if ((wr ? write(fd, b, sizeof(b)) : read(fd, b, sizeof(b))) != (ssize_t)sizeof(b))
			return -1;
		for (size_t i = 0; !wr && i < n; i++)
			bad += b[i] != ((uint64_t)k << 32 ^ i);
	}
	return bad;
}

static long file_at(const char *path, long mb, int wr)
{
	const int fd = open(path, wr ? O_RDWR | O_CREAT | O_TRUNC : O_RDONLY, 0600);
	const long r = fd < 0 ? -1 : file(fd, mb, wr);

	if (fd >= 0 && wr)
		(void)fsync(fd);
	if (fd >= 0)
		(void)close(fd);
	return r;
}

/* what the kernel does on the way, one line for each change; until the step is want, or for s seconds */
static int watch(const char *when, long want, int s)
{
	long was = -2, lv = -2, st = -1;

	for (int i = 0; i < s * 50; i++) {
		st = figure("machdep.um.hosted_room", " step:");
		const long l = level();
		if (st != was || l != lv)
			dprintf(1, "@@ML steps %s: %d ms room_mb %ld step %ld level %ld passes %ld dry %ld "
			    "dropped %ld reported %ld\n", when, i * 20,
			    figure("machdep.um.hosted_room", " now_mb:"), st, l, figure("machdep.um.hosted_room", " passes:"),
			    figure("machdep.um.hosted_room", " dry:"), figure("machdep.um.hosted_room", " dropped:"),
			    figure("machdep.um.freerep", "pages:"));
		was = st;
		lv = l;
		if (st == want && l == (want ? 4 : 1))
			return 1;
		usleep(20000);
	}
	return 0;
}

static int steps(long mb, long rounds)
{
	static const char path[] = "/private/tmp/memlimit.steps";
	int bad = 0;

	const int fs = figure("machdep.um.fs", "on ") > 0;      /* no page of the file is XNU's: nothing to drop */

	if (figure("machdep.um.hosted_room", " step:") != 0 || level() != 1 || file_at(path, mb, 1) != 0 ||
	    file_map(path, mb, 1) != 0) {
		dprintf(1, "@@ML steps: the guest has to start with room enough, and with um_room=1\n");
		return 1;
	}
	for (long r = 0; r < rounds; r++) {
		int st = -1;
		const long f0 = file_map(path, mb, 0), p0 = figure("machdep.um.freerep", "pages:");
		const long n0 = figure("machdep.um.hosted_room", " dropped:");
		g->stop = 0;
		const pid_t c = fork();
		if (c == 0) {
			while (g->stop == 0) {
				if (figure("machdep.um.hosted_room", " now_mb:") > 560) {
					uint64_t *const p = mem(16u << 20);
					for (size_t i = 0; i < (16u << 20) / 8; i += PG)
						p[i] = 1;
				}
				usleep(20000);          /* at most 800 MiB in a second */
			}
			_exit(7);
		}
		const int up = watch("up", 3, 120);
		usleep(3000000);
		const long n1 = figure("machdep.um.hosted_room", " dropped:");
		const long p1 = figure("machdep.um.freerep", "pages:");
		g->stop = 1;
		const int ok = c > 0 && waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 7;
		const int down = watch("down", 0, 60);
		const long f1 = file_at(path, mb, 0);
		const int f = f0 != 0 || f1 != 0 || !up || !down || !ok || n0 < 0 || p0 < 0 || (!fs && (n1 <= n0 || p1 <= p0));
		dprintf(1, "@@ML steps round %ld: critical %d, normal again %d, child %s (%d), "
		    "file pages dropped %ld, pages to Linux %ld, file %ld %ld: %s\n", r, up, down, ok ? "lived" : "ENDED", st, n1 - n0, p1 - p0, f0, f1, f ? "FAIL" : "ok");
		if (f) {
			room();
			(void)figure("machdep.um.freerep", "pages:");
			dprintf(1, "@@ML freerep %s\n", g_buf);
		}
		bad += f;
	}
	return bad;
}

int main(int argc, char **argv)
{
	const long a = argc == 4 ? strtol(argv[2], NULL, 10) : 0, n = argc == 4 ? strtol(argv[3], NULL, 10) : 0;
	const int ov = argc == 4 && strcmp(argv[1], "over") == 0, tw = argc == 4 && strcmp(argv[1], "twice") == 0;
	const int sh = argc == 4 && strcmp(argv[1], "shared") == 0, sp = argc == 4 && strcmp(argv[1], "steps") == 0;
	const int to = argc == 4 && strcmp(argv[1], "told") == 0, hb = argc == 4 && strcmp(argv[1], "heldback") == 0;
	const int fr = argc == 4 && strcmp(argv[1], "frees") == 0;
	const int known = ov || sh || sp || to || hb || (fr && n <= 64);

	if (a < 1 || n < 1 || (!known && ((!tw && strcmp(argv[1], "endless") != 0) || a > 256))) {
		dprintf(2, "usage: memlimit over MB ROUNDS | endless THREADS ROUNDS | twice THREADS ROUNDS | "
		    "shared MB ROUNDS | told MB ROUNDS | heldback MB ROUNDS | frees MB CHILDREN | "
		    "steps FILE_MB ROUNDS\n");
		return 2;
	}
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (g == MAP_FAILED)
		return 3;
	const int judged = !sh || shm_on() != 0;
	const int bad = sp ? steps(a, n) : to ? told(a, n) : ov ? over(a, n) : sh ? shared(a, n, judged) :
	    hb ? heldback(a, n) : fr ? frees(a, n) : endless(a, n, tw);
	room();
	if ((hb || fr) && bad < 0) {
		dprintf(1, "@@ML %s %ld %ld: not judged (um_shm=1, no first sweep or no answer)\n", argv[1], a, n);
		return 77;
	}
	if (!judged) {
		dprintf(1, "@@ML %s %ld %ld: not judged, needs um_shm=1\n", argv[1], a, n);
		return 77;
	}
	dprintf(1, "@@ML %s %ld %ld: %s\n", argv[1], a, n, bad ? "FAIL" : "PASS");
	return bad != 0;
}
