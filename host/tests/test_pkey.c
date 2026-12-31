/*
 * test_pkey.c - the trial of a signal with a closed protection key (arch/x86_64/inproc_pkey.h).
 * With the signal stack under the open key it must always pass. With the stack under the closed key it passes or the
 * child gets SIGSEGV, as this Linux does it; anything else is an error of the trial. As the host does, the test
 * keeps its process id in shared memory, and an atfork handler writes it: the trial must leave it as it was.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#if defined(__x86_64__)
#include <pthread.h>
#include "x86_64/inproc_pkey.h"

static volatile pid_t *g_pid;
static void pid_refresh(void) { *g_pid = getpid(); }

int main(void)
{
	const int k = (int)syscall(SYS_pkey_alloc, 0, 0);

	if (k <= 0) {
		printf("test_pkey: no protection keys here, skipped\n");
		return 0;
	}
	g_pid = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_pid == MAP_FAILED || pthread_atfork(NULL, NULL, pid_refresh))
		return 2;
	pid_refresh();
	const int open = um_pkey_try(k, 0), closed = um_pkey_try(k, k);
	const int segv = WIFSIGNALED(closed) && WTERMSIG(closed) == SIGSEGV;
	printf("test_pkey: stack under the open key: status %#x; under the closed one: status %#x (%s)\n", open, closed,
	    closed == 0 ? "the signal arrives: keys work" : segv ? "Linux cannot write the frame: fast mode runs without keys" : "error");
	const int kept = *g_pid == getpid();
	printf("test_pkey: the stored process id is %s\n", kept ? "unchanged" : "the child's: error");
	return open != 0 || (closed != 0 && !segv) || !kept;
}
#else
int main(void)
{
	printf("test_pkey: only on x86_64, skipped\n");
	return 0;
}
#endif
