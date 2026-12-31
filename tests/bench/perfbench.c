/*
 * perfbench: xnu-um runtime microbenchmarks and throughput tests (performance agent).
 * One source for two targets:
 *   - macOS 26 x86_64 guest (clang-19 -target x86_64-apple-macos26.0, linked against a stub libSystem; dyld binds the
 *     real one at run time; build.sh);
 *   - Linux x86_64 native reference (the same code with the host libc; Mach tests are skipped there).
 *
 *   perfbench micro [-d DIR]          syscalls, Mach, fork/spawn/exec, pipe, faults, mmap, files, launches, cpu, memcpy
 *   perfbench tput  [-d DIR] [-s SRC] tree copy (tar of SRC/usr/share/man), find SRC/System -xdev -type f | wc -l
 *   perfbench all   [-d DIR] [-s SRC] micro, then tput
 *   perfbench shm   [NAME]            POSIX shm probe: does NAME [com.apple.featureflags.shm] exist (O_RDONLY), and do
 *                                     shm_open(O_CREAT|O_EXCL|O_RDWR) / ftruncate / mmap / munmap / close / shm_unlink
 *                                     of a private name work (what init_featureflags does at boot)
 *   perfbench shm NAME unlink         shm_unlink(NAME) (A/B of programs with and without the feature-flags shm)
 * DIR: scratch directory for file tests [/private/var/tmp/perfbench]; SRC: root of the macOS tree [/].
 * Output: one line per result, `@@PERF b NAME MEDIAN UNIT n=N min=MIN max=MAX[ note=TEXT]`, parsed by
 * tools/bench/monitor.py. Every timed op is checked; a failing one prints `@@PERF e NAME text`.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifdef __APPLE__
#include "darwin.h"
#define PLAT "darwin"
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PLAT "linux"
#define MAP_ANON MAP_ANONYMOUS
#endif

#define MIB (1024UL * 1024UL)
/* big enough and aligned for either platform's struct stat */
typedef struct {
	long v[64];
} statbuf_t;
#ifdef __APPLE__
#define do_stat(p, b) stat((p), (b))
#else
#define do_stat(p, b) stat((p), (struct stat *)(void *)(b))
#endif
static const char *g_dir = "/private/var/tmp/perfbench";
static const char *g_src = "/";
static char g_path[512], g_small[512], g_big[512];

static uint64_t now_ns(void)
{
#ifdef __APPLE__
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom;
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000UL + (uint64_t)ts.tv_nsec;
#endif
}

static void sortd(double *v, int n)
{
	for (int i = 1; i < n; i++) {
		double x = v[i];
		int j = i - 1;
		while (j >= 0 && v[j] > x) {
			v[j + 1] = v[j];
			j--;
		}
		v[j + 1] = x;
	}
}

/* print median/min/max of n samples */
static void report(const char *name, const char *unit, double *v, int n, const char *note)
{
	if (n <= 0) {
		dprintf(1, "@@PERF e %s no samples\n", name);
		return;
	}
	sortd(v, n);
	double med = (n & 1) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
	dprintf(1, "@@PERF b %s %.4f %s n=%d min=%.4f max=%.4f%s%s\n", name, med, unit, n, v[0], v[n - 1],
	    note ? " note=" : "", note ? note : "");
}

static void fail(const char *name, const char *what)
{
	dprintf(1, "@@PERF e %s %s errno=%d (%s)\n", name, what, errno, strerror(errno));
}

/* ---- batched null-ish operations: NB batches of N ops, ns/op per batch ---- */
#define NB 7
typedef int (*opfn)(void *, long);

static void batched(const char *name, opfn fn, void *arg, long n, double cap_s)
{
	double v[NB];
	int k = 0;
	uint64_t start = now_ns();
	for (; k < NB; k++) {
		uint64_t t0 = now_ns();
		if (fn(arg, n) != 0) {
			fail(name, "op failed");
			return;
		}
		v[k] = (double)(now_ns() - t0) / (double)n;
		if ((double)(now_ns() - start) / 1e9 > cap_s) {
			k++;
			break;
		}
	}
	report(name, "ns", v, k, NULL);
}

