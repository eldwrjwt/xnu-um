/*
 * hostcost: Linux unit costs of the host operations the ring runtime uses (coordinator 2026-12-26 06:4x: split the
 * desktop's Linux kernel time by cause as counts x measured unit costs; kernel samples need root here). Linux only.
 *   hostcost [SECS_PER_OP 2]   prints per op: "@@PERF hc OP wall_ns= sys_ns= user_ns= n=" (per op; sys / user from
 *   getrusage of the whole process, so threads are included)
 * Ops:
 *   sigsys       seccomp SECCOMP_RET_TRAP on getppid + an empty SIGSYS handler + sigreturn (the stub's syscall trap)
 *   signal       tgkill(self, SIGUSR1) + empty handler + sigreturn (plain signal delivery)
 *   futex2       two threads on ONE cpu hand a token back and forth with FUTEX_WAKE / FUTEX_WAIT (per handoff: one
 *                wake, one wait, one context switch; the ring's sleep/wake path)
 *   futex2x      the same on two cpus (the wake crosses cpus: IPI + idle exit)
 *   anonfault    first write to a fresh private anonymous page (64 MiB, per page; Linux fills it)
 *   shmfault     first write to a fresh page of a MAP_SHARED memfd mapping (per page; how stubs see guest memory)
 *   mmap         mmap + munmap of one 4 KiB MAP_SHARED memfd page (per pair; the host mapping ops)
 *   mprotect     mprotect of one 4 KiB page, alternating R / RW (per call)
 *   fork         fork + _exit + waitpid of this small process (per process; stubs are forked by the zygote)
 *   futex2xl     futex2x with a spinning thread on each of the two cpus (run-queue contention, like a busy VM)
 *   mmapmt       mmap + munmap pair while a sibling thread spins on the other cpu (the mm is live there: TLB
 *                shootdown IPIs, as in a multi-threaded stub)
 *   bigproc      a desktop-sized stub: fork, 877 MAP_SHARED windows of a populated memfd (HC_BIGMB MiB, default 128,
 *                all pages touched), exit; bigproc_detail splits fork / create / exit sys and gives VmPTE
 *   thread       pthread_create + exit + pthread_join (per thread; stub threads for guest threads)
 *   getppid      the null syscall (reference)
 * Coordinator 08:4x (price the vCPU threads' non-futex calls of the desk diag): per call / cycle
 *   getpid       getpid (cpu.c tgkill_ calls it before every tgkill; glibc does not cache it)
 *   kick         getpid + tgkill(UM_SIG_IRQ-like realtime signal) to a thread spinning on the other cpu, the next
 *                kick only after its handler ran (cpu.c wake_cpu's kicked flag); sender cost; kick_detail splits
 *   poll0        poll(fd, 1, 0) on an empty pipe (mb_collect's poll rounds on a stub's done pipe)
 *   piperd       read of a 1-byte completion already in the pipe (mb_collect's read; clock around the read only)
 *   pipewake     a blocking pipe read woken by a write from the other cpu (per wake; mb_collect's last resort)
 *   yield        sched_yield with nothing else runnable on the cpu (XNU spin loops' op_host_yield)
 *   punch        free-page reporting's cycle on a populated 64 MiB memfd, one MAP_SHARED mapping: fallocate
 *                PUNCH_HOLE|KEEP_SIZE of HC_PUNCHPG pages (default 2), then the next write to each (fault + zero
 *                fill); per run; punch_detail splits punch / refault
 *   punchmt      punch while a sibling thread spins on the other cpu (the mm is live there: shootdown IPIs, as in
 *                the xnu-um process, whose other vCPU threads run)
 * HC_OPS=a,b,... runs only those ops.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <linux/falloc.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void ru(uint64_t *u, uint64_t *s)
{
	struct rusage r;
	getrusage(RUSAGE_SELF, &r);
	*u = (uint64_t)r.ru_utime.tv_sec * 1000000000ull + (uint64_t)r.ru_utime.tv_usec * 1000ull;
	*s = (uint64_t)r.ru_stime.tv_sec * 1000000000ull + (uint64_t)r.ru_stime.tv_usec * 1000ull;
}
static double g_secs = 2;
static volatile uint64_t g_sink;

static void h_empty(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si; (void)uc;
}

static long op_getppid(long n)
{
	for (long i = 0; i < n; i++)
		g_sink += (uint64_t)syscall(SYS_getppid);
	return n;
}

static long op_signal(long n)
{
	struct sigaction sa = { 0 };
	sa.sa_sigaction = h_empty;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &sa, NULL);
	pid_t p = getpid(), t = (pid_t)syscall(SYS_gettid);
	for (long i = 0; i < n; i++)
		syscall(SYS_tgkill, p, t, SIGUSR1);
	return n;
}

static int g_sigsys_on;
static long op_sigsys(long n)
{
	if (!g_sigsys_on) {
		struct sigaction sa = { 0 };
		sa.sa_sigaction = h_empty;
		sa.sa_flags = SA_SIGINFO;
		sigaction(SIGSYS, &sa, NULL);
		struct sock_filter f[] = {
			BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
			BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
			BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
			BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		};
		struct sock_fprog pr = { (unsigned short)(sizeof f / sizeof f[0]), f };
		if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &pr) != 0)
			return -1;
		g_sigsys_on = 1;
	}
	for (long i = 0; i < n; i++)
		syscall(SYS_getppid);   /* trapped: SIGSYS, the handler, sigreturn */
	return n;
}

