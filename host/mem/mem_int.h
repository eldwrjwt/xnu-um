/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Between mem.c and the parts of it that only some systems have: memlazy.c and memnat.c. */
#ifndef UM_MEM_INT_H
#define UM_MEM_INT_H
#include <stdint.h>
#include "runtime_int.h"
#include "os.h"

/* mem.c */
static inline int prot_of(uint32_t p)
{
	return ((p & UM_PROT_READ) ? OS_READ : 0) | ((p & UM_PROT_WRITE) ? OS_WRITE : 0) |
	       ((p & UM_PROT_EXEC) ? OS_EXEC : 0);
}
int um_krange_holds(uint64_t va, uint64_t size);       /* in one range that the host handed out */
int um_kwin_holds(uint64_t va, uint64_t size);         /* in the kernel window; without one, as um_krange_holds */

/* memlazy.c */
void um_lazy_fill_ops(struct um_hostops *ops);

/* memnat.c */
uint64_t um_nat_open(uint64_t want);                   /* makes its memory: want, or 0 */
void um_nat_close(void);                               /* no window after all, before um_nat_place */
int um_nat_place(void *va, uint64_t pa, uint64_t size);    /* 0 or an error number; size 0: no window */
void um_nat_fill_ops(struct um_hostops *ops);
#endif
