/*
 * holdlock CASE N: waits that the kernel's record of long waits (boot-arg um_stall=MS) has to show.
 *   hold N      one thread keeps a lock for N ms while another wants it: first an unfair lock, then a mutex. The line
 *               names both threads, so that the log can be compared: the waiter and, as the owner, the holder.
 *   busy N      for N ms eight threads map, fill and unmap 64 MiB each in one address space, so that they wait for the
 *               kernel's own locks. How long depends on the machine.
 * Lines: "@@ML ..."; the last one of a case has PASS or FAIL: the program ran. What the kernel wrote is for the reader.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"
int pthread_threadid_np(pthread_t, uint64_t *);
int pthread_mutex_init(void *, const void *);
int pthread_mutex_lock(void *);
int pthread_mutex_unlock(void *);
void os_unfair_lock_lock(void *);
void os_unfair_lock_unlock(void *);
#define BIG (64ul << 20)
#define THREADS 8

static uint64_t g_mutex[16];            /* a pthread_mutex_t has 64 bytes */
static uint32_t g_unfair;
static volatile uint64_t g_waiter, g_got, g_stop, g_bad, g_turns;
static int g_kind;

static uint64_t now_ms(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		(void)mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

static void lock(void)
{
	if (g_kind == 0)
		os_unfair_lock_lock(&g_unfair);
	else if (pthread_mutex_lock(g_mutex) != 0)
		g_bad = 1;
}

static void unlock(void)
{
	if (g_kind == 0)
		os_unfair_lock_unlock(&g_unfair);
	else if (pthread_mutex_unlock(g_mutex) != 0)
		g_bad = 1;
}

static void *wants_it(void *arg)
{
	uint64_t id = 0;
	(void)pthread_threadid_np(NULL, &id);
	g_waiter = id;
	lock();
	g_got = now_ms();
	unlock();
	return arg;
}

static int hold(unsigned int ms)
{
	static const char *const name[2] = { "unfair", "mutex" };
	uint64_t me = 0;
	(void)pthread_threadid_np(NULL, &me);
	if (pthread_mutex_init(g_mutex, NULL) != 0)
		return 1;
	for (g_kind = 0; g_kind < 2; g_kind++) {
		pthread_t t;
		const uint64_t t0 = now_ms();
		lock();
		if (pthread_create(&t, NULL, wants_it, NULL) != 0)
			return 1;
		usleep(ms * 1000);
		unlock();
		if (pthread_join(t, NULL) != 0 || g_got < t0 + ms)
			g_bad = 1;
		dprintf(1, "@@ML hold %s waiter %lu owner %lu waited %lu ms\n", name[g_kind], g_waiter, me, g_got - t0);
	}
	return g_bad != 0;
}

static void *maps(void *arg)
{
	while (!g_stop) {
		volatile char *p = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED) {
			g_bad = 1;
			break;
		}
		for (size_t i = 0; i < BIG; i += 4096)
			p[i] = 1;
		if (munmap((void *)(unsigned long)p, BIG) != 0)
			g_bad = 1;
		__atomic_fetch_add(&g_turns, 1, __ATOMIC_RELAXED);
	}
	return arg;
}

static int busy(unsigned int ms)
{
	pthread_t t[THREADS];
	int n = 0;
	while (n < THREADS && pthread_create(&t[n], NULL, maps, NULL) == 0)
		n++;
	usleep(ms * 1000);
	g_stop = 1;
	for (int i = 0; i < n; i++)
		(void)pthread_join(t[i], NULL);
	dprintf(1, "@@ML busy threads %d turns %lu\n", n, g_turns);
	return n != THREADS || g_bad != 0;
}

int main(int argc, char **argv)
{
	const int ms = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 0;
	const int is_hold = argc > 2 && strcmp(argv[1], "hold") == 0;

	if (ms < 1 || ms > 60000 || (!is_hold && strcmp(argv[1], "busy") != 0)) {
		dprintf(2, "usage: holdlock hold MS | busy MS\n");
		return 2;
	}
	const int bad = is_hold ? hold((unsigned int)ms) : busy((unsigned int)ms);
	dprintf(1, "@@ML %s %d: %s\n", argv[1], ms, bad ? "FAIL" : "PASS");
	return bad;
}
