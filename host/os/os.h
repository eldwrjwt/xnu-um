/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What the host program needs of the operating system it runs on. The Makefile picks the folder with the code,
 * host/os/linux. Functions marked OS_HERE are in its os_inline.h. The kernel never sees this: include/um/hostops.h
 * stays its only interface. Behind this file so far: memory, parking and time. Not meant to be: user/skas and
 * user/fast, engines made of Linux processes, and dev/hostfs, whose rules are not those of plain files.
 *
 * Results: 0, or the system's own error number (> 0).
 * [ANY] also in a signal handler */
#ifndef UM_OS_H
#define UM_OS_H
#include <stdbool.h>
#include <stdint.h>

#define OS_HERE static __attribute__((unused))   /* whether it becomes a call is left to the compiler */

/* ---------------- memory ----------------
 * Addresses are taken in areas. An area starts empty: every access faults. Pieces of it, whole pages, are then filled
 * with RAM, with zeros or with a file, and emptied again; no other memory can get into an empty piece meanwhile.
 * All but os_area_take, os_area_drop, os_ram_make and os_ram_drop may be called with a lock of the kernel held: they
 * are short and do not wait. */
enum { OS_READ = 1, OS_WRITE = 2, OS_EXEC = 4 };

OS_HERE uint64_t os_page_size(void);       /* [ANY] */
/* exact: at `at` or not at all. Else there if that is free and aligned, or anywhere. align: a power of 2, or 0: a page.
 * An error: *area is NULL */
OS_HERE int os_area_take(void *at, uint64_t size, uint64_t align, bool exact, void **area);
OS_HERE void os_area_drop(void *area, uint64_t size);                      /* a whole one */

/* RAM that can be seen at several addresses. A page reads zero until it is written, and takes memory only then. */
typedef int os_ram_t;                      /* < 0: none. On Linux a file descriptor; engines of Linux use it as one */
OS_HERE int os_ram_make(const char *name, uint64_t size, os_ram_t *ram);   /* processes started later have it too */
OS_HERE void os_ram_drop(os_ram_t ram);
/* in place of whatever the piece holds */
OS_HERE int os_ram_show(void *at, uint64_t size, int prot, os_ram_t ram, uint64_t off);
/* the system gets the memory; the pages read zero, at every address. An error: it did not get it */
OS_HERE int os_ram_give_back(os_ram_t ram, uint64_t off, uint64_t size);
OS_HERE int os_ram_used(os_ram_t ram, uint64_t *bytes);                    /* what it takes now, swapped out or not */

OS_HERE int os_zeros(void *at, uint64_t size, int prot);                   /* [ANY] private zero pages in the piece */
OS_HERE int os_empty(void *at, uint64_t size);
OS_HERE int os_protect(void *at, uint64_t size, int prot);                 /* of a filled piece; 0: it stays filled */
OS_HERE int os_resident(const void *at, uint64_t pages, uint8_t *yes);     /* a byte a page, bit 0: in memory now */
OS_HERE int os_undumped(void *at, uint64_t size);                          /* not in a memory dump of this process */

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
