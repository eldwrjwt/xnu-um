/*
 * swprice: Linux price of one voluntary context switch (futex sleep / wake hand-off) as the ring runtime pays it,
 * one ingredient added per step (coordinator 2026-12-26 20:0x: the desktop's unpriced stub system time; hostcost's
 * futex2x price, 3.6-4.0 us, was taken with a private futex in one process on free cpus). Linux only, host only.
 *   swprice [SECS_PER_RUN 1] [REPS 5]
 * Steps (each adds one ingredient to the one before):
 *   1 priv    two threads of one process, FUTEX_WAIT/WAKE_PRIVATE (keyed by mm + address, no page lookup; hostcost futex2x)
 *   2 shm     two processes, FUTEX_WAIT/WAKE (shared) on a MAP_SHARED memfd page (the stub's ring words)
 *   3 shmN    the driver serves SW_N [300] processes round-robin, one shared word each (every wake switches mm)
 *   4 seccomp step 3 with a stub-like seccomp filter (arch, ip, nr, futex op and address checks; allow) in the
 *             SW_N processes (ring stubs run every syscall through theirs)
 *   5 busy    step 4 with one spinning process on every allowed cpu (the cpus are full, as in a desktop boot)
 * Placements (from the allowed cpus and /sys topology): same (driver and peers on one cpu), sib (SMT siblings),
 * other (two physical cores). Every rep runs all placements x steps, the step order rotated per rep.
 * Accounting: each participant thread reads getrusage(RUSAGE_THREAD) after the start barrier and after the stop, so
 * set-up (fork, mapping, filter install) is excluded; spinners are not counted. Per run:
 *   "@@PERF sw rep R place P step S hand H sys_per_vsw_ns X user_per_vsw_ns U vsw_per_hand V ivsw_per_hand I
 *    wall_per_hand_ns W"
 * H = hand-offs (one wake + one wait), X = participants' system time / their voluntary switches.
 * Then "@@PERF swsum place P step S median ... min ... max ..." of X over the reps.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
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

#define MAXN 1024
#define STRIDE 16 /* uint32 words per slot: one 64-byte line each */

struct acct {
	_Atomic uint64_t sys_ns, user_ns, vsw, ivsw;
};
struct shared {
	_Atomic uint32_t stop, ready, go;
	_Atomic uint64_t hand;
	struct acct acct;
	_Atomic uint32_t drv[STRIDE];
	_Atomic uint32_t word[MAXN][STRIDE];
};

static struct shared *g;
static double g_secs = 1.0;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static long fx(_Atomic uint32_t *a, int op, uint32_t v)
{
	struct timespec to = { 0, 50 * 1000 * 1000 }; /* 50 ms: never hang on a lost wake */
	return syscall(SYS_futex, a, op, v, (op & ~FUTEX_PRIVATE_FLAG) == FUTEX_WAIT ? &to : NULL, NULL, 0);
}
static void pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	sched_setaffinity(0, sizeof(s), &s);
}
struct snap {
	uint64_t s, u, v, i;
};
static struct snap tsnap(void)
{
	struct rusage r;
	struct snap x;
	getrusage(RUSAGE_THREAD, &r);
	x.s = (uint64_t)r.ru_stime.tv_sec * 1000000000ull + (uint64_t)r.ru_stime.tv_usec * 1000ull;
	x.u = (uint64_t)r.ru_utime.tv_sec * 1000000000ull + (uint64_t)r.ru_utime.tv_usec * 1000ull;
	x.v = (uint64_t)r.ru_nvcsw;
	x.i = (uint64_t)r.ru_nivcsw;
	return x;
}
static void account(struct snap a)
{
	struct snap b = tsnap();
	atomic_fetch_add(&g->acct.sys_ns, b.s - a.s);
	atomic_fetch_add(&g->acct.user_ns, b.u - a.u);
	atomic_fetch_add(&g->acct.vsw, b.v - a.v);
	atomic_fetch_add(&g->acct.ivsw, b.i - a.i);
}

/* a stub-like filter: arch, instruction pointer window, syscall nr chain, futex op and address range; allow all */
static void install_filter(void)
{
	uint64_t lo = (uint64_t)(uintptr_t)g, hi = lo + sizeof(*g);
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x7fff, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_rt_sigreturn, 12, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_restart_syscall, 11, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_mmap, 10, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_munmap, 9, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_mprotect, 8, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_futex, 0, 7),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
		BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, FUTEX_WAKE, 5, 0),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(lo >> 32), 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)lo, 0, 1),
		BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, (uint32_t)hi, 0, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog p = { (unsigned short)(sizeof(f) / sizeof(f[0])), f };
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &p)) {
		perror("swprice: seccomp");
		_exit(3);
	}
}

