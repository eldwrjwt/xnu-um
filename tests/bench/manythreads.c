/*
 * manythreads MODE PROCS THREADS SECONDS: PROCS processes with THREADS threads each work as MODE says; one more process
 * with one thread plays the interactive program and measures its delays.
 * MODE: idle, compute, fault (map 64 pages, touch, unmap), map (map, touch one, unmap), prot (mprotect one page back
 *   and forth), port (make and destroy a Mach port), sem (one semaphore for everybody), mix (thread i takes kind
 *   i mod 6),
 *   draw (a window server with software drawing: 60 times a second a kevent wakes the drawing thread; it maps a new
 *   8 MiB picture and runs three parallel loops of THREADS parts over it with dispatch_apply, one thread per CPU: fill,
 *   blend with the old picture, a very short one; then a semaphore round trip with a second thread. "frame" = us from
 *   the due time to the finished picture).
 *   Who is kept waiting for good? The longest single wait counts, in "@@MT w" (log2 buckets: upper bounds, max exact):
 *   readers (two threads only take page faults, all others mprotect in the same address space), writers (two threads
 *   mprotect, all others take page faults), mutex (all threads dup and close one descriptor: the lock of the descriptor
 *   table).
 * The interactive thread, every 2 ms: "wake" = how much later than asked usleep(2000) returns (a CPU, a slot),
 * "null" = one getppid (a slot when the thread's was taken), "page" = map, touch, unmap of one page (a slot and
 * the page map lock).
 * scaling.py compares the logs of boots that show macOS different numbers of CPUs; guest/manythreads.sh runs the cases.
 * Lines: "@@MT r ..." result; "@@MT slot ..." and "@@MT pm ..." = machdep.um.slot and machdep.um.pmlock over the run.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
#define MAP_SH_ANON (MAP_SHARED | MAP_ANON)
int mprotect(void *, size_t, int);
int dup(int);
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int *sem_open(const char *, int, ...);
int sem_post(int *);
int sem_trywait(int *);
int sem_unlink(const char *);
int getrusage(int, void *);
kern_return_t mach_port_mod_refs(mach_port_t, mach_port_name_t, unsigned int, int);

struct kev { uint64_t ident; short filter; unsigned short flags; uint32_t fflags; long data; void *udata; };
int kqueue(void);
int kevent(int, const struct kev *, int, struct kev *, int, const void *);
void *dispatch_get_global_queue(long, unsigned long);
void dispatch_apply_f(size_t, void *, void *, void (*)(void *, size_t));
void *dispatch_semaphore_create(long);
long dispatch_semaphore_signal(void *);
long dispatch_semaphore_wait(void *, uint64_t);

enum { COMPUTE, FAULT, MAPONE, PROT, PORT, SEM, KINDS, MIX, IDLE, DRAW, READERS, WRITERS, MUTEX, MODES };
static const char *const g_name[] = { "compute", "fault", "map", "prot", "port", "sem", "", "mix", "idle",
	"draw", "readers", "writers", "mutex" };
#define NS 20000
struct shared {
	volatile int go, stop, bad;
	uint64_t ops[KINDS];
	int n;
	uint32_t s[3][NS];              /* us: wake, null, page */
	/* readers, writers, mutex: how often a call took less than 2^i us; the longest */
	uint64_t wh[32], wmax;
	int nf;                         /* draw: frames; the time of each, and of its three loops, us */
	uint32_t f[4][NS];
	uint64_t due;
	long ru[2][4];                  /* user s, us, system s, us: [0] workers (sum), [1] interactive */
};
static struct shared *g;
static int g_mode;
static int *g_sem;
static char g_buf[40000];