static _Atomic uint32_t g_tok;
static volatile int g_stop;
static long g_hand;
static int futex(_Atomic uint32_t *a, int op, uint32_t v)
{
	return (int)syscall(SYS_futex, a, op, v, NULL, NULL, 0);
}
static void pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	sched_setaffinity(0, sizeof s, &s);
}
static int g_cpu[2];
static void *fside(void *v)
{
	uint32_t me = (uint32_t)(uintptr_t)v;
	pin(g_cpu[me]);
	while (!g_stop) {
		uint32_t t = atomic_load(&g_tok);
		if (t != me) {
			futex(&g_tok, FUTEX_WAIT_PRIVATE, t);
			continue;
		}
		atomic_store(&g_tok, 1 - me);
		futex(&g_tok, FUTEX_WAKE_PRIVATE, 1);
		if (me == 0)
			g_hand++;
	}
	atomic_store(&g_tok, 1 - me);
	futex(&g_tok, FUTEX_WAKE_PRIVATE, 1);
	return NULL;
}
static long run_futex(int cross)
{
	cpu_set_t s;
	sched_getaffinity(0, sizeof s, &s);
	int c[2] = { -1, -1 }, k = 0;
	for (int i = 0; i < CPU_SETSIZE && k < 2; i++)
		if (CPU_ISSET(i, &s))
			c[k++] = i;
	g_cpu[0] = c[0];
	g_cpu[1] = cross && c[1] >= 0 ? c[1] : c[0];
	g_stop = 0; g_hand = 0; atomic_store(&g_tok, 0);
	pthread_t a, b;
	pthread_create(&a, NULL, fside, (void *)0);
	pthread_create(&b, NULL, fside, (void *)1);
	usleep((useconds_t)(g_secs * 1e6));
	g_stop = 1;
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	sched_setaffinity(0, sizeof s, &s);
	return g_hand * 2;   /* handoffs (each side's turn) */
}

