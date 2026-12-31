/*
 * What the in-process engine (inproc.c) needs from the architecture. runtime/<arch>/inproc_arch_inl.h has the constants and the small inline
 * functions, runtime/<arch>/inproc_arch.c the rest, ipentry.S the ways into and out of user code. The neutral file names no register, no system call
 * number that only one architecture has and no protection key instruction.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_INPROC_ARCH_H
#define UM_INPROC_ARCH_H
#include "inproc.h"
#include "um/hostops.h"
#include <signal.h>
#include <stdint.h>
#include <ucontext.h>

/*
 * From inproc_arch_inl.h:
 *   IP_PG, IP_PGSH           the page of the kernel table: one word for each; also the page Linux maps
 *   IA_ASZ                   alternate signal stack with struct ipthr at its base
 *   IA_TASK_TOP              end of user addresses
 *   IA_RSEQ_SIG              signature Linux wants before an rseq abort address
 *   ia_pause()               a spin's hint to the CPU. The spins count these: one should take some 50 ns, as PAUSE does on x86_64
 *   ia_ticks()               cycle counter, for statistics only
 *   ia_tp()                  this thread's thread pointer, as um_ip_clone was given it
 *   ia_keys_open()           this thread may touch kernel memory (protection keys); nothing without keys
 *   ia_code_changed(a, n)    code at [a, a + n) was written: the CPUs must fetch it again
 * It may also define any function declared below as static inline.
 */
#define IA_THERE 1u                           /* the page is mapped, the rights are not enough */
#define IA_WRITE 2u                           /* not set is no proof: arm64 reports an atomic write to a page that is not there as a read */
#define IA_EXEC  16u
#define IA_KEY   32u                          /* only the protection key was in the way */
#define UPG_ENTRY 192                /* the user page with the trampoline's address (an interface: rewritten call sites) */
#if defined(__x86_64__)
#include "x86_64/inproc_arch_inl.h"
#elif defined(__aarch64__)
#include "arm64/inproc_arch_inl.h"
#else
#error "inproc: no such architecture"
#endif

/* ---- start */
int  ia_check(void);                          /* 0: this host can run it; else a message was printed */
int  ia_key_alloc(void);                      /* a protection key, or -1: none, everything runs without */
int  ia_key_set(uint64_t va, uint64_t size, int prot, int key);    /* 0, or -1 and errno */

/* ---- thread control blocks of the C library. t: what the thread pointer will be */
int  ia_tid_off(void);                        /* offset of the thread's Linux id from the thread pointer, may be negative; 0: not found. For the first thread */
/* a block of _dl_allocate_tls as a new thread needs it. img, fsz, sz, align: PT_TLS, sz rounded up to align */
void ia_tls_fill(uint8_t *t, const void *img, uint64_t fsz, uint64_t sz, uint64_t align);

/* ---- a guest process, from inside */
void ia_filter_on(void);                      /* user code's system calls become SIGSYS, also a private futex of ours; never returns on failure */
void ia_signals_on(const int *sig, unsigned n);    /* handler um_ip_sigc, by way of ipentry.S */
void ia_thread_init(struct ipthr *h);         /* each new thread, once, after thr_enter */
void ia_upg_init(void);                       /* the user page that rewritten call sites read is mapped: fill it in */

/* ---- a signal frame. h: the thread's record, for what the entry code put there */
uint64_t ia_pc(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h);
void ia_set_pc(ucontext_t *uc, uint64_t pc);
uint32_t ia_access(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h);        /* IA_ bits of a SIGSEGV */
/* the arguments of the system call that a SIGSYS is about */
void ia_sys_args(const siginfo_t *si, const ucontext_t *uc, const struct ipthr *h, uint64_t a[6]);
/* user registers, thread pointer and vector state to h->u. part: the frame is in the way out to user code (um_ip_exit_lo .. hi); what that code has
   not loaded yet stays as h->u has it */
void ia_regs_out(struct ipthr *h, const siginfo_t *si, const ucontext_t *uc, int part);
#ifdef UM_SYCPU
void ia_hold(const ucontext_t *uc, const struct ipthr *h);         /* test builds: a marked thread stays in user mode for a while (guest/ho/held.c) */
void ia_hold_say(void);
#endif

/* ---- ipentry.S */
extern const char um_ip_exit_lo[], um_ip_exit_hi[];        /* the way out to user code: a frame there is user state, partly loaded */
long um_ip_clone(long flags, void *sp, void (*fn)(void *), void *arg, void *tls, int *ctid, int *pfd);    /* pfd: with CLONE_PIDFD */
void um_ip_leave(struct ipthr *h, int rc) __attribute__((noreturn));    /* back to um_ip_enter's caller, on its host stack */
void um_ip_sigc(int sig, siginfo_t *si, void *ucv, struct ipthr *h, uint32_t was);    /* inproc.c; was: the thread was in user code */
#endif