static uint64_t now_us(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

static void fail(int why)
{
	g->bad = why;
	g->stop = 1;
}

#define SPAN 16384ul                    /* pages one faulting thread goes through before it gives them back */
static void waited(uint64_t us)
{
	int b = 0;
	while (b < 31 && (us >> b) != 0)
		b++;
	__atomic_fetch_add(&g->wh[b], 1, __ATOMIC_RELAXED);
	for (uint64_t m = __atomic_load_n(&g->wmax, __ATOMIC_RELAXED); us > m;)
		if (__atomic_compare_exchange_n(&g->wmax, &m, us, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
			break;
}

static void *starve(void *arg)
{
	const long id = (long)arg;
	const int few = id % 256 < 2, faults = g_mode == READERS ? few : !few;
	const size_t len = faults ? SPAN * 4096 : 4096;
	uint64_t n = 0;
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

	if (p == MAP_FAILED) {
		fail(20);
		return NULL;
	}
	if (!faults)
		p[0] = (char)id;
	while (!g->go)
		usleep(1000);
	for (; !g->stop; n++) {
		const uint64_t a = now_us();
		if (g_mode == MUTEX) {
			const int d = dup(1);
			if (d < 0 || close(d) != 0)
				fail(21);
		} else if (faults) {
			if (n == SPAN)
				break;          /* no more unmap and map: this thread only reads the map */
			if (p[n * 4096] != 0)
				fail(22);
			p[n * 4096] = (char)(n + 1);
		} else {
			if (mprotect(p, 4096, n & 1 ? PROT_READ | PROT_WRITE : PROT_READ) != 0 || p[0] != (char)id)
				fail(23);
		}
		if (g_mode == MUTEX || few)
			waited(now_us() - a);
		if (faults)
			usleep(200);
	}
	for (uint64_t i = 0; faults && g_mode != MUTEX && i < n; i++)
		if (p[i * 4096] != (char)(i + 1))
			fail(24);
	__atomic_fetch_add(&g->ops[faults && g_mode != MUTEX ? FAULT : PROT], n, __ATOMIC_RELAXED);
	return NULL;
}

static void *work(void *arg)
{
	const long id = (long)arg;
	const int k = g_mode == MIX ? (int)(id % KINDS) : g_mode;
	const size_t len = k == FAULT ? 64 * 4096 : 4096;
	uint64_t n = 0, x = (uint64_t)id + 1;
	char *own = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

	if (own == MAP_FAILED) {
		fail(1);
		return NULL;
	}
	own[0] = (char)id;
	while (!g->go)
		usleep(1000);
	for (; !g->stop; n++) {
		if (k == COMPUTE) {
			for (int i = 0; i < 100000; i++)
				x = x * 6364136223846793005ull + 1442695040888963407ull;
			own[8] = (char)x;
		} else if (k == FAULT || k == MAPONE) {
			char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
			if (p == MAP_FAILED) {
				fail(2);
				break;
			}
			for (size_t o = 0; o < len; o += 4096) {
				if (p[o] != 0)
					fail(3);
				p[o] = (char)(id + (long)(o >> 12) + 1);
			}
			for (size_t o = 0; o < len; o += 4096)
				if (p[o] != (char)(id + (long)(o >> 12) + 1))
					fail(4);
			if (munmap(p, len) != 0)
				fail(5);
		} else if (k == PROT) {
			if (mprotect(own, 4096, PROT_READ) != 0 || mprotect(own, 4096, PROT_READ | PROT_WRITE) != 0)
				fail(6);
			own[16] = (char)n;
			if (own[0] != (char)id || own[16] != (char)n)
				fail(7);
		} else if (k == PORT) {
			mach_port_name_t p;
			if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p) != 0 ||
			    mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_RECEIVE, -1) != 0)
				fail(8);
		} else {
			if (sem_post(g_sem) != 0)
				fail(9);
			(void)sem_trywait(g_sem);
		}
	}
	__atomic_fetch_add(&g->ops[k], n, __ATOMIC_RELAXED);
	return NULL;
}

