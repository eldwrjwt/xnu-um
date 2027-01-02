/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * os.h on Linux, the part that is used where each instruction counts. */
#include <errno.h>
#include <linux/futex.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
/* For um_ip_on alone, and nothing else of an engine: in fast mode the words lie in memory that several processes share,
   and only a shared futex finds a sleeper in another process. Otherwise a private one, which needs no page lookup. */
#include "inproc.h"

static long os_futex(volatile uint32_t *word, int op, uint32_t v, const struct timespec *ts)
{
	if (!um_ip_on)
		op |= FUTEX_PRIVATE_FLAG;
	return syscall(SYS_futex, (uint32_t *)(uintptr_t)word, op, v, ts, NULL, 0);
}

static inline uint64_t os_clock(clockid_t c)
{
	struct timespec ts;
	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
OS_HERE uint64_t os_now_ns(void) { return os_clock(CLOCK_MONOTONIC); }
OS_HERE uint64_t os_wall_ns(void) { return os_clock(CLOCK_REALTIME); }
OS_HERE uint64_t os_thread_cpu_ns(void) { return os_clock(CLOCK_THREAD_CPUTIME_ID); }

OS_HERE enum os_parked os_park(volatile uint32_t *word, uint32_t value, uint64_t until)
{
	struct timespec ts, *tp = NULL;
	if (until != UINT64_MAX) {
		uint64_t now = os_now_ns();
		if (until <= now)
			return OS_LATE;
		uint64_t d = until - now;
		ts.tv_sec = (time_t)(d / 1000000000ull);
		ts.tv_nsec = (long)(d % 1000000000ull);
		tp = &ts;
	}
	if (!os_futex(word, FUTEX_WAIT, value, tp))
		return OS_WOKEN;
	return errno == ETIMEDOUT ? OS_LATE : errno == EAGAIN ? OS_DIFFERED : OS_WOKEN;
}

OS_HERE int os_wake(volatile uint32_t *word, uint32_t n)
{
	return (int)os_futex(word, FUTEX_WAKE, n > INT32_MAX ? INT32_MAX : n, NULL);
}

OS_HERE void os_park_exact(uint64_t ns) { prctl(PR_SET_TIMERSLACK, (unsigned long)ns, 0, 0, 0); }
OS_HERE void os_yield(void) { (void)sched_yield(); }

OS_HERE void os_sleep_ns(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
	while (nanosleep(&ts, &ts))
		;
}
