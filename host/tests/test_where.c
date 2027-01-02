/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * test_where: cpu/where.c without a guest. Four threads have a slot: one computes, one sleeps in a system call, one is
 * in a map call that lasts, and one blocks the signal, as a thread that Linux does not let run would look. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <um/hostops_b.h>
#include "runtime_int.h"
#include "iplk.h"
#include "where.h"

static __thread uint32_t t_slot = UINT32_MAX;
static _Atomic int g_ready, g_stop, g_lose, g_lost, g_dozed;
static _Atomic uint32_t g_word;
static _Atomic int g_tid2;
static int g_bad;

uint32_t um_cpu_self(void) { return t_slot; }
uint64_t um_now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
void um_hstack_bounds(uint64_t *lo, uint64_t *top)
{
	pthread_attr_t a;
	void *p;
	size_t z;
	pthread_getattr_np(pthread_self(), &a);
	pthread_attr_getstack(&a, &p, &z);
	pthread_attr_destroy(&a);
	*lo = (uint64_t)(uintptr_t)p;
	*top = *lo + z;
}

static __attribute__((noinline)) void spin(void)
{
	atomic_fetch_add(&g_ready, 1);           /* asked from now on, it is here */
	while (!atomic_load(&g_stop))
		;
	atomic_fetch_add(&g_ready, 1);           /* no tail call */
}
/* Sleeps until the word changes, without a time limit: a thread that wakes by itself is now and then seen running */
static __attribute__((noinline)) void doze(uint32_t was)
{
	syscall(SYS_futex, &g_word, FUTEX_WAIT, was, NULL, NULL, 0);
	atomic_fetch_add(&g_dozed, 1);           /* no tail call */
}
static __attribute__((noinline)) void nap(void)
{
	for (;;) {
		const uint32_t was = atomic_load(&g_word);   /* before the flags: a change after this ends doze() */
		if (atomic_load(&g_stop))
			break;
		if (t_slot == 2 && atomic_load(&g_lose) == 1) {
			/* gives the slot back, as for a run of user code */
			t_slot = UINT32_MAX;
			atomic_store(&g_lost, 1);
			while (atomic_load(&g_lose) == 1)
				usleep(1000);
			t_slot = 2;
			um_where_claim(2);
			atomic_store(&g_lost, 2);
			continue;
		}
		doze(was);
	}
	atomic_fetch_add(&g_ready, 1);
}
static void *run(void *a)
{
	t_slot = (uint32_t)(uintptr_t)a;
	if (t_slot == 2)
		atomic_store(&g_tid2, (int)syscall(SYS_gettid));
	um_where_claim(t_slot);
	if (t_slot == 4) {
		sigset_t s;
		sigemptyset(&s);
		sigaddset(&s, SIGURG);
		pthread_sigmask(SIG_BLOCK, &s, NULL);
	}
	const int was = t_slot == 3 ? um_where_call(LK_UUNMAP) : -1;
	if (t_slot == 1) {
		spin();
	} else {
		atomic_fetch_add(&g_ready, 1);
		nap();
	}
	if (t_slot == 3)
		um_where_call(was);
	return NULL;
}

static void expect(int ok, const char *what)
{
	printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
	g_bad += !ok;
}
static void wake(void)
{
	atomic_fetch_add(&g_word, 1);
	syscall(SYS_futex, &g_word, FUTEX_WAKE, 100, NULL, NULL, 0);
}
/* Waits until thread 2 sleeps in doze(), which it leaves only for wake(). The signal that asks makes it ready to run at
   once, so when it sleeps after a question, it has answered. 10 s: then the checks fail and say what they saw */
static void asleep(void)
{
	char n[64], b[256];
	snprintf(n, sizeof(n), "/proc/self/task/%d/stat", atomic_load(&g_tid2));
	for (int i = 0; i < 10000; i++) {
		FILE *f = fopen(n, "r");
		const size_t z = f ? fread(b, 1, sizeof(b) - 1, f) : 0;
		if (f)
			fclose(f);
		b[z] = 0;
		const char *e = strrchr(b, ')');
		if (e && e[1] == ' ' && e[2] == 'S')
			return;
		usleep(1000);
	}
}
/* The answers, when thread 1 has given its own and Linux has counted the time it ran (at its next tick), for which it
   needs a CPU. Each try starts from the same first look */
static int64_t answers(struct um_slot_where *w, uint32_t n)
{
	struct um_slot_where first[5];
	int64_t r = 0;
	memcpy(first, w, n * sizeof(*w));
	for (int i = 0; i < 10000; i++) {
		memcpy(w, first, n * sizeof(*w));
		if ((r = um_where(w, n, 0)) != 0 || (w[0].n && w[0].run_ns))
			break;
		usleep(1000);
	}
	return r;
}
static int has(const struct um_slot_where *w, uintptr_t fn)
{
	for (uint32_t i = 0; i < w->n && i < UM_WHERE_PC; i++)
		if (w->pc[i] - fn < 128)
			return 1;
	return 0;
}

int main(void)
{
	struct um_slot_where w[5];
	pthread_t t[4];
	expect(um_where_init() == 0 && um_where(NULL, 0, 1) == 0 && um_where_on, "switched on");
	for (uintptr_t i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, run, (void *)(i + 1));
	while (atomic_load(&g_ready) != 4)
		usleep(1000);
	asleep();
	memset(w, 0, sizeof(w));
	for (uint32_t i = 0; i < 5; i++)
		w[i].slot = i + 1;                       /* nobody has the last one */
	expect(um_where(w, 5, 1) == 0, "asked");
	usleep(50000);                           /* as long as 3 and 4 are to be seen in their state */
	asleep();
	expect(answers(w, 5) == 0, "answers");
	for (int i = 0; i < 2; i++)
		printf("  thread %d: state %c, %u addresses, answered after %llu us\n", i + 1, w[i].state, w[i].n,
		       (unsigned long long)w[i].ask_ns / 1000);
	expect(w[0].state == 'R' && w[0].run_ns > 0 && has(&w[0], (uintptr_t)spin), "1 computes");
	expect(w[1].state == 'S' && has(&w[1], (uintptr_t)doze) && !w[1].call[0], "2 sleeps");
	expect(!strcmp(w[2].call, "unmap user memory") && w[2].call_ns > 50000000ull, "3 is in a map call");
	expect(w[3].n == 0 && w[3].ask_ns >= 50000000ull && w[3].who, "4 does not answer");
	expect(w[4].who == 0, "5 is not known");
	expect(um_where(w, 5, 1) == 0 && (asleep(), um_where(w, 5, 0)) == 0 && has(&w[1], (uintptr_t)doze), "asked again");
	atomic_store(&g_lose, 1);
	wake();
	while (atomic_load(&g_lost) != 1)
		usleep(1000);
	expect(um_where(&w[1], 1, 1) == 0 && (usleep(20000), um_where(&w[1], 1, 0)) == 0 &&
	       w[1].n == 0, "a lost question");
	atomic_store(&g_lose, 2);
	while (atomic_load(&g_lost) != 2)
		usleep(1000);
	asleep();
	expect(um_where(&w[1], 1, 1) == 0 && (asleep(), um_where(&w[1], 1, 0)) == 0 && has(&w[1], (uintptr_t)doze) &&
	       w[1].ask_ns < 50000000ull, "is over with the next claim");
	w[0].slot = 64;
	expect(um_where(w, 1, 1) < 0, "no such slot");
	atomic_store(&g_stop, 1);
	wake();
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	printf(g_bad ? "test_where: FAIL\n" : "test_where: PASS\n");
	return g_bad != 0;
}