static void usage_to(int slot)
{
	long r[32];
	memset(r, 0, sizeof(r));
	(void)getrusage(0, r);           /* struct timeval: long seconds, int microseconds */
	__atomic_fetch_add(&g->ru[slot][0], r[0], __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->ru[slot][1], (long)(int)r[1], __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->ru[slot][2], r[2], __ATOMIC_RELAXED);
	__atomic_fetch_add(&g->ru[slot][3], (long)(int)r[3], __ATOMIC_RELAXED);
}

static void worker_process(int proc, int threads)
{
	pthread_t *t = malloc((size_t)threads * sizeof(*t));
	for (long i = 0; i < threads; i++)
		if (pthread_create(&t[i], NULL, g_mode > DRAW ? starve : work,
		    (void *)(g_mode > DRAW ? i : proc * (long)threads + i)) != 0) {
			fail(10);
			_exit(1);
		}
	for (int i = 0; i < threads; i++)
		pthread_join(t[i], NULL);
	usage_to(0);
	_exit(0);
}

#define PIC (8u << 20)
#define FRAME 16667
struct pic { uint32_t *p, *old; size_t parts; };
static int g_kq;
static void *g_ask, *g_done;

static void part_fill(void *c, size_t i)
{
	const struct pic *q = c;
	const size_t n = PIC / 4 / q->parts;
	for (size_t k = i * n; k < (i + 1) * n; k++)
		q->p[k] = (uint32_t)(k * 2654435761u);
}

static void part_blend(void *c, size_t i)
{
	const struct pic *q = c;
	const size_t n = PIC / 4 / q->parts;
	for (size_t k = i * n; q->old && k < (i + 1) * n; k++)
		q->p[k] = (q->p[k] >> 1) + (q->old[k] >> 1);
}

static void part_short(void *c, size_t i)
{
	const struct pic *q = c;
	q->p[i * (PIC / 4 / q->parts)] ^= 1;
}

static void *answers(void *arg)
{
	for (;;) {
		dispatch_semaphore_wait(g_ask, ~0ull);
		dispatch_semaphore_signal(g_done);
	}
	return arg;
}

