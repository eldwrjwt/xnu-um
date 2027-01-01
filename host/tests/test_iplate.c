/*
 * test_iplate.c - a long wait for another process's helper thread (user/fast/iplate.h). A child stands for the helper:
 * it is stopped, sleeps in a system call, is in one of the operations it was asked for, or uses the CPU, until it is let
 * go and answers. The line that the watcher would print must say so. Signals that arrive all the time must not put the
 * record off, a quick answer must leave none, and more waits than records are only counted.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "iplate.h"

enum { QUICK, STOPPED, SLEEPS, IN_OP, SPINS };
struct shared {
	struct um_late l;
	_Atomic uint32_t done, go, never;
};
static struct shared *S;
static int bad;
static const uint64_t (*g_ops)[7];
static int g_to;

static void check(int ok, const char *what, const char *line)
{
	printf("%s: %s%s%s\n", ok ? "ok" : "FAIL", what, line ? ": " : "", line ? line : "");
	bad += !ok;
}

static void child(int kind)
{
	if (kind == STOPPED)
		raise(SIGSTOP);
	while (!atomic_load(&S->go)) {
		const struct timespec ts = { 0, 20000000 }, lng = { 0, 200000000 };
		if (kind == IN_OP)
			syscall(SYS_futex, &S->never, FUTEX_WAIT, 0, &lng, NULL, 0);
		else if (kind != SPINS)
			nanosleep(&ts, NULL);
	}
	atomic_store(&S->done, 1);
	syscall(SYS_futex, &S->done, FUTEX_WAKE, INT32_MAX, NULL, NULL, 0);
	_exit(0);
}

static void *waiter(void *a)
{
	(void)a;
	um_late_wait(&S->l, NULL, g_to, g_ops, 2, &S->done, 1);
	return NULL;
}

static void nothing(int sig) { (void)sig; }

static void one(int kind, const char *name, const char *want)
{
	memset(S, 0, sizeof(*S));
	/* the second operation is the system call that the child is in with IN_OP; any two numbers do for the others */
	const uint64_t ops[2][7] = { { SYS_munmap, 4096, 8192 }, { SYS_futex, (uint64_t)(uintptr_t)&S->never, 4096 } };
	g_ops = ops;
	const pid_t c = fork();
	if (!c)
		child(kind);
	g_to = c;
	int st;
	if (kind == STOPPED)
		waitpid(c, &st, WUNTRACED);
	pthread_t t;
	const uint64_t t0 = um_late_now();
	pthread_create(&t, NULL, waiter, NULL);
	struct um_late_rec *r = NULL;
	const uint64_t lim = kind == QUICK ? 300000000ull : 5000000000ull;
	while (!(r = um_late_next(&S->l)) && um_late_now() - t0 < lim) {
		pthread_kill(t, SIGUSR1);       /* as the interrupts of a virtual CPU */
		usleep(20000);
	}
	const uint64_t at = um_late_now() - t0;
	char m[400] = "", h[256] = "", line[700];
	if (r) {
		um_late_head(r, m, sizeof(m));
		um_late_look(c, (uint32_t)c, r, h, sizeof(h));
	}
	snprintf(line, sizeof(line), "%s. The helper %s", m, h);
	atomic_store(&S->go, 1);
	kill(c, SIGCONT);
	pthread_join(t, NULL);
	waitpid(c, &st, 0);
	const uint64_t max = atomic_load(&S->l.max);
	if (kind == QUICK) {
		check(!r && !atomic_load(&S->l.over) && max > 200000000ull && max < UM_LATE_NS, name, NULL);
		return;
	}
	check(r && strstr(h, want) && strstr(m, "munmap, 8 KiB"), name, line);
	check(at >= UM_LATE_NS && at < 2 * UM_LATE_NS, "the record comes after a second, with signals", NULL);
	check(r && atomic_load(&r->ns) == max && max >= at - 50000000ull, "the length of the wait", NULL);
}

static void many(void)
{
	enum { N = UM_LATE_N + 8 };
	pthread_t t[N];
	memset(S, 0, sizeof(*S));
	for (int i = 0; i < N; i++)
		pthread_create(&t[i], NULL, waiter, NULL);
	usleep(1500000);
	int n = 0;
	while (um_late_next(&S->l))
		n++;
	check(n == (int)UM_LATE_N && atomic_load(&S->l.over) == N, "more waits than records", NULL);
	atomic_store(&S->done, 1);
	syscall(SYS_futex, &S->done, FUTEX_WAKE, INT32_MAX, NULL, NULL, 0);
	for (int i = 0; i < N; i++)
		pthread_join(t[i], NULL);
}

int main(void)
{
	S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (S == MAP_FAILED)
		return 2;
	struct sigaction sa = { .sa_handler = nothing };
	sigaction(SIGUSR1, &sa, NULL);
	setvbuf(stdout, NULL, _IONBF, 0);       /* fork: nothing may be printed twice */
	one(QUICK, "a quick answer leaves no record", NULL);
	one(STOPPED, "stopped", "is stopped");
	one(SLEEPS, "in another system call", "none of these");
	one(IN_OP, "in an operation", "is in operation 2");
	one(SPINS, "uses the CPU", "runs or is ready");
	many();
	printf(bad ? "test_iplate: FAIL\n" : "test_iplate: PASS\n");
	return bad != 0;
}