#define FAULT_MB 64
static long op_fault(int shared)
{
	size_t z = (size_t)FAULT_MB << 20;
	long n = 0;
	uint64_t e = now_ns() + (uint64_t)(g_secs * 1e9);
	while (now_ns() < e) {
		int fd = -1;
		if (shared) {
			fd = (int)syscall(SYS_memfd_create, "hc", 0);
			if (fd < 0 || ftruncate(fd, (off_t)z) != 0)
				return -1;
		}
		char *p = mmap(NULL, z, PROT_READ | PROT_WRITE, shared ? MAP_SHARED : (MAP_PRIVATE | MAP_ANONYMOUS), fd, 0);
		if (p == MAP_FAILED)
			return -1;
		for (size_t o = 0; o < z; o += 4096)
			p[o] = 1;
		munmap(p, z);
		if (fd >= 0)
			close(fd);
		n += (long)(z / 4096);
	}
	return n;
}
/* spinner threads (same process, pinned to cpu c): run-queue contention for futex2xl, an mm live on another cpu
 * (TLB shootdown IPIs on munmap / mprotect) for mmapmt */
static volatile int g_spin;
static void *spinner(void *v)
{
	pin((int)(intptr_t)v);
	while (g_spin)
		g_sink++;
	return NULL;
}
static int spin_start(pthread_t *t, int nt)
{
	cpu_set_t s;
	sched_getaffinity(0, sizeof s, &s);
	int c[2] = { -1, -1 }, k = 0;
	for (int i = 0; i < CPU_SETSIZE && k < 2; i++)
		if (CPU_ISSET(i, &s))
			c[k++] = i;
	g_spin = 1;
	for (int i = 0; i < nt; i++)
		pthread_create(&t[i], NULL, spinner, (void *)(intptr_t)(c[i % 2] >= 0 ? c[i % 2] : c[0]));
	return c[1];
}
static void spin_stop(pthread_t *t, int nt)
{
	g_spin = 0;
	for (int i = 0; i < nt; i++)
		pthread_join(t[i], NULL);
}
static long run_futex_loaded(void)
{
	pthread_t t[2];
	spin_start(t, 2);
	long n = run_futex(1);
	spin_stop(t, 2);
	return n;
}
/* bigproc: the life of a desktop-sized stub. Fork a child that maps BIG_VMAS separate MAP_SHARED windows of an
 * already-populated memfd (BIG_MB in all, non-contiguous offsets so the VMAs do not merge), touches every page, then
 * exits. Printed per process: create = fork (parent sys) + the child's map+touch sys; exit = the child's sys after
 * that (exit_mm teardown, from wait4); VmPTE of the child. Desk 064641: stubs average 877 VMAs (291880 maps / 333). */