static int op_getppid(void *a, long n)
{
	(void)a;
	for (long i = 0; i < n; i++)
		(void)getppid();
	return 0;
}

static int op_stat(void *a, long n)
{
	statbuf_t st;
	for (long i = 0; i < n; i++)
		if (do_stat((const char *)a, &st) != 0)
			return -1;
	return 0;
}

static int op_stat_enoent(void *a, long n)
{
	statbuf_t st;
	for (long i = 0; i < n; i++)
		if (do_stat((const char *)a, &st) == 0)
			return -1;
	return 0;
}

static int op_open_close(void *a, long n)
{
	for (long i = 0; i < n; i++) {
		int fd = open((const char *)a, O_RDONLY);
		if (fd < 0)
			return -1;
		close(fd);
	}
	return 0;
}

static int op_read_small(void *a, long n)
{
	char buf[4096];
	for (long i = 0; i < n; i++) {
		int fd = open((const char *)a, O_RDONLY);
		if (fd < 0)
			return -1;
		if (read(fd, buf, sizeof buf) != (ssize_t)sizeof buf) {
			close(fd);
			return -1;
		}
		close(fd);
	}
	return 0;
}

static int op_mmap_munmap(void *a, long n)
{
	size_t len = (size_t)(long)a;
	for (long i = 0; i < n; i++) {
		void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED)
			return -1;
		if (munmap(p, len) != 0)
			return -1;
	}
	return 0;
}

#ifdef __APPLE__
static int op_sem_signal(void *a, long n)
{
	semaphore_t s = *(semaphore_t *)a;
	for (long i = 0; i < n; i++)
		if (semaphore_signal(s) != 0)
			return -1;
	return 0;
}

struct mbuf {
	mach_msg_header_t h;
	char pad[256];
};

static int op_msg_self(void *a, long n)
{
	mach_port_t p = *(mach_port_t *)a;
	struct mbuf m;
	for (long i = 0; i < n; i++) {
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
		m.h.msgh_size = sizeof(mach_msg_header_t);
		m.h.msgh_remote_port = p;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_voucher_port = MACH_PORT_NULL;
		m.h.msgh_id = 1;
		if (mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, p, 0, 0) != 0)
			return -1;
	}
	return 0;
}

struct rpc {
	mach_port_t srv, reply;
};

static void *msg_server(void *a)
{
	struct rpc *r = a;
	struct mbuf m;
	for (;;) {
		m.h.msgh_size = 0;
		if (mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, r->srv, 0, 0) != 0)
			return NULL;
		int id = m.h.msgh_id;
		mach_port_t to = m.h.msgh_remote_port;
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		m.h.msgh_size = sizeof(mach_msg_header_t);
		m.h.msgh_remote_port = to;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_voucher_port = MACH_PORT_NULL;
		m.h.msgh_id = id + 100;
		if (mach_msg(&m.h, MACH_SEND_MSG, sizeof(mach_msg_header_t), 0, 0, 0, 0) != 0)
			return NULL;
		if (id == 2)
			return NULL;
	}
}

static int msg_call(struct rpc *r, int id)
{
	struct mbuf m;
	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.h.msgh_size = sizeof(mach_msg_header_t);
	m.h.msgh_remote_port = r->srv;
	m.h.msgh_local_port = r->reply;
	m.h.msgh_voucher_port = MACH_PORT_NULL;
	m.h.msgh_id = id;
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, r->reply, 0, 0);
}

static int op_msg_rpc(void *a, long n)
{
	for (long i = 0; i < n; i++)
		if (msg_call(a, 1) != 0)
			return -1;
	return 0;
}

