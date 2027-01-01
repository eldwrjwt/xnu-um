/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * um_sighold.h - run one host call with every signal held, for calls that Linux restarts from the start.
 *
 * A file call on an overlayfs export (tools/run-macos.sh OVL=, userxattr: no metacopy) that changes a file of a lower
 * layer first copies the whole file up: an open for writing, a set or removed xattr (hostfs keeps owner and mode in
 * one), chmod, utimes, rename, link. Where the upper layer cannot clone the file (ext4, xfs without reflink), Linux
 * copies it in 1 MiB steps through splice, and splice_from_pipe_next() stops with -ERESTARTSYS as soon as any signal
 * is pending (Linux 6.1 and 6.12). The kick signal of a virtual CPU has SA_RESTART, so the call starts again
 * at byte 0; a kick deferred in host code comes again every millisecond (cpu.c RETRY_NS), and a file of some hundred
 * MiB is then never copied: the vCPU stays in the call, and the guest stands still. With
 * every signal held there is nothing pending for the call; the signals are delivered right after it. That vCPU takes
 * no interrupt for the length of one copy, as it would not inside the call anyway.
 *
 * Costs two rt_sigprocmask calls and two clock reads. Only for calls that can copy a file up, not for reads or writes to an fd that is
 * already open for writing. errno is kept. Touch guest buffers (um_ip_touch) before the held call, not inside it.
 */
#ifndef UM_SIGHOLD_H
#define UM_SIGHOLD_H
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <sys/syscall.h>
#include <unistd.h>

/* every signal but the answers to this thread's own faults (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS): a fault
   with its signal held ends the process at once, and those signals do not restart a copy */
#define UM_SIGHOLD_SYNC ((1ull << (SIGSEGV - 1)) | (1ull << (SIGBUS - 1)) | (1ull << (SIGILL - 1)) | \
			 (1ull << (SIGFPE - 1)) | (1ull << (SIGTRAP - 1)) | (1ull << (SIGSYS - 1)))

static inline uint64_t um_sig_hold(void)
{
	const uint64_t all = ~UM_SIGHOLD_SYNC;
	uint64_t old = 0;
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all, &old, 8);
	return old;
}

static inline uint64_t um_sig_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* a held call that took 100 ms or more says so, with its place: how long that vCPU took no interrupt (a copy-up) */
static inline void um_sig_unhold(uint64_t old, uint64_t t0, const char *file, int line)
{
	const int e = errno;
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &old, NULL, 8);
	const uint64_t d = um_sig_ns() - t0;
	if (__builtin_expect(d >= 100000000ull, 0)) {
		char b[200];
		int n = snprintf(b, sizeof(b), "xnu-um: a host call held signals for %llu ms (%s:%d; a copy-up?)\n",
				 (unsigned long long)(d / 1000000), file, line);
		if (n > 0)
			(void)!write(2, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
	}
	errno = e;
}

/* UM_SIGHELD(expr): the value of expr, evaluated with every signal held. -DUM_SIGHOLD_TEST_OFF (tests/hostfs
   test_cpup_off only): without the hold, to show the host's own behaviour beside the fixed build */
#ifdef UM_SIGHOLD_TEST_OFF
#define UM_SIGHELD(expr) (expr)
#else
#define UM_SIGHELD(expr) ({                          \
	const uint64_t um_sh_old_ = um_sig_hold();   \
	const uint64_t um_sh_t0_ = um_sig_ns();      \
	__typeof__(expr) um_sh_r_ = (expr);          \
	um_sig_unhold(um_sh_old_, um_sh_t0_, __FILE__, __LINE__); \
	um_sh_r_;                                    \
})
#endif
#endif
