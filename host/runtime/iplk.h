/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * iplk.h: who holds a guest process's mmap_lock (XNU_UM_INPROC_LK=1, a measurement: off by default). Every call of the
 * host that takes it is recorded per process with start, end, CPU time and whether it slept. A kernel-window fault that
 * took over 1 ms looks up what overlapped it. A call that did not sleep got the lock at once, so its time is hold time. */
#ifndef UM_IPLK_H
#define UM_IPLK_H
#include <errno.h>
#include <stdint.h>
enum { LK_KMMAP, LK_KREMAP, LK_KPROT, LK_KUNMAP, LK_UMMAP, LK_UPROT, LK_UUNMAP, LK_UOTHER, LK_TMOVE, LK_TUNMAP, LK_TDROP, LK_TMISC,
       LK_SCAN, LK_QUERY, LK_CLONE, LK_UFFD, LK_PUNCH, LK_EXIT, LK_N, SY_FUTEX = LK_N, SY_FUTEX2, SY_YIELD, SY_THREAD, SY_SLOTWAKE, SY_SLOTWAIT, SY_KBWAKE, SY_N };
#ifdef UM_SYCPU
/* test builds: CPU time of the host's own Linux calls by kind: every call is counted, one in 16 is timed with the thread's CPU clock */
#include <stdatomic.h>
#include <time.h>
struct um_sy { _Atomic uint64_t n, t, cpu; } __attribute__((aligned(64)));
extern struct um_sy um_sy_st[SY_N];
extern __thread uint32_t um_sy_c;
static inline uint64_t um_sy_now(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
#define UM_SY(kind, call) __extension__({ \
	struct um_sy *sy_ = &um_sy_st[kind]; \
	atomic_fetch_add_explicit(&sy_->n, 1, memory_order_relaxed); \
	const int sm_ = (++um_sy_c & 15) == 0; \
	const uint64_t c0_ = sm_ ? um_sy_now() : 0; \
	const long syr_ = (long)(call); \
	if (sm_) { \
		const int sye_ = errno; \
		atomic_fetch_add_explicit(&sy_->cpu, um_sy_now() - c0_, memory_order_relaxed); \
		atomic_fetch_add_explicit(&sy_->t, 1, memory_order_relaxed); \
		errno = sye_; \
	} \
	syr_; })
#else
#define UM_SY(kind, call) (call)
#endif
extern int um_ip_lk_on;
struct ipp;
extern __thread struct ipp *um_ip_lk_for;         /* the calls act on this process's mappings, not on the caller's */
struct um_ip_lk { void *r; uint64_t cpu; long sw; };
struct um_ip_lk um_ip_lk_begin(int kind, uint64_t len);
void um_ip_lk_end(struct um_ip_lk b);
#define UM_IP_LK(kind, len, call) __extension__({ \
	struct um_ip_lk lk_ = um_ip_on && um_ip_lk_on ? um_ip_lk_begin(kind, len) : (struct um_ip_lk){ 0 }; \
	const long lkr_ = (long)UM_SY(kind, call); \
	if (lk_.r) { \
		const int lke_ = errno; \
		um_ip_lk_end(lk_); \
		errno = lke_; \
	} \
	lkr_; })
#endif
