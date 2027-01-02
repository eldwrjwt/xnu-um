/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * Shared by the Windows probes. A probe reports facts, one "name: value" line each. It judges nothing, uses no network
 * and changes no setting of the machine. Compiler: clang for the MSVC target (GNU inline assembly is needed).
 */
#ifndef UM_WIN_PROBE_H
#define UM_WIN_PROBE_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 4096ull

static inline void say(const char *name, const char *fmt, ...)
{
	va_list ap;
	printf("%s: ", name);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);         /* a later crash must not take earlier lines with it */
}

static inline uint64_t now_ns(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER t;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t);
	return (uint64_t)(t.QuadPart / f.QuadPart) * 1000000000ull +
	    (uint64_t)(t.QuadPart % f.QuadPart) * 1000000000ull / (uint64_t)f.QuadPart;
}

static inline int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* sorts v */
static inline void say_times(const char *name, uint64_t *v, size_t n)
{
	if (!n) {
		say(name, "no samples");
		return;
	}
	qsort(v, n, sizeof(*v), cmp_u64);
	say(name, "median %llu ns, best %llu, 99%% %llu, samples %llu", (unsigned long long)v[n / 2],
	    (unsigned long long)v[0], (unsigned long long)v[n - 1 - n / 100], (unsigned long long)n);
}

/* an API that older import libraries lack; NULL = not in this Windows */
static inline void *api(const char *dll, const char *name)
{
	HMODULE m = LoadLibraryExA(dll, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	return m ? (void *)GetProcAddress(m, name) : NULL;
}

#endif
