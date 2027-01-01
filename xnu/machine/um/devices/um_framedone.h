/*
 * xnu-um: between um_framedone.c and the wrapper of kdebug.c (um_w_kdebug.c).
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_FRAMEDONE_H
#define UM_FRAMEDONE_H

#include <stdbool.h>
#include <stdint.h>

#define UM_KD_CSC 0x31d0u       /* WindowServer's events for the steps of a frame: class 0x31, subclass 0xd0 */

/* um_framedone.c: a program sent an event of UM_KD_CSC. In its system call, no lock held */
void um_framedone_event(uint32_t id);

/* um_w_kdebug.c. um_kdebug_watch takes ktrace_lock (may sleep); EBUSY: a trace session uses kdebug */
int  um_kdebug_watch(bool on);
/* still on? A trace session ends it. maps: filters mapped by programs meanwhile, strays: events of other classes */
bool um_kdebug_watching(uint64_t *maps, uint64_t *strays);

#endif
