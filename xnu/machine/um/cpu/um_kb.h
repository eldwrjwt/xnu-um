/*
 * xnu-um: shape B kernel halves (prototype, off by default).
 *
 * A kernel half is an XNU kernel thread that runs on its own host thread instead of a vCPU. While it runs it holds
 * a slot (a borrowed XNU CPU in [um_ncpus, um_nslots), claimed with UM_SLOT_LOCKED: kernel_task threads may use the
 * reserved class); when it blocks it gives the slot back and parks its host thread on a futex; a wakeup
 * (thread_setrun) bumps the futex word instead of putting it on a run queue.
 *
 * Off unless the boot-arg um_kb=MASK (bit 0: thread_call worker threads) at um_shape_b >= 2 with a host that has the
 * kernel-half ops (struct um_slot_ops covers kb_futex_wake). Off: every hook is one load and a branch, and the stock
 * functions run unchanged.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _UM_KB_H_
#define _UM_KB_H_

#include <stdint.h>
#include <stdbool.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

#define UM_KB_THREAD_CALL 0x1u      /* um_kb bit 0: thread_call worker threads (continuation thread_call_thread) */
#define UM_KB_IOWL        0x2u      /* bit 1: IOWorkLoop threads (THREAD_TAG_IOWORKLOOP, parked at a continuation) */
#define UM_KB_MPSC        0x4u      /* bit 2: mpsc daemon threads (continuation _mpsc_queue_thread_continue) */

extern bool um_kb_on;               /* set once by um_kb_enable, never cleared */
extern bool um_tc_lat_on;           /* um_w_thread_call.c callout latency histogram (level >= 2) */

struct um_slot_ops_b1;
/* um_slot_cpus_registered (level >= 2, the slots are live): pairing starts for the threads in mask */
void     um_kb_enable(uint32_t mask, const struct um_slot_ops_b1 *ops);
/* why this boot has no in-process mode, NULL if nothing speaks against it. Needs only boot-args and the host's table */
const char *um_ip_refusal(void);
/* machdep.um.slot text */
int      um_kb_snapshot(char *buf, int len);
/* x86_64/um_slot.c: a slot for the calling host thread (UM_SLOT_LOCKED, waits), %gs on it; and its release (the
   timer rescan of an entry exit, %gs = 0, host release) */
uint32_t um_slot_kb_claim(void);
void     um_slot_kb_release(uint32_t slot);
/* x86_64/um_slot.c: keep = give the slot up for a user run, but anyone may take it only if no other slot is free; the
   caller stays its active thread until then. checks: look for a dirty slot, as a release does. reclaim: true = still the
   caller's (%gs on it again), false = taken: claim one. Every keep is followed by one reclaim */
void     um_slot_kb_keep(uint32_t slot, bool checks);
bool     um_slot_kb_reclaim(uint32_t slot, bool count);
/* x86_64/um_slot.c: a timer this slot put on cpu 0's queue that is earlier than cpu 0's deadline -> rescan now
   (a half can run for long; the entry-exit check alone would leave it late). No-op on a vCPU. */
void     um_slot_kb_tnote(void);
/* x86_64/um_slot.c: cpu is a vCPU, or a claimed slot whose active thread is the caller (um_w_smr.c debug check) */
bool     um_slot_owned(uint32_t cpu);
/* um_w_smr.c: at a slot release, still on the slot: true if a sleepable SMR section is still queued on it (must
   not happen: the block hook stalls them like thread_dispatch); also wakes an SMR section waiter (dropped IPI) */
bool     um_smr_slot_release_check(void);
/* um_w_smr.c: boot-arg um_kb_smrt=SECONDS, the SMR test on halves; machdep.um.slot text */
void     um_smrt_start(uint32_t secs);
int      um_smr_snapshot(char *buf, int len);
/* um_w_thread_call.c: per-group idle / active / blocked / pending counts (accounting drift check) */
int      um_tc_snapshot(char *buf, int len);
/* um_w_recount.c: a half starts running on this slot (the slot's last snapshot = now: nothing before is anyone's),
   and stops (the time since is the thread's, at its current level) */
struct thread;
void     um_recount_slot_on(void);
void     um_recount_slot_off(struct thread *th);
/* light bind: keep = copy the slot's last snapshot and take one now, nothing is charged; shift = the slot was not taken: the
   time since at is moved out of the thread's kernel time; settle = it was taken: charge [last, at] to th here (the slot has a
   new snapshot) */
struct recount_snap;
void     um_recount_light_keep(struct recount_snap *last, struct recount_snap *at);
void     um_recount_light_shift(const struct recount_snap *at);
void     um_recount_light_settle(struct thread *th, const struct recount_snap *last, const struct recount_snap *at);

/* User halves (PROTOTYPE): boot-arg um_kb_user=NAME[,NAME...] (or *) at um_shape_b >= 2 pairs the new
   threads of those processes at their first thread_setrun; each then runs its user code from its own host thread
   (um_kb_user_run around the host call, no slot held) instead of a vCPU. Off: one load in um_user_loop. */
