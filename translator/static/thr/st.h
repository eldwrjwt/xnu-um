/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * st.h: what a static x86_64 program for XNU needs in place of dyld and libSystem's threads. The names a64run uses (pthread_mutex_lock, sigaction,
 * fork ...) are kept, with Apple's types from the system headers; what has no public name begins with st_.
 * The kernel's side: UMPthread/src/kern/kern_support.c, bsd/pthread/pthread_workqueue.c, bsd/dev/i386/unix_signal.c, bsd/kern/sys_ulock.c. */
#pragma once
#undef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 0	/* before any system header: this file's users define memcpy and memset themselves; the checked forms are macros */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* the program itself; its result ends the process. told: the first word on the stack was this file's header (the kernel put us into an arm64 program) */
int st_main(int argc, char **argv, char **envp, char **apple, bool told);

/* One system call through a64r_call (call.S): 0, or the error number. nr has no class; r may be NULL */
int st_sys(uint32_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t r[2]);
uint64_t st_trap(uint32_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d);	/* a Mach trap by its positive number */
__attribute__((noreturn)) void st_die(const char *what, long number);
__attribute__((noreturn)) void st_end(int code);
void st_write(const char *s, size_t n);

/* What the kernel answered when the process registered its threads */
struct st_facts {
	uint64_t main_qos, stack_hint;
	uint32_t features, mutex_policy;
};
extern struct st_facts st_facts __attribute__((visibility("hidden")));

/* A new thread, detached, with a stack of its own. flags: bsdthread_create's (scheduling class or policy, 0x20000000 = suspended). port may be asked for
 * a suspended thread only: another one can be gone before this returns. The signal mask is the caller's. */
int st_thread_new(uint32_t flags, size_t stack, void *(*fn)(void *), void *arg, uint32_t *port);
uint32_t st_port(void);		/* the calling thread's */
uint32_t st_task(void);
uint32_t st_reply_port(void);	/* the calling thread's, made at its first use */
int st_thread_resume(uint32_t port);	/* a kern_return_t */

/* Workqueue threads. up runs in a thread the kernel made; flags are the kernel's own (WQ_FLAG_THREAD_*). events and n: the kernel's list, on return what goes
 * back with the thread. id: only for a workloop. *n == -1: the thread ends after this call; only for threads that were in up before. */
typedef void st_up(uint32_t flags, uint64_t *id, void **events, int *n);
int st_wq_setup(uint64_t serialno_offs, uint64_t label_offs, uint32_t version, st_up *up);
