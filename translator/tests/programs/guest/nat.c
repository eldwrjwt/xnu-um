/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * A native x86_64 macOS program for the tests of exec and spawn: prints its environment, ends with 0. */
long write(int, const void *, unsigned long);
int main(int argc, char **argv, char **env)
{
	(void)argc;
	(void)argv;
	for (; *env; env++) {
		unsigned long n = 0;
		while ((*env)[n])
			n++;
		write(1, *env, n);
		write(1, "\n", 1);
	}
	return 0;
}
