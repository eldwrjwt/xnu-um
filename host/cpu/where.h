/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * where.h: what the host threads that have a CPU slot do (um/hostops_b.h slot_where). Off until the kernel asks for the
 * first time (boot-arg um_stall); then each slot knows its Linux thread and the map call that thread is in. */
#ifndef UM_WHERE_H
#define UM_WHERE_H
#include <stdint.h>
#include <um/hostops.h>
struct um_slot_where;
extern int um_where_on;
void um_where_claim(uint32_t slot);              /* the calling thread has this slot from now on */
int  um_where_call(int kind);                    /* it is in this map call (iplk.h), -1: in none. Returns what it was in */
void um_where_sig(const void *ucontext);         /* from the kick signal, in kernel or host code: answer an open question */
int  um_where_init(void);                        /* before the first slot: the signal for threads of the first process */
int64_t UM_HCALL um_where(struct um_slot_where *w, uint32_t n, uint32_t ask);
#endif
