/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Freestanding runtime for the translator benchmarks: the same C source runs as a static arm64 Darwin program under a64run
 * and as a static x86_64 Linux program natively. Only output, exit and a nanosecond clock. */
#ifndef XB_RT_H
#define XB_RT_H
#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__)
static inline long sys3(long nr, long a, long b, long c)
{
	register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x16 __asm__("x16") = nr;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x16) : "memory", "cc");
	return x0;
}
static inline void rt_write(const char *s, size_t n) { sys3(4, 1, (long)s, (long)n); }
__attribute__((noreturn)) static inline void rt_exit(int c) { sys3(1, c, 0, 0); for (;;) {} }
static inline uint64_t rt_ns(void)
{
	uint64_t v, f;
	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) : : "memory");
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f == 1000000000ull ? v : v / f * 1000000000ull + v % f * 1000000000ull / f;
}
#define RT_START __asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n")
#elif defined(__x86_64__)
static inline long sys3(long nr, long a, long b, long c)
{
	long r;
	__asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
	return r;
}
static inline void rt_write(const char *s, size_t n) { sys3(1, 1, (long)s, (long)n); }
__attribute__((noreturn)) static inline void rt_exit(int c) { sys3(231, c, 0, 0); for (;;) {} }
static inline uint64_t rt_ns(void)
{
	struct { long s, ns; } t;
	sys3(228, 1, (long)&t, 0);	/* CLOCK_MONOTONIC */
	return (uint64_t)t.s * 1000000000ull + (uint64_t)t.ns;
}
#define RT_START __asm__(".globl _start\n_start:\n\tmov %rsp, %rdi\n\tand $-16, %rsp\n\tcall cmain\n\thlt\n")
#else
#error "arm64 or x86_64"
#endif

/* The compiler may call these even in a freestanding build. */
__attribute__((used)) void *memcpy(void *d, const void *s, size_t n)
{
	unsigned char *a = d;
	const unsigned char *b = s;
	while (n--)
		*a++ = *b++;
	return d;
}
__attribute__((used)) void *memset(void *d, int c, size_t n)
{
	unsigned char *a = d;
	while (n--)
		*a++ = (unsigned char)c;
	return d;
}
__attribute__((used)) void *memmove(void *d, const void *s, size_t n)
{
	unsigned char *a = d;
	const unsigned char *b = s;
	if (a < b)
		while (n--)
			*a++ = *b++;
	else
		while (n--)
			a[n] = b[n];
	return d;
}
__attribute__((used)) void bzero(void *d, size_t n) { memset(d, 0, n); }

static size_t rt_len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void rt_puts(const char *s) { rt_write(s, rt_len(s)); }
static void rt_putu(uint64_t v)
{
	char b[24];
	int i = 23;
	b[i] = 0;
	do
		b[--i] = (char)('0' + v % 10);
	while (v /= 10);
	rt_puts(b + i);
}
static void rt_puthex(uint64_t v)
{
	char b[17];
	for (int i = 15; i >= 0; i--, v >>= 4)
		b[i] = "0123456789abcdef"[v & 15];
	b[16] = 0;
	rt_puts(b);
}
static int rt_eq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}
#endif
