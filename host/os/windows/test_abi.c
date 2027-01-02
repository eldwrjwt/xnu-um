/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Compiled only, by build.sh. The kernel passes arguments by the System V rules, C code for Windows by others, so each
 * pointer between the two will carry a marker. This must compile as it is, and must not with -DFORGOT=1 (a function
 * without the marker) or -DFORGOT=2 (a function whose callback lacks it): then the compiler finds a forgotten one. */
#ifndef UM_HCALL
#define UM_HCALL __attribute__((sysv_abi))
#endif
#if FORGOT == 1
#define ON_FUNCTION
#else
#define ON_FUNCTION UM_HCALL
#endif
#if FORGOT == 2
#define ON_CALLBACK
#else
#define ON_CALLBACK UM_HCALL
#endif

struct ops {
	int (UM_HCALL *start)(int cpu, void (UM_HCALL *entry)(int cpu));
};

static int ON_FUNCTION start(int cpu, void (ON_CALLBACK *entry)(int cpu))
{
	entry(cpu);
	return cpu;
}

extern const struct ops ops;
const struct ops ops = { .start = start };
