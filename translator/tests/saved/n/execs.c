/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * With FORKS, shell FILE: like a shell, 20 times fork, exec of FILE in the child, wait; then it ends by exit.
 * With END: says so and ends by exit. Else, execs FILE: some blocks of its own, a try that fails, then FILE takes its place (execve). Started by gonel. A program that ends like this never calls exit. */
#include "sv.h"
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
void start(uint64_t at, uint64_t size, const uint64_t *sp) __asm__("_main");
void start(uint64_t at, uint64_t size, const uint64_t *sp)
{
	(void)at, (void)size;
#ifdef END
	(void)sp;
	out("EXECS END\n");
	SYS(1, 0, 0, 0, 0, 0, 0);
#elif defined FORKS
	const uint64_t none[1] = { 0 };
	const uint64_t words[2] = { sp[1] > 1 ? sp[3] : 0, 0 };
	const uint64_t me = SYS(20, 0, 0, 0, 0, 0, 0).v;
	int good = 0;
	for (int i = 0; i < 20; i++) {
		int32_t status = -1;
		struct ret f = SYS(2, 0, 0, 0, 0, 0, 0), w;
		if (SYS(20, 0, 0, 0, 0, 0, 0).v != me) {	/* the child */
			SYS(59, words[0], words, none, 0, 0, 0);
			SYS(1, 1, 0, 0, 0, 0, 0);
		}
		if (f.err)
			break;
		do w = SYS(7, f.v, &status, 0, 0, 0, 0); while (w.err && w.v == 4);
		good += !w.err && w.v == f.v && !status;
	}
	out(good == 20 ? "SHELL END\n" : "SHELL BAD\n");
	SYS(1, good != 20, 0, 0, 0, 0, 0);
#else
	const uint64_t none[1] = { 0 };
	const uint64_t words[2] = { sp[1] > 1 ? sp[3] : 0, 0 };
	if (!words[0] || !SYS(59, "/there/is/no/such/file", words, none, 0, 0, 0).err)
		out("EXECS BAD\n");
	out("EXECS goes\n");
	SYS(59, words[0], words, none, 0, 0, 0);
	out("EXECS came back BAD\n");
	SYS(1, 1, 0, 0, 0, 0, 0);
#endif
}