static void bench_mach(void)
{
	semaphore_t sem;
	if (semaphore_create(mach_task_self(), &sem, 0, 0) == 0)
		batched("mach_semaphore_signal", op_sem_signal, &sem, 20000, 20);
	else
		fail("mach_semaphore_signal", "semaphore_create");
	mach_port_t p;
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p) != 0) {
		fail("mach_msg_self", "mach_port_allocate");
		return;
	}
	batched("mach_msg_self", op_msg_self, &p, 10000, 20);
	struct rpc r;
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &r.srv) != 0 ||
	    mach_port_insert_right(mach_task_self(), r.srv, r.srv, MACH_MSG_TYPE_MAKE_SEND) != 0 ||
	    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &r.reply) != 0) {
		fail("mach_msg_rpc", "port setup");
		return;
	}
	pthread_t th;
	if (pthread_create(&th, NULL, msg_server, &r) != 0) {
		fail("mach_msg_rpc", "pthread_create");
		return;
	}
	batched("mach_msg_rpc", op_msg_rpc, &r, 5000, 30);
	msg_call(&r, 2);
	pthread_join(th, NULL);
}
#endif

/* ---- per-op process benchmarks ---- */
static int wait_ok(pid_t pid)
{
	int st;
	while (waitpid(pid, &st, 0) < 0)
		if (errno != 4 /* EINTR */)
			return -1;
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -2;
}

static void bench_fork(int nmax, double cap)
{
	double *v = malloc(sizeof(double) * (size_t)nmax);
	int k = 0;
	uint64_t start = now_ns();
	for (; k < nmax && (double)(now_ns() - start) / 1e9 < cap; k++) {
		uint64_t t0 = now_ns();
		pid_t p = fork();
		if (p == 0)
			_exit(0);
		if (p < 0 || wait_ok(p) != 0) {
			fail("fork_wait", "fork/wait");
			break;
		}
		v[k] = (double)(now_ns() - t0) / 1e3;
	}
	report("fork_wait", "us", v, k, NULL);
	free(v);
}

