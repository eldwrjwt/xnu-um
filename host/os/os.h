/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What the host program needs of the operating system it runs on. The Makefile picks the folder with the code,
 * host/os/linux. Functions marked OS_HERE are in its os_inline.h. The kernel never sees this: include/um/hostops.h
 * stays its only interface. Behind this file so far: parking and time. Not meant to be: user/skas and user/fast,
 * engines made of Linux processes, and dev/hostfs, whose rules are not those of plain files.
 *
 * [ANY] also in a signal handler */
#ifndef UM_OS_H
#define UM_OS_H
#include <stdint.h>

#define OS_HERE static __attribute__((unused))   /* whether it becomes a call is left to the compiler */

/* ---------------- parking ----------------
 * os_park sleeps while *word == value. It ends by os_wake, at `until` (a time of os_now_ns; UINT64_MAX: never), or for
 * no reason: the caller looks at the word again. Not in a signal handler. A signal need not end it. */
enum os_parked {
	OS_WOKEN,       /* by os_wake, or for no reason */
	OS_DIFFERED,    /* *word was not value: no sleep */
	OS_LATE,        /* `until` has passed */
};
OS_HERE enum os_parked os_park(volatile uint32_t *word, uint32_t value, uint64_t until);
/* [ANY] wakes at most n. 0: nobody slept; a system that can not tell says 1 */
OS_HERE int os_wake(volatile uint32_t *word, uint32_t n);
#define OS_ALL UINT32_MAX

/* ---------------- time ---------------- */
OS_HERE uint64_t os_now_ns(void);          /* [ANY] never goes back */
OS_HERE uint64_t os_wall_ns(void);         /* [ANY] since 1970 */
OS_HERE uint64_t os_thread_cpu_ns(void);   /* what this thread has used */
OS_HERE void os_park_exact(uint64_t ns);   /* this thread's os_park may be late by about ns, not by the usual more */
OS_HERE void os_sleep_ns(uint64_t ns);     /* [ANY] the whole time, also when signals come */
OS_HERE void os_yield(void);               /* others first */

#include <os_inline.h>
#endif
