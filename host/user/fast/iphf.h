/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * The heap file's ranges in one process: which of them it lacks, and mapping only those (user/fast/inproc.c).
 *
 * A process maps each range whole, with one call, or not at all, so its first page tells (not so where other mappings
 * were there before the range: the server at boot, see um_ip_heap_region). A range the process has stays
 * as it is: another thread may be in a Linux call with a buffer there, and a new mapping over it (with no rights until
 * the caller sets them) would fail that call with EFAULT. A new mapping comes without rights: the caller sets them once
 * its guard is on.
 * No malloc, no stdio: it runs in the handler of a fault. Also used by tests/test_iphf.c. */
#ifndef UM_IPHF_H
#define UM_IPHF_H
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* a system call that changes the mappings, of kind LK_KMMAP or LK_KUNMAP: inproc.c counts them (iplk.h) */
#ifndef UM_IPHF_LK
#define UM_IPHF_LK(kind, call) (call)
#endif

struct um_hf_rng { uint64_t va, size, off; };  /* bit i of a mask: r[i]; its pages are the file's from off on */

static inline int um_hf_mapped(uint64_t va)
{
	unsigned char mc;
	return syscall(SYS_mincore, va, 4096, &mc) == 0;
}
/* the ranges of all that this process lacks */
static inline unsigned um_hf_lacks(const struct um_hf_rng *r, unsigned all)
{
	unsigned out = 0;
	for (unsigned m = all; m; m &= m - 1)
		if (!um_hf_mapped(r[__builtin_ctz(m)].va))
			out |= m & -m;
	return out;
}
/* maps the ranges of out, without rights: 0 or the errno of the first failure; what it mapped then stays */
static inline int um_hf_mmap(const struct um_hf_rng *r, unsigned out, int fd)
{
	for (unsigned m = out; m; m &= m - 1) {
		const struct um_hf_rng *x = &r[__builtin_ctz(m)];
		if (UM_IPHF_LK(LK_KMMAP, syscall(SYS_mmap, x->va, x->size, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, fd,
		                                 x->off)) != (long)x->va)
			return errno;
	}
	return 0;
}
static inline void um_hf_munmap(const struct um_hf_rng *r, unsigned out)
{
	for (unsigned m = out; m; m &= m - 1) {
		const struct um_hf_rng *x = &r[__builtin_ctz(m)];
		(void)UM_IPHF_LK(LK_KUNMAP, syscall(SYS_munmap, x->va, x->size));
	}
}
#endif
