/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * A thread of a guest process, for the engine itself. Apart from inproc.h because it holds a Linux signal record, which
 * the other files of the host program have no use for. */
#ifndef UM_IPTHR_H
#define UM_IPTHR_H
#include "inproc.h"
#include <signal.h>

struct ipthr {                       /* base of a guest process thread's alternate signal stack (64 KiB aligned) */
	uint64_t fs, ksp;                /* offsets 0..47: x86_64/ipentry.S */
	volatile uint32_t in_user, pad0;
	_Atomic uint32_t *kickp;
	uint64_t ufs;
	uint64_t upg;                    /* offset 40: this thread's page at IP_UPG */
	int sig, early;                  /* the event that ended the user run; early = user code did not start */
	struct um_uregs *u;              /* where the handler stores the user registers */
	uint8_t *fpimg;                  /* and the FP image */
	uint64_t ts[3];                  /* offset 72: rdtsc after XRSTOR, after the trampoline opened the key, after XSAVE */
	uint32_t xt;                     /* offset 96: take them */
	uint32_t trf, pad1;              /* offset 100: XNU_UM_INPROC_TRF bits: 1 vector state on demand, 2 return by a jump, 4 timers */
	uint32_t fast;                   /* offset 108: this run may leave by a jump: a trampoline call returns to its site */
	uint64_t g[23];                  /* the signal frame's registers */
	siginfo_t si;
	struct ipp *pp;
	struct ipthr *next;
	void (*fn)(void *);
	void *arg;
	void *tcb;
	uint8_t *stk;
	int slot;                        /* its index: control block, record, stacks, user page */
	uint64_t tr_va;                  /* sig -1: address of the syscall instruction the trampoline stood in for */
	int tid;                         /* cleared by Linux when the thread is gone */
};
#endif