#define BIG_VMAS 877
static long g_big_mb = 128;
static double g_big_fork, g_big_setup, g_big_exit, g_big_pte;
static long run_bigproc(void)
{
	size_t z = (size_t)g_big_mb << 20, ch = (z / BIG_VMAS) & ~(size_t)4095;
	int fd = (int)syscall(SYS_memfd_create, "hb", 0);
	if (fd < 0 || ftruncate(fd, (off_t)(2 * z)) != 0)
		return -1;
	char *w = mmap(NULL, 2 * z, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);   /* populate once: guest RAM exists */
	if (w == MAP_FAILED)
		return -1;
	for (size_t o = 0; o < 2 * z; o += 4096)
		w[o] = 1;
	munmap(w, 2 * z);
	long n = 0;
	g_big_fork = g_big_setup = g_big_exit = g_big_pte = 0;
	uint64_t e = now_ns() + (uint64_t)(g_secs * 1e9);
	while (now_ns() < e) {
		int pp[2];
		if (pipe(pp) != 0)
			return -1;
		uint64_t pu0, ps0, pu1, ps1;
		ru(&pu0, &ps0);
		pid_t p = fork();
		if (p == 0) {
			uint64_t u0, s0, u1, s1;
			ru(&u0, &s0);
			for (int i = 0; i < BIG_VMAS; i++) {
				char *q = mmap(NULL, ch, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(2 * (size_t)i * ch));
				if (q == MAP_FAILED)
					_exit(3);
				for (size_t o = 0; o < ch; o += 4096)
					q[o] = 2;
			}
			long pte = 0;
			FILE *f = fopen("/proc/self/status", "r");
			char l[128];
			while (f && fgets(l, sizeof l, f))
				if (!strncmp(l, "VmPTE:", 6))
					pte = atol(l + 6);
			if (f)
				fclose(f);
			ru(&u1, &s1);
			uint64_t msg[2] = { s1 - s0, (uint64_t)pte };
			if (write(pp[1], msg, sizeof msg) != (ssize_t)sizeof msg)
				_exit(4);
			_exit(0);
		}
		if (p < 0)
			return -1;
		ru(&pu1, &ps1);
		uint64_t msg[2] = { 0, 0 };
		close(pp[1]);
		if (read(pp[0], msg, sizeof msg) != (ssize_t)sizeof msg) {
			close(pp[0]);
			return -1;
		}
		close(pp[0]);
		struct rusage r;
		int st;
		if (wait4(p, &st, 0, &r) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
			return -1;
		uint64_t cs = (uint64_t)r.ru_stime.tv_sec * 1000000000ull + (uint64_t)r.ru_stime.tv_usec * 1000ull;
		g_big_fork += (double)(ps1 - ps0);
		g_big_setup += (double)msg[0];
		g_big_exit += cs > msg[0] ? (double)(cs - msg[0]) : 0;
		g_big_pte += (double)msg[1];
		n++;
	}
	close(fd);
	return n;
}
static long op_mmap(long n);
static long run_mmap_mt(void)
{
	pthread_t t[1];
	cpu_set_t s0;
	sched_getaffinity(0, sizeof s0, &s0);
	int c[2] = { -1, -1 }, k = 0;
	for (int i = 0; i < CPU_SETSIZE && k < 2; i++)
		if (CPU_ISSET(i, &s0))
			c[k++] = i;
	if (c[1] < 0)
		return -1;
	g_spin = 1;
	pthread_create(&t[0], NULL, spinner, (void *)(intptr_t)c[1]);   /* the mm is live on the other cpu */
	pin(c[0]);
	long n = 0;
	uint64_t e = now_ns() + (uint64_t)(g_secs * 1e9);
	while (now_ns() < e) {
		long r = op_mmap(20000);
		if (r < 0) {
			n = -1;
			break;
		}
		n += r;
	}
	spin_stop(t, 1);
	sched_setaffinity(0, sizeof s0, &s0);
	return n;
}
static long op_mmap(long n)
{
	int fd = (int)syscall(SYS_memfd_create, "hm", 0);
	if (fd < 0 || ftruncate(fd, 1 << 20) != 0)
		return -1;
	for (long i = 0; i < n; i++) {
		void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)((i & 255) * 4096));
		if (p == MAP_FAILED)
			return -1;
		munmap(p, 4096);
	}
	close(fd);
	return n;
}
static long op_mprotect(long n)
{
	char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return -1;
	p[0] = 1;
	for (long i = 0; i < n; i++)
		mprotect(p, 4096, (i & 1) ? PROT_READ | PROT_WRITE : PROT_READ);
	munmap(p, 4096);
	return n;
}
static long op_fork(long n)
{
	for (long i = 0; i < n; i++) {
		pid_t p = fork();
		if (p == 0)
			_exit(0);
		if (p < 0)
			return -1;
		waitpid(p, NULL, 0);
	}
	return n;
}
static void *t_empty(void *v)
{
	return v;
}
static long op_thread(long n)
{
	for (long i = 0; i < n; i++) {
		pthread_t t;
		if (pthread_create(&t, NULL, t_empty, NULL) != 0)
			return -1;
		pthread_join(t, NULL);
	}
	return n;
}

