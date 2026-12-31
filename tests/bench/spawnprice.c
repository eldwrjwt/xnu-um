/*
 * spawnprice: native Linux prices of the fast-mode (inproc) spawn candidates (perf 2026-12-27 10:5x, coordinator: which
 * part of the 15-18 ms Linux time per guest fork+exec belongs to what). Linux only, no root, no host settings.
 *   spawnprice fork    MAPS ITERS   fork + child _exit + waitpid, the parent holding MAPS shared mappings
 *   spawnprice forkt   MAPS ITERS   the same, the child touching one page of each mapping before it exits
 *   spawnprice fork2   MAPS ITERS   two processes per spawn: the child forks a grandchild and reaps it first
 *   spawnprice mmap    CALLS ITERS  in a fresh child: CALLS mmap(MAP_FIXED | MAP_SHARED, 19 pages) then CALLS munmap
 *   spawnprice announce PROCS ITERS one caller rings PROCS helper processes (futex bell in shared memory); each one's
 *                                   helper thread replaces one 4 KiB page (mmap MAP_FIXED) and wakes the caller, who
 *                                   waits for all: the inproc announce() round trip
 *   spawnprice kfault  FAULTS ITERS touches FAULTS PROT_NONE runs of 16 pages; a SIGSEGV handler maps each run from a
 *                                   memfd (mmap MAP_FIXED): the inproc kernel-window fault, natively
 *   spawnprice pingpong SPIN ITERS  a request / reply round trip between two processes through one shared page and
 *                                   futex wait / wake (the ring stub <-> vCPU hand-off, natively); the waiter spins
 *                                   SPIN iterations before it sleeps (0 = sleep at once) (perf 11:5x)
 *   spawnprice stublife PAGES ITERS [MAPS 110]  a ring stub's life: fork from a small parent, map MAPS shared windows
 *                                   and read-fault PAGES pages, SIGKILL + wait4: fork, setup and exit/teardown CPU
 *   spawnprice sig 0 ITERS          signal delivery + sigreturn (tgkill self, empty handler) (perf 13:3x)
 * Shared mappings are 16-page memfd windows with an unmapped page between them (so no two merge), populated in the
 * parent. Output: "@@SP OP arg=A iters=I maps=M wall_us=W/op cpu_self_us=S/op cpu_child_us=C/op" (CPU from getrusage:
 * self = user+sys of this process, child = user+sys of reaped children). No timing in the child loops.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096ul
#define WIN 16ul

static int g_fd = -1;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t ru_ns(int who)
{
	struct rusage r;
	getrusage(who, &r);
	return ((uint64_t)r.ru_utime.tv_sec + (uint64_t)r.ru_stime.tv_sec) * 1000000000ull +
	       ((uint64_t)r.ru_utime.tv_usec + (uint64_t)r.ru_stime.tv_usec) * 1000ull;
}
static void die(const char *m)
{
	fprintf(stderr, "spawnprice: %s: %s\n", m, strerror(errno));
	exit(1);
}
static int nmaps(void)
{
	FILE *f = fopen("/proc/self/maps", "r");
	int n = 0, c;
	if (!f)
		return -1;
	while ((c = getc(f)) != EOF)
		n += c == '\n';
	fclose(f);
	return n;
}
static int fx(_Atomic uint32_t *a, int op, uint32_t v)
{
	return (int)syscall(SYS_futex, a, op, v, NULL, NULL, 0);
}

/* MAPS shared windows of WIN pages (one memfd, its own offset each), a hole after each one */
static char *g_base;
static unsigned long g_nwin;
static void make_windows(long want)
{
	const long have = nmaps();
	g_nwin = want > have ? (unsigned long)(want - have) : 0;
	if (!g_nwin)
		return;
	if (ftruncate(g_fd, (off_t)(g_nwin * WIN * PG)))
		die("ftruncate");
	g_base = mmap(NULL, g_nwin * (WIN + 1) * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (g_base == MAP_FAILED)
		die("reserve");
	for (unsigned long i = 0; i < g_nwin; i++) {
		char *w = g_base + i * (WIN + 1) * PG;
		if (mmap(w, WIN * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED | MAP_POPULATE, g_fd, (off_t)(i * WIN * PG)) != w)
			die("window");
		munmap(w + WIN * PG, PG);      /* the hole */
	}
}
static void touch_windows(void)
{
	for (unsigned long i = 0; i < g_nwin; i++)
		((volatile char *)g_base)[i * (WIN + 1) * PG] += 1;
}

static void report(const char *op, long arg, long iters, uint64_t w, uint64_t s, uint64_t c, long per)
{
	const double d = (double)iters * (double)per;
	printf("@@SP %s arg=%ld iters=%ld maps=%d wall_us=%.2f cpu_self_us=%.2f cpu_child_us=%.2f\n", op, arg, iters, nmaps(),
	       (double)w / 1e3 / d, (double)s / 1e3 / d, (double)c / 1e3 / d);
	fflush(stdout);
}

static void op_fork(const char *op, long maps, long iters)
{
	const int touch = !strcmp(op, "forkt"), two = !strcmp(op, "fork2");
	make_windows(maps);
	const uint64_t s0 = ru_ns(RUSAGE_SELF), c0 = ru_ns(RUSAGE_CHILDREN), t0 = now_ns();
	for (long i = 0; i < iters; i++) {
		const pid_t p = fork();
		if (p < 0)
			die("fork");
		if (!p) {
			if (touch)
				touch_windows();
			if (two) {
				const pid_t q = fork();
				if (q < 0)
					_exit(2);
				if (!q)
					_exit(0);
				int st;
				waitpid(q, &st, 0);
			}
			_exit(0);
		}
		int st;
		if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st))
			die("child");
	}
	report(op, maps, iters, now_ns() - t0, ru_ns(RUSAGE_SELF) - s0, ru_ns(RUSAGE_CHILDREN) - c0, 1);
}

