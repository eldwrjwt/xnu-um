/*
 * xnu-um: shape D, released user threads (scratch nthreads PROTOTYPE): um_urel.c, used by <arch>/um_trap.c and
 * um_w_sched_prim.c.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_UREL_H
#define UM_UREL_H

#include <stdint.h>
#include <stdbool.h>

/* one per user thread (struct um_uthr): its address is the uthread_run2 cookie and the wait event */
struct um_urel_slot {
	volatile uint32_t ready;     /* popped: an event is there (under um_urel_lock) */
	uint32_t          waiting;   /* blocked on it (under um_urel_lock) */
	volatile uint32_t released;  /* 1 from before uthread_run2 until the event is collected (atomic) */
	uint32_t          stop;      /* recall requested: interrupt the stub (under um_urel_lock) */
	volatile uint32_t recallers; /* threads in um_urel_recall waiting for released = 0 (atomic) */
	uint32_t          nice;      /* host nice of the stub thread (um_urel_nice; 0 at uthread_create) */
	volatile uint32_t boosted;   /* the recall promoted the thread (TH_SFLAG_WAITQ_PROMOTED); exchange to 0 undoes */
	uint64_t          t_rec;     /* abs time of the first pending recall, 0 = none (under um_urel_lock) */
	uint64_t          t_wake;    /* the target saw the recall (its block loop returned STOP) */
	uint64_t          t_coll;    /* its collect UM_COLLECT_WAIT returned */
};

/* counters (machdep.um.urel; um_urel_sysctl.c has the names in this order) */
enum {
	UM_UREL_RELEASES, UM_UREL_LINGERED, UM_UREL_RTSYNC, UM_UREL_BLOCKS, UM_UREL_NOBLOCK, UM_UREL_TICKS,
	UM_UREL_TICKSTOP, UM_UREL_ABORTS, UM_UREL_SPURIOUS, UM_UREL_AGAIN, UM_UREL_STALE, UM_UREL_COLLECTS,
	UM_UREL_INTRS, UM_UREL_POPS, UM_UREL_PRESTOP, UM_UREL_RECALLED, UM_UREL_RECALLS, UM_UREL_NICE_SET,
	UM_UREL_NICE_RECREATE, UM_UREL_NICE_TICK, UM_UREL_AST_KICKS, UM_UREL_CAPPED,
	UM_UREL_RH50US, UM_UREL_RH200US, UM_UREL_RH1MS, UM_UREL_RH5MS, UM_UREL_RH20MS, UM_UREL_RHMORE, UM_UREL_BOOSTS,
	UM_UREL_STOP_NICE,
	UM_UREL_RECALL_WAKE_NS, UM_UREL_RECALL_COLL_NS, UM_UREL_RECALL_NS, UM_UREL_USER_NS, UM_UREL_NSTAT
};
enum { UM_UREL_W_EVENT, UM_UREL_W_STOP, UM_UREL_W_AGAIN };

extern bool um_urel_on;
extern uint64_t um_urel_stat[UM_UREL_NSTAT];

void     um_urel_init(void);
uint64_t um_urel_linger(thread_t th);
int      um_urel_stop_nice(void);                     /* 1: a stop puts the stub at nice 0 first */
int      um_urel_nice(thread_t th);                      /* -1: leave the stub's nice as is */
int      um_urel_block(thread_t th, struct um_urel_slot *s);
void     um_urel_note(uint32_t stat);
void     um_urel_running(int delta);                  /* threads running released now: +1 / -1 */
void     um_urel_credit(thread_t th, uint64_t user_ns);   /* recount + cpu_time ledgers; interrupts masked */
void     um_urel_set_released(struct um_urel_slot *s, uint32_t on);
void     um_urel_recall(thread_t th, struct um_urel_slot *s);   /* thread context, no locks held, th != current */
void     um_urel_recall_seen(struct um_urel_slot *s, int collected);  /* the target: 0 = saw it, 1 = collected */
void     um_urel_stop_hook(thread_t th);                 /* <arch>/um_trap.c: recall th if it is released */
void     um_urel_ast_kick(thread_t t);                   /* <arch>/um_trap.c: t locked at splsched, not current */

#endif