/* spawn path argv with stdout/stderr to /dev/null; returns 0 when it exited 0, -2 nonzero, -1 spawn error */
static int spawn_wait(const char *path, char *const argv[], const char *out)
{
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, out ? out : "/dev/null", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid;
	int rc = posix_spawn(&pid, path, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (rc != 0) {
		errno = rc;
		return -1;
	}
	return wait_ok(pid);
}

static void bench_spawn(const char *name, const char *path, char *const argv[], int nmax, double cap, int split_first)
{
	statbuf_t st;
	if (do_stat(path, &st) != 0) {
		dprintf(1, "@@PERF e %s %s not present\n", name, path);
		return;
	}
	double *v = malloc(sizeof(double) * (size_t)nmax);
	int k = 0, bad = 0;
	uint64_t start = now_ns();
	for (; k < nmax && (double)(now_ns() - start) / 1e9 < cap; k++) {
		uint64_t t0 = now_ns();
		int rc = spawn_wait(path, argv, NULL);
		if (rc == -1) {
			fail(name, "posix_spawn");
			break;
		}
		if (rc == -2)
			bad++;
		v[k] = (double)(now_ns() - t0) / 1e6;
	}
	char note[64];
	snprintf(note, sizeof note, "nonzero_exit=%d", bad);
	if (split_first && k >= 2) {
		char n1[96];
		snprintf(n1, sizeof n1, "%s_first", name);
		report(n1, "ms", v, 1, bad ? note : NULL);
		report(name, "ms", v + 1, k - 1, bad ? note : NULL);
	} else
		report(name, "ms", v, k, bad ? note : NULL);
	free(v);
}

static void bench_exec(int nmax, double cap)
{
	double *v = malloc(sizeof(double) * (size_t)nmax);
	int k = 0;
	uint64_t start = now_ns();
	char *argv[] = {"ls", "/", NULL};
	for (; k < nmax && (double)(now_ns() - start) / 1e9 < cap; k++) {
		uint64_t t0 = now_ns();
		pid_t p = fork();
		if (p == 0) {
			int fd = open("/dev/null", O_WRONLY);
			dup2(fd, 1);
			dup2(fd, 2);
			execve("/bin/ls", argv, environ);
			_exit(127);
		}
		if (p < 0 || wait_ok(p) != 0) {
			fail("fork_exec_ls", "fork/exec/wait");
			break;
		}
		v[k] = (double)(now_ns() - t0) / 1e6;
	}
	report("fork_exec_ls", "ms", v, k, NULL);
	free(v);
}

static void bench_pipe(void)
{
	int a[2], b[2];
	if (pipe(a) != 0 || pipe(b) != 0) {
		fail("pipe_rtt", "pipe");
		return;
	}
	pid_t p = fork();
	if (p == 0) {
		char c;
		close(a[1]);
		close(b[0]);
		while (read(a[0], &c, 1) == 1)
			if (write(b[1], &c, 1) != 1)
				break;
		_exit(0);
	}
	close(a[0]);
	close(b[1]);
	double v[NB];
	int k = 0;
	long n = 2000;
	uint64_t start = now_ns();
	for (; k < NB; k++) {
		uint64_t t0 = now_ns();
		char c = 'x';
		for (long i = 0; i < n; i++)
			if (write(a[1], &c, 1) != 1 || read(b[0], &c, 1) != 1) {
				fail("pipe_rtt", "write/read");
				goto out;
			}
		v[k] = (double)(now_ns() - t0) / (double)n / 1e3;
		if ((double)(now_ns() - start) / 1e9 > 30) {
			k++;
			break;
		}
	}
out:
	close(a[1]);
	close(b[0]);
	wait_ok(p);
	report("pipe_rtt", "us", v, k, NULL);
}

static void bench_faults(void)
{
	size_t len = 64 * MIB;
	double v[5], w[5];
	int k = 0;
	for (; k < 5; k++) {
		volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED) {
			fail("pagefault_anon", "mmap");
			return;
		}
		uint64_t t0 = now_ns();
		for (size_t o = 0; o < len; o += 4096)
			p[o] = 1;
		uint64_t t1 = now_ns();
		for (size_t o = 0; o < len; o += 4096)
			p[o] = 2;
		uint64_t t2 = now_ns();
		v[k] = (double)(t1 - t0) / (double)(len / 4096);
		w[k] = (double)(t2 - t1) / (double)(len / 4096);
		munmap((void *)p, len);
	}
	report("pagefault_anon", "ns", v, k, "per 4K page, first write to fresh anonymous memory");
	report("page_retouch", "ns", w, k, "per 4K page, already mapped");
}

static void bench_files(void)
{
	char buf[4096];
	memset(buf, 'a', sizeof buf);
	int fd = open(g_small, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) {
		fail("fs_small", "create small file");
		if (fd >= 0)
			close(fd);
		return;
	}
	close(fd);
	batched("fs_open_close", op_open_close, g_small, 500, 30);
	batched("fs_stat", op_stat, g_small, 500, 30);
#ifdef __APPLE__
	batched("fs_stat_sys", op_stat, "/System/Library/CoreServices/SystemVersion.plist", 500, 30);
#else
	batched("fs_stat_sys", op_stat, "/etc/os-release", 500, 30);
#endif
	snprintf(g_path, sizeof g_path, "%s/does-not-exist", g_dir);
	batched("fs_stat_enoent", op_stat_enoent, g_path, 500, 30);
	batched("fs_read_small", op_read_small, g_small, 500, 30);

	size_t chunk = MIB, total = 64 * MIB;
	char *big = malloc(chunk);
	memset(big, 'b', chunk);
	double wv[3], rv[3];
	int k = 0;
	for (; k < 3; k++) {
		uint64_t t0 = now_ns();
		fd = open(g_big, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0) {
			fail("fs_write_64m", "open");
			break;
		}
		for (size_t o = 0; o < total; o += chunk)
			if (write(fd, big, chunk) != (ssize_t)chunk) {
				fail("fs_write_64m", "write");
				close(fd);
				goto done;
			}
		fsync(fd);
		close(fd);
		uint64_t t1 = now_ns();
		fd = open(g_big, O_RDONLY);
		if (fd < 0) {
			fail("fs_read_64m", "open");
			break;
		}
		size_t got = 0;
		ssize_t r;
		while ((r = read(fd, big, chunk)) > 0)
			got += (size_t)r;
		close(fd);
		uint64_t t2 = now_ns();
		if (got != total) {
			fail("fs_read_64m", "short read");
			break;
		}
		wv[k] = (double)total / MIB / ((double)(t1 - t0) / 1e9);
		rv[k] = (double)total / MIB / ((double)(t2 - t1) / 1e9);
	}
done:
	free(big);
	report("fs_write_64m", "MB/s", wv, k, "1 MiB writes + fsync");
	report("fs_read_64m", "MB/s", rv, k, "1 MiB reads, file just written");
}

