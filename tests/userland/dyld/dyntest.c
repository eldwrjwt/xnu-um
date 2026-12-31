/*
 * xnu-um tests/userland: /bin/dyntest, a dynamically linked PIE (LC_LOAD_DYLINKER /usr/lib/dyld, LC_MAIN,
 * one LC_LOAD_DYLIB /usr/lib/libumtest.dylib). Exits 77 when binds, rebases and the call into the dylib work.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../lib/sys.h"

extern int umtest_value;
extern const char *umtest_name;
extern int umtest_add(int, int);
static const char *volatile g_local = "local-rebase";   /* rebase in the main executable */
static int *volatile g_valp = &umtest_value;            /* bind to dylib data */

int um_main(int argc, char **argv, char **envp) { (void)argc; (void)argv; (void)envp; return 126; }

int main(int argc, char **argv, char **envp, char **apple)
{
	(void)envp;
	int ok = umtest_add(2, 3) == 1239 && umtest_value == 1234 && *g_valp == 1234 && !strcmp(umtest_name, "libumtest") &&
	         !strcmp(g_local, "local-rebase") && argc >= 1;
	um_printf("dyntest: argv[0]=%s apple[0]=%s umtest_add(2,3)=%d umtest_name=%s -> %s\n", argv[0],
	          apple && apple[0] ? apple[0] : "-", umtest_add(2, 3), umtest_name, ok ? "ok" : "BAD");
	return ok ? 77 : 1;
}
