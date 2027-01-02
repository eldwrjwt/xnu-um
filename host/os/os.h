/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What the host program needs of the operating system it runs on. The Makefile picks the folder with the code,
 * host/os/linux. Functions marked OS_HERE are in its os_inline.h. The kernel never sees this: include/um/hostops.h
 * stays its only interface. Behind this file so far: memory, plain files, the console, parking, time, faults and
 * kicks.
 * Not meant to be: user/skas and user/fast, engines made of Linux processes, and dev/hostfs, whose rules are not those
 * of plain files.
 *
 * Results: 0, or an error number of <errno.h> (> 0), unless it says something else.
 * [ANY] also in a signal handler */
#ifndef UM_OS_H
#define UM_OS_H
#include <stdbool.h>
#include <stdint.h>

#ifndef OS_HERE                            /* defined empty by a system that has them as ordinary functions in files */
#define OS_HERE static __attribute__((unused))   /* whether it becomes a call is left to the compiler */
#endif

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
/* the same for single pages that are replaced later, each for itself, while other threads use the others */
OS_HERE int os_ram_show_pages(void *at, uint64_t size, int prot, os_ram_t ram, uint64_t off);
/* the system gets the memory; the pages read zero, at every address. An error: it did not get it. ENOTSUP, here and for
 * os_ram_used: this system can not, ever */
OS_HERE int os_ram_give_back(os_ram_t ram, uint64_t off, uint64_t size);
OS_HERE int os_ram_used(os_ram_t ram, uint64_t *bytes);                    /* what it takes now, swapped out or not */

OS_HERE int os_zeros(void *at, uint64_t size, int prot);                   /* [ANY] private zero pages in the piece */
OS_HERE int os_empty(void *at, uint64_t size);
OS_HERE int os_protect(void *at, uint64_t size, int prot);                 /* of a filled piece; 0: it stays filled */
/* what the container of this process allows, 0: no limit known */
OS_HERE uint64_t os_memory_limit(void);
/* a byte a page, bit 0: in memory now, or unknown */
OS_HERE int os_resident(const void *at, uint64_t pages, uint8_t *yes);
OS_HERE int os_undumped(void *at, uint64_t size);                          /* not in a memory dump of this process */
OS_HERE void os_malloc_trim(void);         /* what free() has kept goes back to the system, if it can be asked to */

/* ---------------- plain files: the kernel, kexts, collections ---------------- */
typedef int os_file_t;                     /* < 0: none. On Linux a file descriptor; engines of Linux use it as one */
OS_HERE int os_file_open(const char *path, os_file_t *f);                  /* to read */
OS_HERE void os_file_close(os_file_t f);                                   /* what was shown or viewed of it stays */
OS_HERE int os_file_size(os_file_t f, uint64_t *size);
/* in a piece of an area, in place of whatever it holds. own: writes stay in this process; else there are none */
OS_HERE int os_file_show(void *at, uint64_t size, int prot, os_file_t f, uint64_t off, bool own);
OS_HERE int os_file_view(os_file_t f, uint64_t size, const void **p);      /* to read, anywhere */
OS_HERE void os_file_view_end(const void *p, uint64_t size);
OS_HERE void os_file_view_idle(const void *p, uint64_t size);              /* it stays, but is hardly needed now */

enum os_kind { OS_NOT_THERE, OS_FILE, OS_FOLDER, OS_OTHER };
OS_HERE enum os_kind os_kind_of(const char *path);
/* fn for each name in the folder, in no order; "." and ".." may be among them */
OS_HERE int os_folder_each(const char *path, void (*fn)(void *arg, const char *name), void *arg);

/* ---------------- console ---------------- */
OS_HERE void os_say(const void *b, uint64_t n);                            /* [ANY] messages of the host program */
OS_HERE int64_t os_console_write(const void *b, uint64_t n);               /* how much was written, or -error number */
OS_HERE bool os_console_ready(void);                                       /* os_console_read would not wait */
OS_HERE int64_t os_console_read(void *b, uint64_t n);                      /* how much was read, or -error number */
OS_HERE bool os_console_size(uint32_t *columns, uint32_t *rows);           /* false: it has none */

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

/* ---------------- interrupted threads ----------------
 * A fault or a kick stops a thread between two instructions and calls a function on it, which may change the registers
 * the thread goes on with. Thread-local variables are the thread's own. The function may use what is [ANY]. */
typedef struct os_context os_context;      /* such a thread, until the function returns */
#if defined(__x86_64__)                    /* arm64 follows: its host still reads Linux' own record */
struct os_regs {                           /* sse and wider registers stay as they are */
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
};
OS_HERE void os_context_get(const os_context *c, struct os_regs *r);       /* [ANY] */
OS_HERE void os_context_set(os_context *c, const struct os_regs *r);       /* [ANY] */
#endif

enum os_fault_kind {
	OS_FAULT_MEMORY,        /* no page there, or not for this access */
	OS_FAULT_ILLEGAL,       /* not an instruction */
	OS_FAULT_BREAK,         /* x86_64: int3; rip is behind it */
	OS_FAULT_DIVIDE,        /* and other faults of arithmetic */
};
struct os_fault {
	enum os_fault_kind kind;
	int access;             /* of OS_FAULT_MEMORY: OS_READ, OS_WRITE or OS_EXEC */
	uint64_t addr;          /* likewise; ~0: the processor does not say */
};
/* fn for each fault in this process. true: go on. false: it was not meant to happen, the process ends. Once. */
OS_HERE int os_on_fault(bool (*fn)(os_context *c, const struct os_fault *f));

typedef int os_thread_t;                   /* 0: none. On Linux its thread number */
OS_HERE os_thread_t os_thread_self(void);  /* a name for the calling thread, good until it ends. Once a thread */
/* fn on each thread that is kicked. A kick during fn comes after it. Once, and before the first kick */
OS_HERE int os_on_kick(void (*fn)(os_context *c));
/* [ANY] soon, also when it computes; when it sleeps in the system perhaps only after that. EAGAIN: too many are on
 * their way, one of them will come */
OS_HERE int os_kick(os_thread_t t);

/* For a thread that will run kernel code, whose stacks are small: faults and kicks get a stack of their own, where the
 * system can do that. Until the thread ends */
OS_HERE int os_fault_stack(void);
/* Whether the calling thread takes kicks; the threads it starts begin like it. One that does not must not be kicked */
OS_HERE void os_take_kicks(bool yes);
/* two thread-local variables that assembler code of the calling thread will use: hstack.S */
OS_HERE void os_thread_words(void *a, void *b);
OS_HERE uint32_t os_thread_id(void);       /* [ANY] tells the threads of the process apart; never 0 */

OS_HERE uint32_t os_cpus(void);            /* how many this process may keep busy, its container's limit too; >= 1 */
/* the calling thread stays on the n-th of the CPUs (and round again) that the process had at the first call. Its number
 * in the system; -1: not done */
OS_HERE int os_thread_pin(uint32_t n);

#include <os_inline.h>
#endif