static volatile uint64_t g_sink;

static uint64_t cpu_work(uint64_t n)
{
	uint64_t x = 88172645463325252UL, s = 0;
	for (uint64_t i = 0; i < n; i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		s += x * 0x9E3779B97F4A7C15UL;
	}
	return s;
}

static void bench_cpu(void)
{
	double v[5];
	for (int k = 0; k < 5; k++) {
		uint64_t t0 = now_ns();
		g_sink = cpu_work(100000000UL);
		v[k] = (double)(now_ns() - t0) / 1e6;
	}
	report("cpu_xorshift_100m", "ms", v, 5, "100M dependent xorshift+mul iterations");
	size_t len = 64 * MIB;
	char *s = malloc(len), *d = malloc(len);
	memset(s, 1, len);
	memset(d, 2, len);
	double w[7];
	for (int k = 0; k < 7; k++) {
		uint64_t t0 = now_ns();
		memcpy(d, s, len);
		w[k] = (double)len / MIB / ((double)(now_ns() - t0) / 1e9);
		s[k] = d[len - 1 - (size_t)k];
	}
	g_sink = (uint64_t)d[12345];
	report("memcpy_64m", "MB/s", w, 7, "pre-faulted buffers");
	free(s);
	free(d);
}

static void micro(void)
{
	batched("sys_getppid", op_getppid, NULL, 20000, 20);
#ifdef __APPLE__
	bench_mach();
#endif
	batched("mmap_munmap_64k", op_mmap_munmap, (void *)(64 * 1024L), 2000, 20);
	bench_faults();
	bench_pipe();
	bench_fork(100, 15);
	char *tv[] = {"true", NULL};
	bench_spawn("spawn_true", "/usr/bin/true", tv, 50, 15, 0);
	bench_exec(30, 15);
	bench_files();
#ifdef __APPLE__
	char *ov[] = {"osascript", "-e", "1", NULL};
	bench_spawn("launch_osascript", "/usr/bin/osascript", ov, 6, 60, 1);
	char *sv[] = {"swift", "--version", NULL};
	bench_spawn("launch_swift_shim", "/usr/bin/swift", sv, 6, 60, 1);
#else
	char *pv[] = {"python3", "-c", "pass", NULL};
	bench_spawn("launch_python3", "/usr/bin/python3", pv, 6, 60, 1);
#endif
	bench_cpu();
}

