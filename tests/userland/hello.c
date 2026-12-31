/*
 * xnu-um tests/userland: /bin/hello, the execve / posix_spawn target of the conformance suite.
 * Usage: hello <exit-status> [marker]. Prints "hello: pid=N ppid=M marker=..." on fd 1 (nothing when the
 * marker is "-q", used by the fork+exec stress test) and exits
 * with the given status, so the parent can check that exec, argv and wait4 all worked.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "lib/sys.h"

int um_main(int argc, char **argv, char **envp)
{
	(void)envp;
	int st = 0;
	if (argc > 1)
		for (const char *p = argv[1]; *p >= '0' && *p <= '9'; p++)
			st = st * 10 + (*p - '0');
	if (!(argc > 2 && !strcmp(argv[2], "-q")))
		um_printf("hello: pid=%ld ppid=%ld argc=%d marker=%s\n", sys0(SYS_getpid), sys0(SYS_getppid), argc,
		          argc > 2 ? argv[2] : "-");
	return st;
}
