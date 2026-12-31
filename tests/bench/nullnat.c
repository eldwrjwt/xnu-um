/*
 * nullnat: Linux host reference for nulltrap's hot-call ops (perf agent, 2026-12-24). It is not native macOS, which
 * cannot run here; it is the host floor for the same work: what Linux itself charges for the nearest equivalent.
 *   getppid    BSD null (nulltrap getppid)
 *   fx_wake    FUTEX_WAKE_PRIVATE with no waiter (ul_wake)
 *   fx_wait    FUTEX_WAIT_PRIVATE on a value mismatch, returns EAGAIN at once (ul_wait2)
 *   fx_pp      futex ping-pong with a helper thread (ul_pp)
 *   tfd_pair   timerfd_settime arm 1000 s ahead + disarm (mkt_pair)
 *   prio_pair  setpriority(PRIO_PROCESS, tid) 0 -> 1 -> 0 on this thread (nearest to qos_self / ovr_pair)
 *   pipe_pair  write 1 byte + read it back
 * Output: "@@PERF b nn_<op> MEDIAN ns n=7 min= max=" per op (7 batches).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static volatile uint64_t g_sink;
static int g_pfd[2], g_tfd;
static uint32_t g_w, g_pp;
static pthread_t g_th;
static int g_th_up;

static long fx(uint32_t *a, int op, uint32_t v) { return syscall(SYS_futex, a, op, v, NULL, NULL, 0); }

static int op_getppid(long n) { for (long i = 0; i < n; i++) g_sink += (uint64_t)getppid(); return 0; }
static int op_fx_wake(long n) { for (long i = 0; i < n; i++) fx(&g_w, FUTEX_WAKE_PRIVATE, 1); return 0; }
static int op_fx_wait(long n) { for (long i = 0; i < n; i++) fx(&g_w, FUTEX_WAIT_PRIVATE, 1); return 0; }

static void *helper(void *v)
{
	(void)v;
	for (;;) {
		uint32_t x = __atomic_load_n(&g_pp, __ATOMIC_ACQUIRE);
		if (x != 1) {
			fx(&g_pp, FUTEX_WAIT_PRIVATE, x);
			continue;
		}
		__atomic_store_n(&g_pp, 2, __ATOMIC_RELEASE);
		fx(&g_pp, FUTEX_WAKE_PRIVATE, 1);
	}
	return NULL;
}
static int op_fx_pp(long n)
{
	if (!g_th_up) {
		if (pthread_create(&g_th, NULL, helper, NULL) != 0)
			return -1;
		g_th_up = 1;
	}
	for (long i = 0; i < n; i++) {
		__atomic_store_n(&g_pp, 1, __ATOMIC_RELEASE);
		fx(&g_pp, FUTEX_WAKE_PRIVATE, 1);
		while (__atomic_load_n(&g_pp, __ATOMIC_ACQUIRE) == 1)
			fx(&g_pp, FUTEX_WAIT_PRIVATE, 1);
	}
	return 0;
}

static int op_tfd_pair(long n)
{
	struct itimerspec on = { { 0, 0 }, { 1000, 0 } }, off;
	memset(&off, 0, sizeof off);
	for (long i = 0; i < n; i++)
		if (timerfd_settime(g_tfd, 0, &on, NULL) != 0 || timerfd_settime(g_tfd, 0, &off, NULL) != 0)
			return -1;
	return 0;
}

static int op_prio_pair(long n)
{
	id_t tid = (id_t)syscall(SYS_gettid);
	for (long i = 0; i < n; i++)
		if (setpriority(PRIO_PROCESS, tid, 1) != 0 || setpriority(PRIO_PROCESS, tid, 0) != 0)
			return -1;
	return 0;
}

static int op_pipe_pair(long n)
{
	char c = 'x';
	for (long i = 0; i < n; i++)
		if (write(g_pfd[1], &c, 1) != 1 || read(g_pfd[0], &c, 1) != 1)
			return -1;
	return 0;
}

struct op { const char *name; int (*fn)(long); long n; };
static const struct op ops[] = {
	{ "getppid", op_getppid, 200000 }, { "fx_wake", op_fx_wake, 200000 },  { "fx_wait", op_fx_wait, 200000 },
	{ "fx_pp", op_fx_pp, 20000 },      { "tfd_pair", op_tfd_pair, 50000 }, { "prio_pair", op_prio_pair, 50000 },
	{ "pipe_pair", op_pipe_pair, 50000 },
};

static int cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

int main(void)
{
	if (pipe(g_pfd) != 0 || (g_tfd = timerfd_create(CLOCK_MONOTONIC, 0)) < 0) {
		perror("setup");
		return 1;
	}
	for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++) {
		const struct op *o = &ops[i];
		double v[7];
		int ok = o->fn(o->n / 10 + 1) == 0;
		for (int k = 0; ok && k < 7; k++) {
			uint64_t t0 = now_ns();
			if (o->fn(o->n) != 0) {
				ok = 0;
				break;
			}
			v[k] = (double)(now_ns() - t0) / (double)o->n;
		}
		if (!ok) {
			printf("@@PERF e nn_%s failed\n", o->name);
			fflush(stdout);
			continue;
		}
		qsort(v, 7, sizeof v[0], cmp);
		printf("@@PERF b nn_%s %.1f ns n=7 min=%.1f max=%.1f\n", o->name, v[3], v[0], v[6]);
		fflush(stdout);
	}
	return 0;
}