/* spawn /bin/sh -c CMD (stdout to out), wait at most cap seconds; seconds taken, or -1 on failure/timeout */
static double timed_sh(const char *name, const char *cmd, const char *out, double cap)
{
	char *argv[] = {"sh", "-c", (char *)cmd, NULL};
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, out ? out : "/dev/null", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid;
	uint64_t t0 = now_ns();
	int rc = posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (rc != 0) {
		errno = rc;
		fail(name, "posix_spawn /bin/sh");
		return -1;
	}
	int st;
	for (;;) {
		pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid)
			break;
		if (r < 0 && errno != 4) {
			fail(name, "waitpid");
			return -1;
		}
		if ((double)(now_ns() - t0) / 1e9 > cap) {
			kill(pid, SIGKILL);
			waitpid(pid, &st, 0);
			dprintf(1, "@@PERF e %s timeout after %.0f s\n", name, cap);
			return -1;
		}
		usleep(5000);
	}
	double s = (double)(now_ns() - t0) / 1e9;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
		dprintf(1, "@@PERF e %s exit status 0x%x\n", name, st);
	return s;
}

static long read_long(const char *path)
{
	char buf[64];
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	char *p = buf;
	while (*p == ' ' || *p == '\t')
		p++;
	return strtol(p, NULL, 10);
}

/* perfbench loop OP SECONDS: run one operation back to back (for host-side profilers), print the rate at the end */
static void loop(const char *op, double secs)
{
	dprintf(1, "@@PERF loopstart %s %.0f\n", op, secs);
	uint64_t t0 = now_ns(), n = 0, pass2_ns = 0;
	char *tv[] = {"true", NULL};
	size_t len = 64 * MIB;
	while ((double)(now_ns() - t0) / 1e9 < secs) {
		if (strcmp(op, "getppid") == 0) {
			op_getppid(NULL, 1000);
			n += 1000;
		} else if (strcmp(op, "stat") == 0) {
			if (op_stat(g_small, 100) != 0)
				break;
			n += 100;
		} else if (strcmp(op, "fork") == 0) {
			pid_t p = fork();
			if (p == 0)
				_exit(0);
			if (p < 0 || wait_ok(p) != 0)
				break;
			n++;
		} else if (strcmp(op, "spawn") == 0) {
			if (spawn_wait("/usr/bin/true", tv, NULL) != 0)
				break;
			n++;
		} else if (strcmp(op, "osascript") == 0 || strcmp(op, "swiftv") == 0) {
			/* the launch_osascript / launch_swift_shim measurement, back to back (posix_spawn + wait) */
			char *ov[] = {"osascript", "-e", "1", NULL}, *sv[] = {"swift", "--version", NULL};
			int osa = strcmp(op, "osascript") == 0;
			if (spawn_wait(osa ? "/usr/bin/osascript" : "/usr/bin/swift", osa ? ov : sv, NULL) != 0)
				break;
			n++;
		} else if (strcmp(op, "pagefault") == 0) {
			volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
			if (p == MAP_FAILED)
				break;
			for (size_t o = 0; o < len; o += 4096)
				p[o] = 1;
			munmap((void *)p, len);
			n += len / 4096;
		} else if (strcmp(op, "pass2") == 0) {
			/* fresh mapping, first write pass, then a second write pass right away; only pass 2 is counted
			 * (the batched pagefault_anon/page_retouch pair measured 8 us/page for it on k59) */
			volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
			if (p == MAP_FAILED)
				break;
			for (size_t o = 0; o < len; o += 4096)
				p[o] = 1;
			uint64_t a = now_ns();
			for (size_t o = 0; o < len; o += 4096)
				p[o] = 2;
			pass2_ns += now_ns() - a;
			munmap((void *)p, len);
			n += len / 4096;
		} else if (strcmp(op, "retouch") == 0) {
			/* one mapping, faulted in once, then rewritten page by page: should cost no faults at all */
			static volatile char *q;
			if (q == NULL) {
				q = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
				if (q == MAP_FAILED)
					break;
				for (size_t o = 0; o < len; o += 4096)
					q[o] = 1;
			}
			for (size_t o = 0; o < len; o += 4096)
				q[o]++;
			n += len / 4096;
		} else {
			dprintf(1, "@@PERF e loop unknown op %s\n", op);
			return;
		}
	}
	double el = (double)(now_ns() - t0) / 1e9;
	if (pass2_ns)
		dprintf(1, "@@PERF b loop_pass2_only %.4f us n=%lu min=0 max=0 note=second_write_pass_per_page\n",
		    (double)pass2_ns / 1e3 / (double)(n ? n : 1), (unsigned long)n);
	dprintf(1, "@@PERF b loop_%s %.4f us n=%lu min=0 max=0 note=elapsed_%.1fs\n", op, el * 1e6 / (double)(n ? n : 1),
	    (unsigned long)n, el);
}

