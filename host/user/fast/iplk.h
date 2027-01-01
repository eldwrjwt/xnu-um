/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * iplk.h: who holds a guest process's mmap_lock (XNU_UM_INPROC_LK=1, a measurement: off by default). Every call of the
 * host that takes it is recorded per process with start, end, CPU time and whether it slept. A kernel-window fault that
 * took over 1 ms looks up what overlapped it. A call that did not sleep got the lock at once, so its time is hold time. */
#ifndef UM_IPLK_H
#define UM_IPLK_H
#include <errno.h>
#include <stdint.h>
#include "where.h"
enum { LK_KMMAP, LK_KREMAP, LK_KPROT, LK_KUNMAP, LK_UMMAP, LK_UPROT, LK_UUNMAP, LK_UOTHER, LK_TMOVE, LK_TUNMAP, LK_TDROP, LK_TMISC,
       LK_SCAN, LK_QUERY, LK_CLONE, LK_UFFD, LK_PUNCH, LK_EXIT, LK_N };
extern int um_ip_lk_on;
struct ipp;
extern __thread struct ipp *um_ip_lk_for;         /* the calls act on this process's mappings, not on the caller's */
struct um_ip_lk { void *r; uint64_t cpu; long sw; };
struct um_ip_lk um_ip_lk_begin(int kind, uint64_t len);
void um_ip_lk_end(struct um_ip_lk b);
#define UM_IP_LK(kind, len, call) __extension__({ \
	struct um_ip_lk lk_ = um_ip_on && um_ip_lk_on ? um_ip_lk_begin(kind, len) : (struct um_ip_lk){ 0 }; \
	const int lkw_ = um_ip_on && __builtin_expect(um_where_on, 0) ? um_where_call(kind) : -2; \
	const long lkr_ = (long)(call); \
	if (lkw_ != -2) \
		(void)um_where_call(lkw_); \
	if (lk_.r) { \
		const int lke_ = errno; \
		um_ip_lk_end(lk_); \
		errno = lke_; \
	} \
	lkr_; })
#endif