/* coordinator 08:4x ops (see the header) */
static long op_getpid(long n)
{
	for (long i = 0; i < n; i++)
		g_sink += (uint64_t)syscall(SYS_getpid);
	return n;
}
static long op_yield(long n)
{
	for (long i = 0; i < n; i++)
		sched_yield();
	return n;
}
static long op_poll0(long n)
{
	int p[2];
	if (pipe(p) != 0)
		return -1;
	struct pollfd f = { .fd = p[0], .events = POLLIN };
	for (long i = 0; i < n; i++)
		g_sink += (uint64_t)poll(&f, 1, 0);
	close(p[0]);
	close(p[1]);
	return n;
}
static double g_rd_ns;
static long op_piperd(long n)
{
	int p[2];
	if (pipe(p) != 0)
		return -1;
	char c = 1;
	for (long i = 0; i < n; i++) {
		if (write(p[1], &c, 1) != 1)
			return -1;
		uint64_t a = now_ns();
		if (read(p[0], &c, 1) != 1)
			return -1;
		g_rd_ns += (double)(now_ns() - a);
	}
	close(p[0]);
	close(p[1]);
	return n;
}
/* two cpus of the affinity mask (c[1] = -1 if only one) */
static void two_cpus(int c[2])
{
	cpu_set_t s;
	sched_getaffinity(0, sizeof s, &s);
	int k = 0;
	c[0] = c[1] = -1;
	for (int i = 0; i < CPU_SETSIZE && k < 2; i++)
		if (CPU_ISSET(i, &s))
			c[k++] = i;
}
static int g_pp[2][2], g_pcpu;
static void *pecho(void *v)
{
	(void)v;
	pin(g_pcpu);
	char c;
	while (read(g_pp[0][0], &c, 1) == 1 && c != 'q')
		if (write(g_pp[1][1], &c, 1) != 1)
			break;
	return NULL;
}
static long run_pipewake(void)
{
	int c[2];
	cpu_set_t s0;
	sched_getaffinity(0, sizeof s0, &s0);
	two_cpus(c);
	if (c[1] < 0 || pipe(g_pp[0]) != 0 || pipe(g_pp[1]) != 0)
		return -1;
	g_pcpu = c[1];
	pthread_t t;
	pthread_create(&t, NULL, pecho, NULL);
	pin(c[0]);
	long n = 0;
	char b = 1;
	uint64_t e = now_ns() + (uint64_t)(g_secs * 1e9);
	while (now_ns() < e) {
		if (write(g_pp[0][1], &b, 1) != 1 || read(g_pp[1][0], &b, 1) != 1)
			break;
		n += 2;   /* two blocking reads woken from the other cpu */
	}
	b = 'q';
	if (write(g_pp[0][1], &b, 1) != 1)
		return -1;
	pthread_join(t, NULL);
	for (int i = 0; i < 2; i++) {
		close(g_pp[i][0]);
		close(g_pp[i][1]);
	}
	sched_setaffinity(0, sizeof s0, &s0);
	return n;
}
static long g_punch_pg = 2;
static double g_punch_ns, g_refault_ns;
static long run_punch(int mt)
{
	size_t z = (size_t)FAULT_MB << 20, run = (size_t)g_punch_pg * 4096;
	pthread_t t[1];
	int c[2];
	cpu_set_t s0;
	sched_getaffinity(0, sizeof s0, &s0);
	two_cpus(c);
	if (mt && c[1] < 0)
		return -1;
	int fd = (int)syscall(SYS_memfd_create, "hp", 0);
	if (fd < 0 || ftruncate(fd, (off_t)z) != 0 || run == 0 || run > z)
		return -1;
	char *p = mmap(NULL, z, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return -1;
	for (size_t o = 0; o < z; o += 4096)
		p[o] = 1;
	if (mt) {
		g_spin = 1;
		pthread_create(&t[0], NULL, spinner, (void *)(intptr_t)c[1]);
		pin(c[0]);
	}
	long n = 0;
	size_t off = 0;
	g_punch_ns = g_refault_ns = 0;
	uint64_t e = now_ns() + (uint64_t)(g_secs * 1e9);
	while (now_ns() < e) {
		uint64_t a = now_ns();
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)run) != 0) {
			n = -1;
			break;
		}
		uint64_t b = now_ns();
		for (size_t o = 0; o < run; o += 4096)
			p[off + o] = 1;
		g_punch_ns += (double)(b - a);
		g_refault_ns += (double)(now_ns() - b);
		n++;
		off += run;
		if (off + run > z)
			off = 0;
	}
	if (mt) {
		spin_stop(t, 1);
		sched_setaffinity(0, sizeof s0, &s0);
	}
	munmap(p, z);
	close(fd);
	return n;
}
/* kick: the sender side of wake_cpu's tgkill(getpid(), tid, UM_SIG_IRQ) to a running vCPU thread */
static _Atomic int g_kicked;
static _Atomic int g_ktid;
static double g_kpid_ns, g_kkill_ns;
static void h_kick(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si; (void)uc;
	atomic_store(&g_kicked, 0);
}
static void *kspin(void *v)
{
	pin((int)(intptr_t)v);
	atomic_store(&g_ktid, (int)syscall(SYS_gettid));
	while (g_spin)
		g_sink++;
	return NULL;
}
static long run_kick(void)
{
	int c[2];
	cpu_set_t s0;
	sched_getaffinity(0, sizeof s0, &s0);
	two_cpus(c);
	if (c[1] < 0)
		return -1;
	int sig = SIGRTMIN + 3;
	struct sigaction sa = { 0 };
	sa.sa_sigaction = h_kick;
	sa.sa_flags = SA_SIGINFO;
	sigaction(sig, &sa, NULL);
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, sig);
	pthread_sigmask(SIG_BLOCK, &m, NULL);   /* only the spinner takes it (it is created with the mask cleared below) */
	pthread_t t;
	g_spin = 1;
	atomic_store(&g_ktid, 0);
	pthread_sigmask(SIG_UNBLOCK, &m, NULL);
	pthread_create(&t, NULL, kspin, (void *)(intptr_t)c[1]);
	pthread_sigmask(SIG_BLOCK, &m, NULL);
	pin(c[0]);
	while (!atomic_load(&g_ktid))
		;
	int tid = atomic_load(&g_ktid);
	long n = 0;
	g_kpid_ns = g_kkill_ns = 0;
	uint64_t e = now_ns() + (uint64_t)(g_secs * 1e9);
	while (now_ns() < e) {
		while (atomic_load(&g_kicked))
			;
		atomic_store(&g_kicked, 1);
		uint64_t a = now_ns();
		pid_t pid = (pid_t)syscall(SYS_getpid);
		uint64_t b = now_ns();
		if (syscall(SYS_tgkill, pid, tid, sig) != 0) {
			n = -1;
			break;
		}
		g_kkill_ns += (double)(now_ns() - b);
		g_kpid_ns += (double)(b - a);
		n++;
	}
	while (atomic_load(&g_kicked))
		;
	spin_stop(&t, 1);
	pthread_sigmask(SIG_UNBLOCK, &m, NULL);
	sched_setaffinity(0, sizeof s0, &s0);
	return n;
}