static void tput(void)
{
	char cmd[1024], out[512], note[96];
	double s;
	/* untar a 40 MB / ~3k file tree (man pages) from the system volume into a fresh mktemp dir under DIR. Nothing is
	 * ever deleted (user rule, 2026-12-23): each run leaves its tree.XXXXXX in place for the coordinator to clean up */
	snprintf(out, sizeof out, "%s/count.out", g_dir);
	snprintf(cmd, sizeof cmd, "d=$(mktemp -d %s/tree.XXXXXX) && "
	    "tar -cf - -C %s/usr/share man | tar -xf - -C \"$d\"", g_dir, g_src);
	s = timed_sh("tree_untar_man", cmd, NULL, 300);
	if (s >= 0) {
		snprintf(cmd, sizeof cmd, "find $(ls -td %s/tree.* | head -1) -type f | wc -l", g_dir);
		timed_sh("tree_count", cmd, out, 120);
		snprintf(note, sizeof note, "files=%ld", read_long(out));
		report("tree_untar_man", "s", &s, 1, note);
	}
	snprintf(out, sizeof out, "%s/find.out", g_dir);
	/* -xdev: the guest's /System also holds the Data volume mount (the same tree again) and Preboot */
	snprintf(cmd, sizeof cmd, "find %s/System -xdev -type f | wc -l", g_src);
	s = timed_sh("find_system_xdev", cmd, out, 900);
	if (s >= 0) {
		snprintf(note, sizeof note, "files=%ld", read_long(out));
		report("find_system_xdev", "s", &s, 1, note);
	}
}

static void shm_probe(const char *name)
{
	char t[64];
	size_t sz = 65536;
	int fd = shm_open(name, O_RDONLY, 0);
	dprintf(1, "@@PERF shm %s open_ro %s errno=%d\n", name, fd >= 0 ? "ok" : "fail", fd >= 0 ? 0 : errno);
	if (fd >= 0)
		close(fd);
	snprintf(t, sizeof t, "perfbench.shm.%d", getpid());
	fd = shm_open(t, O_RDWR | O_CREAT | O_EXCL, 0644);
	dprintf(1, "@@PERF shm %s create_excl %s errno=%d\n", t, fd >= 0 ? "ok" : "fail", fd >= 0 ? 0 : errno);
	if (fd < 0)
		return;
	int r = ftruncate(fd, (off_t)sz);
	dprintf(1, "@@PERF shm %s ftruncate %s errno=%d\n", t, r == 0 ? "ok" : "fail", r == 0 ? 0 : errno);
	void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	dprintf(1, "@@PERF shm %s mmap %s errno=%d\n", t, p != MAP_FAILED ? "ok" : "fail", p != MAP_FAILED ? 0 : errno);
	if (p != MAP_FAILED) {
		memset(p, 0x5a, sz);
		r = munmap(p, sz);
		dprintf(1, "@@PERF shm %s munmap %s errno=%d\n", t, r == 0 ? "ok" : "fail", r == 0 ? 0 : errno);
	}
	r = close(fd);
	dprintf(1, "@@PERF shm %s close %s errno=%d\n", t, r == 0 ? "ok" : "fail", r == 0 ? 0 : errno);
	r = shm_unlink(t);
	dprintf(1, "@@PERF shm %s unlink %s errno=%d\n", t, r == 0 ? "ok" : "fail", r == 0 ? 0 : errno);
}

