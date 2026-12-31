/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * inproc_pkey.h - can Linux deliver a signal while a protection key is closed?
 *
 * Fast mode runs user code with the key of all host memory closed, and the alternate signal stack is host memory. Some
 * Linux versions open all keys before they write the frame of a signal; others write it with the rights of the
 * interrupted code. There the write fails, and Linux ends the process with SIGSEGV. A child process tries it.
 *
 * The child is made with clone, not with fork(): the host's data is shared memory by then, and glibc's fork would run
 * the atfork handlers and tidy the list of threads in the child, that is in the host. The child makes only system
 * calls; its stack is its own.
 */
#ifndef UM_INPROC_PKEY_H
#define UM_INPROC_PKEY_H
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* the handler opens all keys before it touches the stack, as um_ip_sigentry_pk does */
__asm__(".pushsection .text\n"
	".p2align 4\n"
	"um_pkey_try_sig:\n"
	"	xorl %eax, %eax\n"
	"	xorl %ecx, %ecx\n"
	"	xorl %edx, %edx\n"
	"	wrpkru\n"
	"	movl $1, um_pkey_try_seen(%rip)\n"
	"	ret\n"
	"um_pkey_try_ret:\n"
	"	movl $15, %eax\n"
	"	syscall\n"
	"	ud2\n"
	".popsection\n");
extern const char um_pkey_try_sig[] __attribute__((visibility("hidden")));
extern const char um_pkey_try_ret[] __attribute__((visibility("hidden")));
volatile int um_pkey_try_seen __attribute__((visibility("hidden"), used));

/* A signal while key is closed; the signal stack has the key stack_key (0: the one that is always open).
   0: it arrived and the program went on. Else the wait status of the child, or -1: it could not be tried. */
static inline int um_pkey_try(int key, int stack_key)
{
	const size_t sz = 65536;
	int st = -1;

	um_pkey_try_seen = 0;
	const pid_t c = (pid_t)syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);

	if (c == 0) {
		const struct { const void *h; unsigned long flags; const void *rest; uint64_t mask; } sa =
			{ um_pkey_try_sig, SA_ONSTACK | 0x04000000 /* SA_RESTORER */, um_pkey_try_ret, 0 };
		const uint64_t none = 0;
		const long p = syscall(SYS_mmap, 0, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		const stack_t ss = { .ss_sp = (void *)p, .ss_size = sz };

		(void)syscall(SYS_prctl, PR_SET_DUMPABLE, 0, 0, 0, 0);  /* no core file */
		if (p == -1 || syscall(SYS_pkey_mprotect, p, sz, PROT_READ | PROT_WRITE, stack_key) != 0 ||
		    syscall(SYS_sigaltstack, &ss, NULL) != 0 || syscall(SYS_rt_sigaction, SIGUSR1, &sa, NULL, 8) != 0 ||
		    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, NULL, 8) != 0)
			(void)syscall(SYS_exit_group, 2);
		__asm__ volatile("wrpkru" :: "a"(1u << (2 * key)), "c"(0), "d"(0) : "memory");
		(void)syscall(SYS_tgkill, syscall(SYS_getpid), syscall(SYS_gettid), SIGUSR1);
		__asm__ volatile("wrpkru" :: "a"(0), "c"(0), "d"(0) : "memory");
		(void)syscall(SYS_exit_group, um_pkey_try_seen == 1 ? 0 : 3);
		__builtin_unreachable();
	}
	while (c > 0 && waitpid(c, &st, 0) < 0 && errno == EINTR)
		;
	return st;
}
#endif