extern bool um_kb_user_on;
struct um_uregs;
struct um_uevent;
/* the current thread's pair index on its half if it is a paired user thread, else -1 (interrupts masked) */
int      um_kb_user_cur(void);
/* release the slot, run the user code (host uthread_run_b), claim a slot; 1 = not run (per-thread AST pending) */
int64_t  um_kb_user_run(int idx, uint64_t ut, struct um_uregs *regs, struct um_uevent *ev, uint64_t *user_ns);
/* um_w_thread_act.c AST hook: t locked at splsched, t != current_thread() */
void     um_kb_user_kick(struct thread *t);
/* t is a paired thread that is in its program now, or about to be: it runs, but on no XNU CPU */
bool     um_kb_in_program(struct thread *t);
/* adoption at the first return to user in a new address space (exec): want = filter etc.; adopt = move the current
   thread from its vCPU to a half (does not return when it blocks; returns if no adoption slot is free) */
bool     um_kb_user_want(struct thread *th);
void     um_kb_user_adopt(uint32_t shift);   /* shift: idle-unpair backoff (um_kb_idle) */
void     um_kb_note_repair(void);
/* the pair table grows by chunks and never shrinks; um_trap.c has the transport buffers of each chunk */
#define UM_KB_CHUNK   32u
#define UM_KB_NCHUNK  2048u
bool     um_kb_trap_grow(uint32_t chunk);    /* um_trap.c: buffers for the chunk's pairs (thread context, may block) */

/*
 * In-process mode. A guest process has the kernel mapped; every thread of its program runs on a native thread (a half) in
 * that process and nowhere else. So each such thread holds a place, a pair that is there for it, from its creation (or its
 * program's exec or fork) to its end. um_kb_ip_create is NULL when the mode is off, and nothing below is used then.
 */
extern int64_t (*um_kb_ip_create)(uint64_t *);                  /* host: a new guest process (ip_as_create) */
extern int64_t (*um_ip_unmap_lazy)(void *va, uint64_t size);    /* host: ip_kmem_unmap_lazy, NULL: unmap at once */
extern void (*um_ip_map_wait)(uint64_t va, uint64_t size);      /* host: ip_kmem_map_wait, before the pmap lock */
#define UM_KB_RES     0x80000000u              /* thread machine.specFlags: the thread has a place */
struct task;
bool     um_kb_ip_prepare(struct task *task);  /* thread creation, no locks held: pairs for the places; true = in-process */
bool     um_kb_ip_refuse(struct thread *th, struct task *task);        /* task locked: no place left, the creation fails */
void     um_kb_ip_unreserve(struct thread *th);
bool     um_kb_ip_spare(void);                 /* is there a place for one more thread? takes none */
bool     um_kb_ip_room(void);                  /* a place for the current thread; false: its program starts on the ring */
bool     um_kb_user_all(void);                 /* um_kb_user=*: every program, whatever its name */
bool     um_kb_ip_leave(int idx);              /* its half belongs to another address space (exec): move to a vCPU */
uint32_t um_kb_places(void);                   /* places taken now */

/*
 * A call to the host that can sleep, made in thread context: begin gives the slot of a native thread back
 * (um_kb_host_gives) and end takes one again. In between only the host call: no XNU code, as in a user run. frame:
 * the caller's frame, for the stall record. begin gives NULL, and end does nothing then, on a vCPU and where the
 * thread may not sleep.
 */
struct um_kb_pair;
extern bool um_kb_host_gives;
struct um_kb_pair *um_kb_host_begin(void *frame);
void     um_kb_host_end(struct um_kb_pair *p);
void     um_kb_host_mark(void *frame);         /* only the mark, for a sleep that keeps the slot; NULL: over */

/* a native thread as the stall record sees it */
struct um_kb_look {
	uint32_t    slot;                      /* UM_KB_NO_SLOT: none */
	bool        wants;                     /* it waits for a slot */
	uint64_t    since;                     /* the time of the first look that found it on this slot, or waiting */
	const void *frame;                     /* of its kernel stack, NULL while it runs kernel code or its program */
};
#define UM_KB_NO_SLOT 0xffffffffu
/* false: not a native thread. One caller at a time; since is as exact as the time between two looks */
bool     um_kb_look(struct thread *t, uint64_t now, struct um_kb_look *l);
void     um_kb_host_enable(void);              /* x86_64/um_kb_host.c: boot-arg um_kb_host=1, the file calls */

__END_DECLS

/*
 * Wrapper-TU helper: route a stock function's *calls* to a hook while its *definition* keeps a stock name, without
 * editing the .c. The routing macro pastes UM_KB_PROBE_ onto the first token of its first argument (in its own body,
 * so the argument is not macro-expanded first) and UM_KB_PICK(prefix, UM_KB_PROBE_ ## a) selects: in the definition
 * that token is the parameter's type (UM_KB_PROBE_<type> is defined: prefix##1); at a call it is an expression
 * identifier or a macro name such as THREAD_CONTINUE_NULL (prefix##0). Every call site of a function routed this
 * way must start its first argument with an identifier (checked at build: a pasted "(" does not compile).
 */
#define UM_KB_CAT_(a, b)       a ## b
#define UM_KB_CAT(a, b)        UM_KB_CAT_(a, b)
#define UM_KB_2ND(a, b, ...)   b
#define UM_KB_ISDEF(...)       UM_KB_2ND(__VA_ARGS__, 0, )
#define UM_KB_PICK(prefix, probe) UM_KB_CAT(prefix, UM_KB_ISDEF(probe))
#define UM_KB_PROBE_thread_t           ~, 1,
#define UM_KB_PROBE_thread_continue_t  ~, 1,
#define UM_KB_PROBE_thread_call_func_t ~, 1,

#endif