/* ---- churn (leak test, memory gate): N creations of one kind of object, each freed again ---- */
static void *nop_thread(void *a)
{
	return a;
}

static void churn(const char *kind, long n)
{
	char path[600];
	long ok = 0;
	uint64_t t0 = now_ns();
	if (strcmp(kind, "t") == 0) {   /* thread create + join in this process */
		for (long i = 0; i < n; i++) {
			pthread_t th;
			if (pthread_create(&th, NULL, nop_thread, NULL) != 0) {
				fail("churn_t", "pthread_create");
				break;
			}
			pthread_join(th, NULL);
			ok++;
		}
	} else if (strcmp(kind, "f") == 0) {   /* open + mmap 64 KiB + touch every page + munmap + close */
		static char buf[65536];
		size_t len = sizeof buf;
		snprintf(path, sizeof path, "%s/churn.bin", g_dir);
		int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0 || write(fd, buf, len) != (ssize_t)len) {
			fail("churn_f", "create");
			if (fd >= 0)
				close(fd);
			return;
		}
		close(fd);
		for (long i = 0; i < n; i++) {
			fd = open(path, O_RDONLY);
			if (fd < 0) {
				fail("churn_f", "open");
				break;
			}
			volatile char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
			if (p == MAP_FAILED) {
				fail("churn_f", "mmap");
				close(fd);
				break;
			}
			for (size_t o = 0; o < len; o += 4096)
				g_sink += (uint64_t)p[o];
			munmap((void *)(unsigned long)p, len);
			close(fd);
			ok++;
		}
	} else {
		dprintf(1, "@@PERF e churn unknown kind %s\n", kind);
		return;
	}
	dprintf(1, "@@PERF churn %s n=%ld ok=%ld ms=%.1f\n", kind, n, ok, (double)(now_ns() - t0) / 1e6);
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "micro";
	if (strcmp(what, "shm") == 0) {
		if (argc > 3 && strcmp(argv[3], "unlink") == 0) {
			int r = shm_unlink(argv[2]);
			dprintf(1, "@@PERF shm %s unlink %s errno=%d\n", argv[2], r == 0 ? "ok" : "fail", r == 0 ? 0 : errno);
			return 0;
		}
		shm_probe(argc > 2 ? argv[2] : "com.apple.featureflags.shm");
		return 0;
	}
	for (int i = strcmp(what, "loop") == 0 ? 4 : 2; i + 1 < argc; i += 2) {
		if (strcmp(argv[i], "-d") == 0)
			g_dir = argv[i + 1];
		else if (strcmp(argv[i], "-s") == 0)
			g_src = argv[i + 1];
	}
	if (strcmp(g_src, "/") == 0)
		g_src = "";
	mkdir(g_dir, 0755);
	snprintf(g_small, sizeof g_small, "%s/small.txt", g_dir);
	snprintf(g_big, sizeof g_big, "%s/big.bin", g_dir);
	dprintf(1, "@@PERF start %s %s pid=%d\n", PLAT, what, getpid());
	uint64_t t0 = now_ns();
	if (strcmp(what, "micro") == 0 || strcmp(what, "all") == 0)
		micro();
	if (strcmp(what, "tput") == 0 || strcmp(what, "all") == 0)
		tput();
	if (strcmp(what, "loop") == 0 && argc > 3) {
		/* perfbench loop OP SECONDS [-d DIR]: the small file for stat is created first */
		int fd = open(g_small, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0)
			close(fd);
		loop(argv[2], (double)strtol(argv[3], NULL, 10));
	}
	if (strcmp(what, "cpu") == 0)
		bench_cpu();
	if (strcmp(what, "churn") == 0 && argc > 3)   /* perfbench churn t|f N [-d DIR] */
		churn(argv[2], strtol(argv[3], NULL, 10));
	dprintf(1, "@@PERF done %s %.1f s\n", what, (double)(now_ns() - t0) / 1e9);
	return 0;
}
