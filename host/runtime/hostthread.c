/*
 * xnu-um host runtime: every host thread can report a crash (P-CR1).
 *
 * crash.c's fault handler only runs on a thread that has the synchronous fault signals unblocked and a stack to run
 * on. Two kinds of thread lacked that, and a fault there killed the whole VM with the kernel's default action and no
 * report (EXIT=139 "dumped core", nothing in the log; host-verified 24 Dec with scratch/runtime/scripts/sigblk.py on
 * running VMs):
 *   - threads that block every signal: the helper supervisor (runtime/helper.c, it runs metal's callbacks), the net
 *     backend's threads, and threads created by in-process libraries (Mesa's llvmpipe/queue threads block SIGBUS,
 *     SIGILL, SIGFPE and SIGTRAP);
 *   - threads without an alternate signal stack, whose stack overflows: the handler has nowhere to run.
 * A synchronous fault signal cannot be held back anyway (the kernel forces the default action when it is blocked),
 * so blocking it only hides the report.
 *
 * Dynamic builds (x86_64) interpose pthread_sigmask/sigprocmask (never block SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP)
 * and pthread_create (each new thread gets a 64 KiB alternate signal stack, freed at thread exit). The executable
 * exports them (host/runtime/interpose.list), so dlopen'ed libraries such as the Vulkan driver bind to them too.
 * Static builds (aarch64) only get the explicit fixes in the runtime's own threads.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <signal.h>

#ifdef UM_INTERPOSE_THREADS
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>

#define ALT_SIZE (64 * 1024)

static void um_sigset_keep_faults(sigset_t *s)
{
	sigdelset(s, SIGSEGV);
	sigdelset(s, SIGBUS);
	sigdelset(s, SIGILL);
	sigdelset(s, SIGFPE);
	sigdelset(s, SIGTRAP);
}

typedef int (*psm_fn)(int, const sigset_t *, sigset_t *);
typedef int (*pc_fn)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);

static void *real(const char *name, void *_Atomic *cache)
{
	void *f = atomic_load(cache);
	if (!f) {
		f = dlsym(RTLD_NEXT, name);
		atomic_store(cache, f);
	}
	return f;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
	static void *_Atomic c;
	psm_fn f = (psm_fn)real("pthread_sigmask", &c);
	if (!f)
		return ENOSYS;
	if (set && how != SIG_UNBLOCK) {
		sigset_t s = *set;
		um_sigset_keep_faults(&s);
		return f(how, &s, old);
	}
	return f(how, set, old);
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
	int e = pthread_sigmask(how, set, old);
	if (e) {
		errno = e;
		return -1;
	}
	return 0;
}

struct tramp {
	void *(*fn)(void *);
	void *arg;
};
static pthread_key_t g_alt_key;
static pthread_once_t g_alt_once = PTHREAD_ONCE_INIT;

static void alt_free(void *p)
{
	stack_t cur;
	if (!sigaltstack(NULL, &cur) && cur.ss_sp == p) {
		stack_t off = { .ss_flags = SS_DISABLE };
		sigaltstack(&off, NULL);
	}
	munmap(p, ALT_SIZE);
}

static void alt_key_init(void)
{
	if (pthread_key_create(&g_alt_key, alt_free))
		g_alt_key = (pthread_key_t)-1;
}

static void *tramp_main(void *a)
{
	struct tramp t = *(struct tramp *)a;
	free(a);
	stack_t cur;
	if (g_alt_key != (pthread_key_t)-1 && !sigaltstack(NULL, &cur) && (cur.ss_flags & SS_DISABLE)) {
		void *p = mmap(NULL, ALT_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p != MAP_FAILED) {
			stack_t ss = { .ss_sp = p, .ss_size = ALT_SIZE };
			if (sigaltstack(&ss, NULL) || pthread_setspecific(g_alt_key, p))
				munmap(p, ALT_SIZE);   /* setspecific failing after sigaltstack: never in practice (key exists) */
		}
	}
	return t.fn(t.arg);
}

int pthread_create(pthread_t *th, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
	static void *_Atomic c;
	pc_fn f = (pc_fn)real("pthread_create", &c);
	if (!f)
		return ENOSYS;
	pthread_once(&g_alt_once, alt_key_init);
	struct tramp *t = malloc(sizeof(*t));
	if (!t)
		return f(th, attr, fn, arg);
	t->fn = fn;
	t->arg = arg;
	int rc = f(th, attr, tramp_main, t);
	if (rc)
		free(t);
	return rc;
}
#endif
