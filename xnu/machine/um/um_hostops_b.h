/*
 * xnu-um: shape B stage B1 host interface additions (PROPOSAL P-SB1, scratch nthreads; DESIGN-B.md 4.2, 5.1, 6.4).
 *
 * The B0 part (P-SB0) is in include/um/hostops.h since k122y7: struct um_slot_ops (size .. set_slot_entry), the
 * um_boot_ext fields nslots / allow_cpus / slot_ops, UM_SLOT_NOWAIT / NONE / KIND_TIMER, UM_HOSTOPS_SLOTS. This file
 * only carries what B1 appends. struct um_slot_ops is append-only with a size field, so the B1 fields are described
 * here as struct um_slot_ops_b1: the landed struct's fields at the same offsets, then the B1 ones. A host fills a
 * struct um_slot_ops_b1 and hands it over as const struct um_slot_ops *; the kernel casts it back and checks size
 * before it touches a B1 field. Landing P-SB1 moves the B1 fields into struct um_slot_ops itself.
 *
 * Both halves stay opt-in: the host fills the fields only with XNU_UM_SHAPE_B=1, the kernel uses them only with the
 * boot-arg um_shape_b=N (N >= 1); B1 needs N >= 2. With one of the two missing, the kernel behaves exactly as today.
 *
 * The same text is in scratch/nthreads/srcb/include/um/hostops_b.h (host copy).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HOSTOPS_B_H
#define UM_HOSTOPS_B_H

#include <um/hostops.h>

#ifndef UM_HOSTOPS_SLOTS
#error "um_hostops_b.h: include/um/hostops.h has no P-SB0 slot interface (k122y7 and later have it)"
#endif

#define UM_SLOT_LOCKED  2u           /* B1 (DESIGN-B 4.2 rule 4): the caller holds a kernel mutex / rw lock /
                                        turnstile inheritance or is a kernel_task thread: it may take one of the
                                        last UM_SLOT_RESERVE slots, and waits in the reserved class */
#define UM_SLOT_RESERVE 2u           /* reserved slots when nslots - ncpus > UM_SLOT_RESERVE, else none */
#define UM_SLOT_KIND_STRESS 1u       /* B1 entry test: XNU_UM_SLOT_STRESS host threads (boot-arg um_slot_stress=1) */

struct um_slot_ops_b1 {
	/* = struct um_slot_ops (P-SB0, include/um/hostops.h) */
	uint32_t size;                   /* sizeof(struct um_slot_ops_b1) as built by the host */
	uint32_t reserved;
	uint32_t (*slot_claim)(uint32_t flags);
	void     (*slot_release)(uint32_t slot);
	void     (*set_slot_entry)(void (*entry)(uint32_t slot, uint32_t kind));
	/* B1 (present when size covers it): give the host CPU away once (sched_yield). XNU's spin loops call it after
	   spinning 5 us so that a lock holder Linux preempted gets to run (DESIGN-B 5.1, stage 1a of the adaptive locks;
	   the futex parking table is stage 1b). */
	void     (*host_yield)(void);
	/* B1 kernel halves (DESIGN-B 6.4; present when size covers kb_futex_wake). kb_thread_create starts a host thread
	   that is not a vCPU and holds no slot, with an alternate signal stack and a hostops host stack, named "um-kb",
	   and calls fn(arg) on it; the thread ends when fn returns. 0 = started, else an errno. The kernel half claims a
	   slot itself (slot_claim) before it runs kernel code, and releases it before it parks. */
	int      (*kb_thread_create)(void (*fn)(void *arg), void *arg);
	/* Park the calling host thread while *word == val, until a kb_futex_wake on word or deadline_ns (host now_ns
	   clock, UINT64_MAX = none). 0 = woken or the value had changed, 1 = deadline. Must be called without a slot. */
	int      (*kb_futex_wait)(volatile uint32_t *word, uint32_t val, uint64_t deadline_ns);
	/* Wake up to n threads parked on word (the caller changes *word first). Callable from any thread. */
	void     (*kb_futex_wake)(volatile uint32_t *word, uint32_t n);
	/* B2 user halves (DESIGN-B 12.3; present when size covers uthread_run_b): uthread_run for a caller that is a
	   kernel half holding no slot (not a vCPU): no vCPU spin while the stub runs (futex wait at once: the half has
	   nothing else to run and a spin would burn the CPU its stub needs), no per-vCPU kick / cur (only the per-thread
	   uthread_kick reaches it). flags: 0 (reserved). Same return values and events as uthread_run. */
	int64_t  (*uthread_run_b)(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev, uint32_t flags);
};
#ifndef __cplusplus
_Static_assert(__builtin_offsetof(struct um_slot_ops_b1, slot_claim) == __builtin_offsetof(struct um_slot_ops, slot_claim) &&
    __builtin_offsetof(struct um_slot_ops_b1, slot_release) == __builtin_offsetof(struct um_slot_ops, slot_release) &&
    __builtin_offsetof(struct um_slot_ops_b1, set_slot_entry) == __builtin_offsetof(struct um_slot_ops, set_slot_entry) &&
    __builtin_offsetof(struct um_slot_ops_b1, host_yield) == sizeof(struct um_slot_ops),
    "um_slot_ops_b1: the P-SB0 struct um_slot_ops prefix, then the B1 fields");
#endif
/* the B1 field f is present in o (built by a host that knows it) */
#define UM_SLOT_OPS_HAS(o, f) ((o)->size >= __builtin_offsetof(struct um_slot_ops_b1, f) + sizeof(void *) && (o)->f != 0)

#endif