struct op { const char *name; long (*fn)(long); long batch; int kind; };
static const struct op ops[] = {
	{ "getppid", op_getppid, 100000, 0 }, { "signal", op_signal, 20000, 0 }, { "futex2", NULL, 0, 1 },
	{ "futex2x", NULL, 0, 2 },             { "anonfault", NULL, 0, 3 },      { "shmfault", NULL, 0, 4 },
	{ "mmap", op_mmap, 20000, 0 },         { "mprotect", op_mprotect, 50000, 0 }, { "fork", op_fork, 100, 0 },
	{ "thread", op_thread, 1000, 0 },
	{ "futex2xl", NULL, 0, 5 },            { "mmapmt", NULL, 0, 6 },          { "bigproc", NULL, 0, 7 },
	{ "getpid", op_getpid, 100000, 0 },   { "yield", op_yield, 100000, 0 },  { "poll0", op_poll0, 100000, 0 },
	{ "piperd", op_piperd, 50000, 0 },     { "pipewake", NULL, 0, 8 },        { "punch", NULL, 0, 9 },
	{ "punchmt", NULL, 0, 10 },            { "kick", NULL, 0, 11 },
	{ "sigsys", op_sigsys, 20000, 0 },     /* last: the filter stays installed for the rest of the process */
};