static void *clock_ticks(void *arg)
{
	const struct kev e = { 1, -10, 0, 0x01000000, 0, NULL };  /* EVFILT_USER, NOTE_TRIGGER */
	for (uint64_t due = now_us() + FRAME; !g->stop; due += FRAME) {
		const uint64_t t = now_us();
		if (due > t)
			usleep((unsigned int)(due - t));
		else
			due = t;
		uint64_t none = 0;       /* a frame still in work keeps its due time */
		(void)__atomic_compare_exchange_n(&g->due, &none, due, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		(void)kevent(g_kq, &e, 1, NULL, 0, NULL);
	}
	(void)kevent(g_kq, &e, 1, NULL, 0, NULL);     /* the drawing thread sees the stop */
	return arg;
}

static void draw_process(int parts)
{
	const struct kev add = { 1, -10, 0x21, 0, 0, NULL };      /* EV_ADD | EV_CLEAR */
	void *q = dispatch_get_global_queue(33, 0);               /* user interactive */
	void (*const loop[3])(void *, size_t) = { part_fill, part_blend, part_short };
	struct pic c = { NULL, NULL, (size_t)parts };
	pthread_t t[2];

	g_kq = kqueue();
	g_ask = dispatch_semaphore_create(0);
	g_done = dispatch_semaphore_create(0);
	if (g_kq < 0 || kevent(g_kq, &add, 1, NULL, 0, NULL) != 0)
		fail(14);
	while (!g->go)
		usleep(1000);
	if (pthread_create(&t[0], NULL, answers, NULL) != 0 || pthread_create(&t[1], NULL, clock_ticks, NULL) != 0)
		fail(15);
	while (!g->stop) {
		struct kev got;
		uint64_t at[4];
		if (kevent(g_kq, NULL, 0, &got, 1, NULL) != 1)
			fail(16);
		const uint64_t due = __atomic_exchange_n(&g->due, 0, __ATOMIC_SEQ_CST);
		if (due == 0)
			continue;
		c.p = mmap(NULL, PIC, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (c.p == MAP_FAILED) {
			fail(17);
			break;
		}
		at[0] = now_us();
		for (int k = 0; k < 3; k++) {
			dispatch_apply_f(c.parts, q, &c, loop[k]);
			at[k + 1] = now_us();
		}
		dispatch_semaphore_signal(g_ask);
		dispatch_semaphore_wait(g_done, ~0ull);
		if (c.old == NULL && c.p[1] != 2654435761u >> 1 && c.p[1] != 2654435761u)
			fail(18);
		if (c.old != NULL)
			munmap(c.old, PIC);
		c.old = c.p;
		if (g->nf < NS) {
			g->f[0][g->nf] = (uint32_t)(now_us() - due);
			for (int k = 0; k < 3; k++)
				g->f[k + 1][g->nf] = (uint32_t)(at[k + 1] - at[k]);
			g->nf++;
		}
	}
	usage_to(0);
	_exit(0);
}

static void interactive_process(void)
{
	while (!g->go)
		usleep(1000);
	while (!g->stop && g->n < NS) {
		const int i = g->n;
		uint64_t a = now_us();
		usleep(2000);
		uint64_t b = now_us();
		(void)getppid();
		uint64_t c = now_us();
		char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED) {
			fail(11);
			break;
		}
		p[0] = 1;
		munmap(p, 4096);
		uint64_t d = now_us();
		g->s[0][i] = b - a > 2000 ? (uint32_t)(b - a - 2000) : 0;
		g->s[1][i] = (uint32_t)(c - b);
		g->s[2][i] = (uint32_t)(d - c);
		g->n = i + 1;
	}
	usage_to(1);
	_exit(0);
}

static void sortu(uint32_t *a, int n)
{
	for (int gap = n / 2; gap > 0; gap /= 2)
		for (int i = gap; i < n; i++) {
			uint32_t v = a[i];
			int j = i;
			for (; j >= gap && a[j - gap] > v; j -= gap)
				a[j] = a[j - gap];
			a[j] = v;
		}
}

static void show(const char *what, const char *name)
{
	size_t n = sizeof(g_buf) - 1;
	memset(g_buf, 0, sizeof(g_buf));
	if (sysctlbyname(name, g_buf, &n, NULL, 0) != 0)
		dprintf(1, "@@MT %s none errno %d\n", what, errno);
	else
		dprintf(1, "@@MT %s %s\n", what, g_buf);
}

int main(int argc, char **argv)
{
	static const char *const col[3] = { "wake", "null", "page" };
	const int procs = argc > 4 ? (int)strtol(argv[2], NULL, 10) : 0;
	const int threads = argc > 4 ? (int)strtol(argv[3], NULL, 10) : 0;
	const int secs = argc > 4 ? (int)strtol(argv[4], NULL, 10) : 0;
	uint32_t ncpu = 0;
	size_t l = sizeof(ncpu);
	pid_t pid[33];
	int np = 0, st, bad = 0;

	for (g_mode = MODES - 1; argc > 4 && g_mode >= 0 && strcmp(argv[1], g_name[g_mode]) != 0; g_mode--) {
	}
	if (argc < 5 || g_mode < 0 || g_mode == KINDS || procs < 0 || procs > 32 ||
	    threads < 1 || threads > 256 || secs < 1 || secs > 60) {
		dprintf(2, "usage: manythreads MODE PROCS THREADS SECONDS\n");
		return 2;
	}
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SH_ANON, -1, 0);
	if (g == MAP_FAILED)
		return 3;
	(void)sem_unlink("/manythreads");
	g_sem = sem_open("/manythreads", O_CREAT, 0600, 0);
	if (g_sem == (int *)-1)
		return 4;
	(void)sysctlbyname("hw.logicalcpu", &ncpu, &l, NULL, 0);
	for (int i = 0; i < (g_mode == IDLE ? 0 : procs); i++) {
		if ((pid[np] = fork()) == 0 && g_mode == DRAW)
			draw_process(threads);
		if (pid[np] == 0)
			worker_process(i, threads);
		if (pid[np] > 0)
			np++;
		else
			bad = 12;
	}
	if ((pid[np] = fork()) == 0)
		interactive_process();
	if (pid[np] > 0)
		np++;
	else
		bad = 12;
	usleep(500000);
	(void)sysctlbyname("machdep.um.pmlock_reset", NULL, NULL, "1", 1);
	show("slot0", "machdep.um.slot");
	size_t yn = sizeof(g_buf);
	(void)sysctlbyname("machdep.um.yieldpc", g_buf, &yn, NULL, 0);  /* a read clears it */
	const uint64_t t0 = now_us();
	g->go = 1;
	usleep((unsigned int)secs * 1000000u);
	g->stop = 1;
	const uint64_t t1 = now_us();
	show("ypc", "machdep.um.yieldpc");
	show("pm", "machdep.um.pmlock");
	show("slot1", "machdep.um.slot");
	for (int i = 0; i < np; i++)
		if (waitpid(pid[i], &st, 0) != pid[i] || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
			bad = 13;
	const uint64_t t2 = now_us();
	(void)sem_unlink("/manythreads");
	if (g->bad)
		bad = g->bad;
	dprintf(1, "@@MT r %s procs %d threads %d cpus %u ran_ms %lu end_ms %lu bad %d ops", argv[1], procs, threads,
	    ncpu, (t1 - t0) / 1000,
	    (t2 - t1) / 1000, bad);
	for (int k = 0; k < KINDS; k++)
		dprintf(1, " %s=%lu", g_name[k], g->ops[k]);
	dprintf(1, " cpu_ms user %ld sys %ld\n", g->ru[0][0] * 1000 + g->ru[0][1] / 1000,
	    g->ru[0][2] * 1000 + g->ru[0][3] / 1000);
	for (int c = 0; c < 3 && g->n > 0; c++) {
		sortu(g->s[c], g->n);
		dprintf(1, "@@MT i %s %d-%d %s n %d us p50 %u p90 %u p99 %u max %u\n", argv[1], procs,
		    threads, col[c], g->n, g->s[c][g->n / 2],
		    g->s[c][g->n * 9 / 10], g->s[c][g->n * 99 / 100], g->s[c][g->n - 1]);
	}
	if (g->wmax != 0) {
		uint64_t all = 0, sum = 0;
		int p50 = -1, p99 = -1;
		for (int b = 0; b < 32; b++)
			all += g->wh[b];
		for (int b = 0; b < 32; b++) {
			sum += g->wh[b];
			p50 = p50 < 0 && sum * 2 >= all ? b : p50;
			p99 = p99 < 0 && sum * 100 >= all * 99 ? b : p99;
		}
		dprintf(1, "@@MT w %s %d-%d n %lu us p50 %u p99 %u max %lu\n", argv[1], procs, threads, all,
		    1u << p50, 1u << p99, g->wmax);
	}
	static const char *const fcol[4] = { "frame", "fill", "blend", "short" };
	for (int c = 0; c < 4 && g->nf > 0; c++) {
		sortu(g->f[c], g->nf);
		dprintf(1, "@@MT i %s %d-%d %s n %d us p50 %u p90 %u p99 %u max %u\n", argv[1], procs,
		    threads, fcol[c], g->nf, g->f[c][g->nf / 2],
		    g->f[c][g->nf * 9 / 10], g->f[c][g->nf * 99 / 100], g->f[c][g->nf - 1]);
	}
	return bad ? 1 : 0;
}
