/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * um_falloc.h - fallocate on a memfd, for every caller in the host.
 *
 * Linux up to at least 6.1 ends a call that allocates with EINTR when any signal is pending for the thread, and gives
 * back what the call had allocated; newer Linux does so only for a fatal signal. The kicks of virtual CPUs and slots
 * are such signals and come at any time. Repeating the call as it is could go on for ever, a large one above all. So
 * the second call has all signals blocked: none is pending for it then, whatever its size, and they are delivered
 * right after it. EINTR can remain only for work that Linux itself does on the way out of the call; then the next one
 * goes through. Punching a hole does not look at signals; it comes this way too, so that no caller has to know.
 *
 * Returns 0 or the Linux error. The caller has to look: a hole that was not punched is memory that did not go back.
 */
#ifndef UM_FALLOC_H
#define UM_FALLOC_H
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

/* again: 1 if the call was repeated (NULL: not asked for) */
static inline int um_fallocate(int fd, int mode, uint64_t off, uint64_t size, int *again)
{
	const uint64_t all = ~0ull;
	uint64_t old;
	int e = fallocate(fd, mode, (off_t)off, (off_t)size) ? errno : 0;

	if (again)
		*again = e == EINTR;
	if (__builtin_expect(e != EINTR, 1))
		return e;
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all, &old, 8);
	do {
		e = fallocate(fd, mode, (off_t)off, (off_t)size) ? errno : 0;
	} while (e == EINTR);
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &old, NULL, 8);
	return e;
}
static inline int um_fpunch(int fd, uint64_t off, uint64_t size)
{
	return um_fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, size, NULL);
}
#endif