/* peer: wait for its word, clear it, post the driver word, wake the driver */
static void peer_loop(_Atomic uint32_t *w, int op_wait, int op_wake)
{
	atomic_fetch_add(&g->ready, 1);
	while (!atomic_load(&g->go))
		usleep(100);
	struct snap a = tsnap();
	while (!atomic_load(&g->stop)) {
		if (atomic_load(w) == 0) {
			fx(w, op_wait, 0);
			continue;
		}
		atomic_store(w, 0);
		atomic_fetch_add(&g->drv[0], 1);
		fx(&g->drv[0], op_wake, 1);
	}
	account(a);
}
struct pa {
	int cpu;
};
static void *peer_thread(void *v)
{
	pin(((struct pa *)v)->cpu);
	peer_loop(&g->word[0][0], FUTEX_WAIT_PRIVATE, FUTEX_WAKE_PRIVATE);
	return NULL;
}

/* driver: post word i, wake it, sleep until the driver word moves; hand-offs counted per wake that is answered */
static void driver(int n, int op_wait, int op_wake, int nready)
{
	while (atomic_load(&g->ready) < (uint32_t)nready)
		usleep(200);
	atomic_store(&g->go, 1);
	usleep(2000);
	struct snap a = tsnap();
	uint64_t t0 = now_ns(), end = t0 + (uint64_t)(g_secs * 1e9), h = 0;
	int i = 0;
	while (now_ns() < end) {
		uint32_t seen = atomic_load(&g->drv[0]);
		atomic_store(&g->word[i][0], 1);
		fx(&g->word[i][0], op_wake, 1);
		while (atomic_load(&g->drv[0]) == seen && now_ns() < end + 100000000ull)
			fx(&g->drv[0], op_wait, seen);
		h += 2;
		i = (i + 1) % n;
	}
	uint64_t t1 = now_ns();
	account(a);
	atomic_store(&g->hand, h);
	atomic_store(&g->stop, 1);
	for (int k = 0; k < n; k++) {
		atomic_store(&g->word[k][0], 1);
		fx(&g->word[k][0], op_wake, 1);
	}
	atomic_store(&g->drv[1], (uint32_t)((t1 - t0) / 1000)); /* wall us */
}