int main(int argc, char **argv)
{
	if (argc > 1)
		g_secs = atof(argv[1]);
	if (getenv("HC_BIGMB"))
		g_big_mb = atol(getenv("HC_BIGMB"));
	if (getenv("HC_PUNCHPG"))
		g_punch_pg = atol(getenv("HC_PUNCHPG"));
	const char *only = getenv("HC_OPS");
	for (unsigned k = 0; k < sizeof ops / sizeof ops[0]; k++) {
		const struct op *o = &ops[k];
		if (only && *only) {
			char want[64];
			snprintf(want, sizeof want, ",%s,", o->name);
			char list[1024];
			snprintf(list, sizeof list, ",%s,", only);
			if (!strstr(list, want))
				continue;
		}
		g_rd_ns = 0;
		uint64_t u0, s0, u1, s1, t0 = now_ns(), t1;
		ru(&u0, &s0);
		long n = 0;
		if (o->kind == 1 || o->kind == 2)
			n = run_futex(o->kind == 2);
		else if (o->kind == 5)
			n = run_futex_loaded();
		else if (o->kind == 7)
			n = run_bigproc();
		else if (o->kind == 6)
			n = run_mmap_mt();
		else if (o->kind == 8)
			n = run_pipewake();
		else if (o->kind == 9 || o->kind == 10)
			n = run_punch(o->kind == 10);
		else if (o->kind == 11)
			n = run_kick();
		else if (o->kind == 3 || o->kind == 4)
			n = op_fault(o->kind == 4);
		else {
			uint64_t e = t0 + (uint64_t)(g_secs * 1e9);
			while (now_ns() < e) {
				long r = o->fn(o->batch);
				if (r < 0) {
					n = -1;
					break;
				}
				n += r;
			}
		}
		t1 = now_ns();
		ru(&u1, &s1);
		if (n <= 0) {
			printf("@@PERF e hc %s failed errno=%d\n", o->name, errno);
			continue;
		}
		printf("@@PERF hc %s wall_ns=%.1f sys_ns=%.1f user_ns=%.1f n=%ld\n", o->name, (double)(t1 - t0) / (double)n,
		    (double)(s1 - s0) / (double)n, (double)(u1 - u0) / (double)n, n);
		if (o->kind == 7)
			printf("@@PERF hc bigproc_detail vmas=%d mb=%ld fork_sys_ns=%.0f create_sys_ns=%.0f exit_sys_ns=%.0f vmpte_kb=%.0f n=%ld\n",
			    BIG_VMAS, g_big_mb, g_big_fork / (double)n, g_big_setup / (double)n, g_big_exit / (double)n, g_big_pte / (double)n, n);
		if (o->kind == 9 || o->kind == 10)
			printf("@@PERF hc %s_detail pages=%ld punch_ns=%.1f refault_ns=%.1f refault_per_page_ns=%.1f n=%ld\n", o->name,
			    g_punch_pg, g_punch_ns / (double)n, g_refault_ns / (double)n, g_refault_ns / (double)n / (double)g_punch_pg, n);
		if (o->kind == 11)
			printf("@@PERF hc kick_detail getpid_ns=%.1f tgkill_ns=%.1f n=%ld\n", g_kpid_ns / (double)n, g_kkill_ns / (double)n, n);
		if (o->fn == op_piperd)
			printf("@@PERF hc piperd_detail read_ns=%.1f n=%ld\n", g_rd_ns / (double)n, n);
		fflush(stdout);
	}
	return 0;
}
