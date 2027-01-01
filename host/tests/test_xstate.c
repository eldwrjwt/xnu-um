/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * test_xstate.c - a traced thread's vector state is read, changed and set (user/skas/x86_64/xstate.h), also on a
 * machine with AMX, where Linux wants more bytes back than a struct um_uregs holds. Traces only its own child. On a machine
 * without AMX the large case does not come up; the line says which one was tested.
 * Copyright (c) 2026 xnu-um contributors.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../user/skas/x86_64/xstate.h"

static int checks, bad;
#define CHECK(c, what) do { \
	checks++; \
	if (!(c)) { \
		bad++; \
		printf("test_xstate: FAIL %s\n", what); \
	} \
} while (0)

int main(void)
{
	static uint8_t a[XS_ROOM] __attribute__((aligned(64))), b[XS_ROOM] __attribute__((aligned(64)));
	uint32_t full = 0, again = 0;
	uint64_t bv;
	int st = 0;
	const pid_t pid = fork();

	if (pid == 0) {
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0)
			_exit(2);
		raise(SIGSTOP);
		/* stops with the state that its parent has set; xmm7 must still be it */
		uint8_t x[16];
		__asm__ volatile("int3; movdqu %%xmm7, %0" : "=m"(x));
		for (int i = 0; i < 16; i++)
			if (x[i] != (uint8_t)(0xa0 + i))
				_exit(3);
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFSTOPPED(st)) {
		printf("test_xstate: no child to trace\n");
		return 1;
	}
	CHECK(ptrace(PTRACE_CONT, pid, NULL, NULL) == 0 && waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) &&
	      WSTOPSIG(st) == SIGTRAP, "the child stops before it looks at xmm7");
	const int n = um_xs_get(pid, a, &full);
	CHECK(n >= 576 && n <= (int)XS_ROOM && full >= (uint32_t)n, "read: a size that fits");
	CHECK(n > 0 && um_xs_set(pid, a, (uint32_t)n, full) == 0, "the state as read is taken back");
	for (int i = 0; i < 16; i++)
		a[160 + 7 * 16 + i] = (uint8_t)(0xa0 + i);
	memcpy(&bv, a + 512, 8);
	bv |= 2;
	memcpy(a + 512, &bv, 8);
	CHECK(n > 0 && um_xs_set(pid, a, (uint32_t)n, full) == 0, "a changed state is taken");
	CHECK(um_xs_get(pid, b, &again) == n && again == full && memcmp(a + 160, b + 160, 256) == 0,
	      "and reads back the same");
	CHECK(ptrace(PTRACE_CONT, pid, NULL, NULL) == 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	      WEXITSTATUS(st) == 0, "the child has it in its register");
	printf("test_xstate: %d checks, %d failures; Linux wants %u bytes, %d used%s\n", checks, bad, full, n,
	       full > XS_ROOM ? " (larger than um_uregs)" : "");
	return bad != 0;
}