static void op_mmap(long calls, long iters)
{
	const unsigned long sz = 19 * PG;
	if (ftruncate(g_fd, (off_t)(calls * sz)))
		die("ftruncate");
	char *b = mmap(NULL, (unsigned long)calls * (sz + PG), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (b == MAP_FAILED)
		die("reserve");
	uint64_t tm = 0, tu = 0;
	const uint64_t s0 = ru_ns(RUSAGE_SELF);
	for (long it = 0; it < iters; it++) {
		const uint64_t a = now_ns();
		for (long i = 0; i < calls; i++)
			if (mmap(b + i * (sz + PG), sz, PROT_READ, MAP_SHARED | MAP_FIXED, g_fd, (off_t)(i * sz)) == MAP_FAILED)
				die("mmap");
		const uint64_t m = now_ns();
		for (long i = 0; i < calls; i++)
			munmap(b + i * (sz + PG), sz);
		tm += m - a;
		tu += now_ns() - m;
	}
	const uint64_t s = ru_ns(RUSAGE_SELF) - s0;
	printf("@@SP mmap arg=%ld iters=%ld mmap_us=%.3f munmap_us=%.3f cpu_self_us=%.3f (per call, mmap+munmap pair for cpu)\n", calls,
	       iters, (double)tm / 1e3 / (double)(iters * calls), (double)tu / 1e3 / (double)(iters * calls),
	       (double)s / 1e3 / (double)(iters * calls));
	fflush(stdout);
}

/* announce: shared page with one bell / zreq / zdone triple per helper */
struct slot {
	_Atomic uint32_t bell, zreq, zdone, quit;
	char pad[64 - 16];
};
static struct slot *g_sl;
static char *g_page;
static void *helper(void *a)
{
	struct slot *s = a;
	for (;;) {
		const uint32_t b = atomic_load(&s->bell);
		const uint32_t r = atomic_load(&s->zreq);
		if (atomic_load(&s->quit))
			return NULL;
		if (atomic_load(&s->zdone) != r) {
			if (mmap(g_page, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != g_page)
				_exit(3);
			atomic_store(&s->zdone, r);
			fx(&s->zdone, FUTEX_WAKE, INT32_MAX);
			continue;
		}
		if (atomic_load(&s->bell) == b)
			fx(&s->bell, FUTEX_WAIT, b);
	}
}
static void op_announce(long procs, long iters, long maps)
{
	g_sl = mmap(NULL, (unsigned long)procs * sizeof *g_sl, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_sl == MAP_FAILED)
		die("slots");
	make_windows(maps);           /* each helper process inherits these, like a live guest process */
	g_page = mmap(NULL, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pid_t *pid = calloc((size_t)procs, sizeof *pid);
	for (long i = 0; i < procs; i++) {
		pid[i] = fork();
		if (pid[i] < 0)
			die("fork");
		if (!pid[i]) {
			pthread_t t;
			if (pthread_create(&t, NULL, helper, &g_sl[i]))
				_exit(4);
			pthread_join(t, NULL);
			_exit(0);
		}
	}
	usleep(200000);
	const uint64_t s0 = ru_ns(RUSAGE_SELF), t0 = now_ns();
	for (long it = 1; it <= iters; it++) {
		for (long i = 0; i < procs; i++) {
			atomic_store(&g_sl[i].zreq, (uint32_t)it);
			atomic_fetch_add(&g_sl[i].bell, 1);
			fx(&g_sl[i].bell, FUTEX_WAKE, 1);
		}
		for (long i = 0; i < procs; i++) {
			uint32_t d;
			while ((d = atomic_load(&g_sl[i].zdone)) != (uint32_t)it)
				fx(&g_sl[i].zdone, FUTEX_WAIT, d);
		}
	}
	const uint64_t w = now_ns() - t0, s = ru_ns(RUSAGE_SELF) - s0;
	for (long i = 0; i < procs; i++) {
		atomic_store(&g_sl[i].quit, 1);
		atomic_fetch_add(&g_sl[i].bell, 1);
		fx(&g_sl[i].bell, FUTEX_WAKE, 1);
	}
	const uint64_t c0 = ru_ns(RUSAGE_CHILDREN);
	for (long i = 0; i < procs; i++) {
		int st;
		waitpid(pid[i], &st, 0);
	}
	const uint64_t c = ru_ns(RUSAGE_CHILDREN) - c0;   /* all helper CPU (they ran the whole test) */
	printf("@@SP announce arg=%ld iters=%ld helper_maps=%lu wall_us=%.2f per_proc_us=%.2f caller_cpu_us=%.2f helpers_cpu_us=%.2f "
	       "(per announcement)\n", procs, iters, g_nwin, (double)w / 1e3 / (double)iters, (double)w / 1e3 / (double)iters / (double)procs,
	       (double)s / 1e3 / (double)iters, (double)c / 1e3 / (double)iters);
	fflush(stdout);
	free(pid);
}

static char *g_kw;
static unsigned long g_kn;
static void segv(int sig, siginfo_t *si, void *uc)
{
	(void)sig;
	(void)uc;
	const uintptr_t a = (uintptr_t)si->si_addr, b = (uintptr_t)g_kw;
	if (a < b || a >= b + g_kn * WIN * PG)
		_exit(5);
	const unsigned long i = (a - b) / (WIN * PG);
	if (mmap(g_kw + i * WIN * PG, WIN * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_fd, (off_t)(i * WIN * PG)) == MAP_FAILED)
		_exit(6);
}
static void op_kfault(long faults, long iters)
{
	g_kn = (unsigned long)faults;
	if (ftruncate(g_fd, (off_t)(g_kn * WIN * PG)))
		die("ftruncate");
	struct sigaction sa = { .sa_sigaction = segv, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	g_kw = mmap(NULL, g_kn * WIN * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	for (unsigned long i = 0; i < g_kn; i++)
		((volatile char *)g_kw)[i * WIN * PG] = 0;   /* make the file pages exist (faults once more below) */
	uint64_t w = 0;
	const uint64_t s0 = ru_ns(RUSAGE_SELF);
	for (long it = 0; it < iters; it++) {
		if (mmap(g_kw, g_kn * WIN * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != g_kw)
			die("reset");
		const uint64_t t0 = now_ns();
		for (unsigned long i = 0; i < g_kn; i++)
			(void)((volatile char *)g_kw)[i * WIN * PG];
		w += now_ns() - t0;
	}
	const uint64_t s = ru_ns(RUSAGE_SELF) - s0;
	printf("@@SP kfault arg=%ld iters=%ld wall_us=%.3f cpu_self_us=%.3f (per fault: SIGSEGV + mmap + refault; cpu includes the resets)\n",
	       faults, iters, (double)w / 1e3 / (double)(iters * faults), (double)s / 1e3 / (double)(iters * faults));
	fflush(stdout);
}

static void pp_wait(_Atomic uint32_t *w, uint32_t want, long spin)
{
	for (long i = 0; i < spin; i++)
		if (atomic_load(w) == want)
			return;
	uint32_t v;
	while ((v = atomic_load(w)) != want)
		fx(w, FUTEX_WAIT, v);
}
static void op_pingpong(long spin, long iters)
{
	_Atomic uint32_t *w = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (w == MAP_FAILED)
		die("page");
	const pid_t p = fork();
	if (p < 0)
		die("fork");
	if (!p) {
		for (uint32_t i = 1; i <= (uint32_t)iters; i++) {
			pp_wait(&w[0], i, spin);
			atomic_store(&w[16], i);
			fx(&w[16], FUTEX_WAKE, 1);
		}
		_exit(0);
	}
	const uint64_t s0 = ru_ns(RUSAGE_SELF), t0 = now_ns();
	for (uint32_t i = 1; i <= (uint32_t)iters; i++) {
		atomic_store(&w[0], i);
		fx(&w[0], FUTEX_WAKE, 1);
		pp_wait(&w[16], i, spin);
	}
	const uint64_t t = now_ns() - t0, s = ru_ns(RUSAGE_SELF) - s0;
	int st;
	waitpid(p, &st, 0);
	printf("@@SP pingpong arg=%ld iters=%ld rtt_us=%.2f caller_cpu_us=%.2f child_cpu_us=%.2f (per round trip)\n", spin, iters,
	       (double)t / 1e3 / (double)iters, (double)s / 1e3 / (double)iters, (double)ru_ns(RUSAGE_CHILDREN) / 1e3 / (double)iters);
	fflush(stdout);
}
/* stublife PAGES ITERS [MAPS]: one ring stub's life, natively (perf 13:3x). A small parent forks a child (fork price:
   the parent's CPU); the child maps MAPS shared memfd windows of PAGES/MAPS pages each and read-faults every page
   (fault-around fills up to 16 PTEs per fault), reports its own CPU and minor faults (getrusage SELF) through a
   pipe and blocks; the parent SIGKILLs it (as the host's as_kill does) and reaps it with wait4: exit and mm teardown
   = the child's total CPU minus what it reported. */
static void op_stublife(long pages, long iters, long maps)
{
	if (maps < 1)
		maps = 110;
	const long per = pages / maps > 0 ? pages / maps : 1;
	if (ftruncate(g_fd, (off_t)(maps * per * (long)PG)))
		die("ftruncate");
	uint64_t fork_ns = 0, setup_ns = 0, exit_ns = 0, k2r_ns = 0;
	long setup_flt = 0, exit_flt = 0;
	for (long i = 0; i < iters; i++) {
		int pp[2];
		if (pipe(pp))
			die("pipe");
		const uint64_t s0 = ru_ns(RUSAGE_SELF);
		const pid_t p = fork();
		if (p < 0)
			die("fork");
		if (!p) {
			close(pp[0]);
			char *b = mmap(NULL, (size_t)(maps * (per + 1)) * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
			if (b == MAP_FAILED)
				_exit(3);
			volatile char sink = 0;
			for (long m = 0; m < maps; m++) {
				char *w = b + m * (per + 1) * PG;
				if (mmap(w, per * PG, PROT_READ, MAP_SHARED | MAP_FIXED, g_fd, (off_t)(m * per * (long)PG)) != w)
					_exit(4);
				for (long q = 0; q < per; q++)
					sink += w[q * PG];
			}
			(void)sink;
			struct rusage r;
			getrusage(RUSAGE_SELF, &r);
			uint64_t v[2] = { ((uint64_t)r.ru_utime.tv_sec + (uint64_t)r.ru_stime.tv_sec) * 1000000000ull +
					  ((uint64_t)r.ru_utime.tv_usec + (uint64_t)r.ru_stime.tv_usec) * 1000ull, (uint64_t)r.ru_minflt };
			if (write(pp[1], v, sizeof v) != (ssize_t)sizeof v)
				_exit(5);
			for (;;)
				pause();
		}
		fork_ns += ru_ns(RUSAGE_SELF) - s0;
		close(pp[1]);
		uint64_t v[2];
		if (read(pp[0], v, sizeof v) != (ssize_t)sizeof v)
			die("child report");
		close(pp[0]);
		const uint64_t t0 = now_ns();
		kill(p, SIGKILL);
		int st;
		struct rusage r;
		if (wait4(p, &st, 0, &r) != p)
			die("wait4");
		k2r_ns += now_ns() - t0;
		const uint64_t tot = ((uint64_t)r.ru_utime.tv_sec + (uint64_t)r.ru_stime.tv_sec) * 1000000000ull +
				     ((uint64_t)r.ru_utime.tv_usec + (uint64_t)r.ru_stime.tv_usec) * 1000ull;
		setup_ns += v[0];
		exit_ns += tot > v[0] ? tot - v[0] : 0;
		setup_flt += (long)v[1];
		exit_flt += r.ru_minflt - (long)v[1];
	}
	printf("@@SP stublife pages=%ld maps=%ld iters=%ld fork_parent_us=%.2f child_setup_us=%.2f child_setup_minflt=%.1f "
	       "exit_teardown_us=%.2f exit_minflt=%.1f kill_to_reap_us=%.2f (per stub)\n", maps * per, maps, iters,
	       (double)fork_ns / 1e3 / iters, (double)setup_ns / 1e3 / iters, (double)setup_flt / iters,
	       (double)exit_ns / 1e3 / iters, (double)exit_flt / iters, (double)k2r_ns / 1e3 / iters);
	fflush(stdout);
}

/* sig ITERS: tgkill(self, SIGUSR1) with an empty SA_SIGINFO handler: signal delivery + sigreturn, natively */
static void nop_handler(int s, siginfo_t *si, void *uc)
{
	(void)s; (void)si; (void)uc;
}
static void op_sig(long iters)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = nop_handler;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &sa, NULL);
	const pid_t me = getpid(), t = (pid_t)syscall(SYS_gettid);
	const uint64_t s0 = ru_ns(RUSAGE_SELF), t0 = now_ns();
	for (long i = 0; i < iters; i++)
		syscall(SYS_tgkill, me, t, SIGUSR1);
	report("sig", 0, iters, now_ns() - t0, ru_ns(RUSAGE_SELF) - s0, 0, 1);
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: spawnprice fork|forkt|fork2|mmap|announce|kfault|pingpong|stublife|sig ARG ITERS [MAPS for announce, stublife]\n");
		return 2;
	}
	const long arg = atol(argv[2]), iters = atol(argv[3]);
	g_fd = memfd_create("spawnprice", 0);
	if (g_fd < 0)
		die("memfd_create");
	if (!strcmp(argv[1], "fork") || !strcmp(argv[1], "forkt") || !strcmp(argv[1], "fork2"))
		op_fork(argv[1], arg, iters);
	else if (!strcmp(argv[1], "mmap"))
		op_mmap(arg, iters);
	else if (!strcmp(argv[1], "announce"))
		op_announce(arg, iters, argc > 4 ? atol(argv[4]) : 0);
	else if (!strcmp(argv[1], "pingpong"))
		op_pingpong(arg, iters);
	else if (!strcmp(argv[1], "kfault"))
		op_kfault(arg, iters);
	else if (!strcmp(argv[1], "stublife"))
		op_stublife(arg, iters, argc > 4 ? atol(argv[4]) : 0);
	else if (!strcmp(argv[1], "sig"))
		op_sig(iters);
	else
		return 2;
	return 0;
}
