/*
 * xnu-um host: unit test of P-CR1 (runtime/hostthread.c), so that every host thread can report a crash. Linked like
 * xnu-um (dynamic, exported interposers):
 *   - pthread_sigmask/sigprocmask never block SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP; other signals still block;
 *   - the global (dlsym RTLD_DEFAULT) pthread_sigmask/pthread_create are ours, so dlopen'ed libraries bind to them;
 *   - a new thread has an alternate signal stack;
 *   - in a child: a thread that blocks every signal and then overflows its stack still runs the SA_ONSTACK SIGSEGV
 *     handler (exit 42), where before P-CR1 the kernel killed the process (SIGSEGV, no handler);
 *   - the same for a NULL write on an all-blocked thread (exit 43).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void *alt_probe(void *a)
{
	stack_t cur;
	*(int *)a = !sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE) && cur.ss_size >= 32768;
	return NULL;
}

static void on_segv(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si; (void)uc;
	_exit(42);
}

static int g_mode;
static volatile int *volatile g_bad = (volatile int *)8;   /* an unmapped low address, opaque to the compiler */
static volatile long g_limit = 1L << 40;     /* never reached: the 256 KiB stack overflows first */

static int deep(int n)
{
	volatile char pad[4096];
	pad[0] = (char)n;
	__asm__ volatile("" : : "r"(pad) : "memory");   /* keep the frame */
	if (--g_limit <= 0)
		return 0;
	return deep(n + 1) + pad[0];
}

static void on_segv_null(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)uc;
	_exit(si->si_addr == NULL || (uintptr_t)si->si_addr < 4096 ? 43 : 44);
}

static void *crasher(void *a)
{
	(void)a;
	sigset_t all;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);      /* what Mesa / the helper supervisor / umnet threads do */
	if (g_mode == 0)
		return (void *)(intptr_t)deep(0);
	*g_bad = 1;
	return NULL;
}

static int child_status(int mode)
{
	fflush(stdout);
	pid_t p = fork();
	if (p == 0) {
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = mode == 0 ? on_segv : on_segv_null;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGSEGV, &sa, NULL);
		g_mode = mode;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setstacksize(&at, 256 * 1024);
		pthread_t t;
		if (pthread_create(&t, &at, crasher, NULL))
			_exit(3);
		pthread_join(t, NULL);
		_exit(4);
	}
	int st = 0;
	waitpid(p, &st, 0);
	return st;
}

int main(void)
{
	sigset_t all, cur;
	sigfillset(&all);
	CHECK(pthread_sigmask(SIG_BLOCK, &all, NULL) == 0, "pthread_sigmask");
	pthread_sigmask(SIG_SETMASK, NULL, &cur);
	CHECK(!sigismember(&cur, SIGSEGV) && !sigismember(&cur, SIGBUS) && !sigismember(&cur, SIGILL) &&
	      !sigismember(&cur, SIGFPE) && !sigismember(&cur, SIGTRAP), "fault signals stay unblocked (pthread_sigmask)");
	CHECK(sigismember(&cur, SIGUSR1) && sigismember(&cur, SIGTERM), "other signals still block");
	sigemptyset(&all);
	pthread_sigmask(SIG_SETMASK, &all, NULL);
	sigfillset(&all);
	CHECK(sigprocmask(SIG_SETMASK, &all, NULL) == 0, "sigprocmask");
	sigprocmask(SIG_SETMASK, NULL, &cur);
	CHECK(!sigismember(&cur, SIGSEGV) && sigismember(&cur, SIGUSR2), "fault signals stay unblocked (sigprocmask)");
	sigemptyset(&all);
	sigprocmask(SIG_SETMASK, &all, NULL);

	void *g1 = dlsym(RTLD_DEFAULT, "pthread_sigmask"), *g2 = dlsym(RTLD_DEFAULT, "pthread_create");
	void *n1 = dlsym(RTLD_NEXT, "pthread_sigmask");
	CHECK(g1 && g1 == (void *)pthread_sigmask && g1 != n1, "global pthread_sigmask is the executable's (%p, libc %p)", g1, n1);
	CHECK(g2 && g2 == (void *)pthread_create, "global pthread_create is the executable's");

	int has_alt = 0;
	pthread_t t;
	CHECK(pthread_create(&t, NULL, alt_probe, &has_alt) == 0 && pthread_join(t, NULL) == 0 && has_alt,
	      "a new thread has an alternate signal stack");

	int st = child_status(0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "stack overflow on an all-blocked thread runs the handler (status %#x)", st);
	st = child_status(1);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 43, "NULL write on an all-blocked thread runs the handler (status %#x)", st);

	printf("test-hostthread: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