struct res {
	double x, y, z, u, v, i, w;
	uint64_t h;
};
static int cmpd(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static struct res run(int step, int cdrv, int cpeer, int nproc, const int *cpus, int ncpu)
{
	memset((void *)g, 0, sizeof(*g));
	pid_t kids[MAXN + 64];
	int nk = 0;
	if (step == 5)
		for (int c = 0; c < ncpu; c++) {
			pid_t p = fork();
			if (p == 0) {
				pin(cpus[c]);
				while (!atomic_load(&g->stop))
					;
				_exit(0);
			}
			kids[nk++] = p;
		}
	pin(cdrv);
	if (step == 1) {
		pthread_t t;
		struct pa a = { cpeer };
		pthread_create(&t, NULL, peer_thread, &a);
		driver(1, FUTEX_WAIT_PRIVATE, FUTEX_WAKE_PRIVATE, 1);
		pthread_join(t, NULL);
	} else {
		int n = step == 2 ? 1 : nproc;
		for (int k = 0; k < n; k++) {
			pid_t p = fork();
			if (p == 0) {
				pin(cpeer);
				if (step >= 4)
					install_filter();
				peer_loop(&g->word[k][0], FUTEX_WAIT, FUTEX_WAKE);
				_exit(0);
			}
			kids[nk++] = p;
		}
		driver(n, FUTEX_WAIT, FUTEX_WAKE, n);
	}
	atomic_store(&g->stop, 1);
	for (int k = 0; k < nk; k++)
		waitpid(kids[k], NULL, 0);
	struct res r;
	r.h = atomic_load(&g->hand);
	double vsw = (double)atomic_load(&g->acct.vsw), h = r.h ? (double)r.h : 1;
	r.x = vsw > 0 ? (double)atomic_load(&g->acct.sys_ns) / vsw : 0;
	r.u = vsw > 0 ? (double)atomic_load(&g->acct.user_ns) / vsw : 0;
	double sw = vsw + (double)atomic_load(&g->acct.ivsw);
	r.y = sw > 0 ? (double)atomic_load(&g->acct.sys_ns) / sw : 0;
	r.z = (double)atomic_load(&g->acct.sys_ns) / h;
	r.v = vsw / h;
	r.i = (double)atomic_load(&g->acct.ivsw) / h;
	r.w = (double)atomic_load(&g->drv[1]) * 1000.0 / h;
	return r;
}

static int sib_of(int c, const int *cpus, int ncpu, int want_sib)
{
	char path[128], buf[128];
	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", c);
	FILE *f = fopen(path, "r");
	if (!f || !fgets(buf, sizeof(buf), f)) {
		if (f)
			fclose(f);
		return -1;
	}
	fclose(f);
	int sib[8], ns = 0;
	for (char *p = buf; *p && ns < 8;) {
		char *e;
		long v = strtol(p, &e, 10);
		if (e == p)
			break;
		if (*e == '-') { /* a-b range */
			long v2 = strtol(e + 1, &e, 10);
			for (long k = v; k <= v2 && ns < 8; k++)
				sib[ns++] = (int)k;
		} else
			sib[ns++] = (int)v;
		p = (*e == ',') ? e + 1 : e;
		if (*e != ',')
			break;
	}
	for (int k = 0; k < ncpu; k++) {
		int in = 0;
		for (int j = 0; j < ns; j++)
			in |= sib[j] == cpus[k];
		if (cpus[k] == c)
			continue;
		if (want_sib && in)
			return cpus[k];
		if (!want_sib && !in)
			return cpus[k];
	}
	return -1;
}

int main(int argc, char **argv)
{
	if (argc > 1)
		g_secs = atof(argv[1]);
	int reps = argc > 2 ? atoi(argv[2]) : 5;
	int nproc = getenv("SW_N") ? atoi(getenv("SW_N")) : 300;
	if (nproc < 1 || nproc > MAXN)
		nproc = 300;
	int fd = memfd_create("swprice", 0);
	if (fd < 0 || ftruncate(fd, (off_t)((sizeof(struct shared) + 4095) & ~4095ul))) {
		perror("swprice: memfd");
		return 1;
	}
	g = mmap(NULL, sizeof(*g), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (g == MAP_FAILED) {
		perror("swprice: mmap");
		return 1;
	}
	cpu_set_t s;
	sched_getaffinity(0, sizeof(s), &s);
	int cpus[64], ncpu = 0;
	for (int c = 0; c < 64; c++)
		if (CPU_ISSET(c, &s))
			cpus[ncpu++] = c;
	if (ncpu < 1)
		return 1;
	int c0 = cpus[0];
	const char *pname[3] = { "same", "sib", "other" };
	int peer[3] = { c0, sib_of(c0, cpus, ncpu, 1), sib_of(c0, cpus, ncpu, 0) };
	const char *sname[6] = { "", "priv", "shm", "shmN", "seccomp", "busy" };
	printf("@@PERF swcfg cpus=%d driver=%d peers same=%d sib=%d other=%d nproc=%d secs=%.2f reps=%d\n", ncpu, c0,
	       peer[0], peer[1], peer[2], nproc, g_secs, reps);
	fflush(stdout);
	static double X[3][6][64], Y[3][6][64];
	for (int r = 0; r < reps && r < 64; r++)
		for (int k = 0; k < 5; k++) {
			int step = 1 + (k + r) % 5;
			for (int pl = 0; pl < 3; pl++) {
				if (peer[pl] < 0)
					continue;
				struct res x = run(step, c0, peer[pl], nproc, cpus, ncpu);
				X[pl][step][r] = x.x;
				Y[pl][step][r] = x.y;
				printf("@@PERF sw rep %d place %s step %d %s hand %llu sys_per_vsw_ns %.0f sys_per_sw_ns %.0f sys_per_hand_ns %.0f user_per_vsw_ns %.0f "
				       "vsw_per_hand %.3f ivsw_per_hand %.3f wall_per_hand_ns %.0f\n",
				       r, pname[pl], step, sname[step], (unsigned long long)x.h, x.x, x.y, x.z, x.u, x.v, x.i, x.w);
				fflush(stdout);
			}
		}
	for (int pl = 0; pl < 3; pl++)
		for (int st = 1; st <= 5; st++) {
			if (peer[pl] < 0)
				continue;
			int n = reps < 64 ? reps : 64;
			double v[64];
			memcpy(v, X[pl][st], sizeof(double) * (size_t)n);
			qsort(v, (size_t)n, sizeof(double), cmpd);
			double w[64];
			memcpy(w, Y[pl][st], sizeof(double) * (size_t)n);
			qsort(w, (size_t)n, sizeof(double), cmpd);
			printf("@@PERF swsum place %s step %d %s per-vsw median %.0f min %.0f max %.0f; per-switch (vol+invol) "
			       "median %.0f min %.0f max %.0f ns\n",
			       pname[pl], st, sname[st], v[n / 2], v[0], v[n - 1], w[n / 2], w[0], w[n - 1]);
		}
	return 0;
}
