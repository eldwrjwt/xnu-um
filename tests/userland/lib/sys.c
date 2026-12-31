/*
 * xnu-um tests/userland shim: entry glue and a tiny libc (string, printf, wrappers).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "sys.h"

int um_out_fd = 1;

void *memset(void *d, int c, size_t n) { u8 *p = d; while (n--) *p++ = (u8)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { u8 *p = d; const u8 *q = s; while (n--) *p++ = *q++; return d; }
void *memmove(void *d, const void *s, size_t n)
{
	u8 *p = d; const u8 *q = s;
	if (p < q) while (n--) *p++ = *q++;
	else { p += n; q += n; while (n--) *--p = *--q; }
	return d;
}
int memcmp(const void *a, const void *b, size_t n)
{
	const u8 *p = a, *q = b;
	for (; n; n--, p++, q++) if (*p != *q) return *p - *q;
	return 0;
}
void bzero(void *d, size_t n) { memset(d, 0, n); }
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (u8)*a - (u8)*b; }

int um_write_all(int fd, const void *buf, size_t n)
{
	const char *p = buf;
	while (n) {
		long r = sys3(SYS_write, fd, p, n);
		if (r == -EINTR) continue;
		if (r <= 0) return -1;
		p += r; n -= (size_t)r;
	}
	return 0;
}

static char *fmt_num(char *e, u64 v, unsigned base, int neg)
{
	*--e = 0;
	do { *--e = "0123456789abcdef"[v % base]; v /= base; } while (v);
	if (neg) *--e = '-';
	return e;
}

void um_printf(const char *f, ...)
{
	static char out[1024];
	size_t o = 0;
	__builtin_va_list ap;
	__builtin_va_start(ap, f);
	for (; *f && o < sizeof(out) - 96; f++) {
		if (*f != '%') { out[o++] = *f; continue; }
		f++;
		int l = 0, zero = 0, left = 0, width = 0;
		for (;; f++) { if (*f == '0') zero = 1; else if (*f == '-') left = 1; else break; }
		while (*f >= '0' && *f <= '9') { width = width * 10 + (*f - '0'); f++; }
		if (width > 64) width = 64;
		while (*f == 'l') { l++; f++; }
		char nb[32], *s = 0;
		switch (*f) {
		case 'd': { s64 v = l ? __builtin_va_arg(ap, s64) : __builtin_va_arg(ap, int);
			s = fmt_num(nb + sizeof(nb), v < 0 ? (u64)-v : (u64)v, 10, v < 0); break; }
		case 'u': { u64 v = l ? __builtin_va_arg(ap, u64) : __builtin_va_arg(ap, unsigned);
			s = fmt_num(nb + sizeof(nb), v, 10, 0); break; }
		case 'x': { u64 v = l ? __builtin_va_arg(ap, u64) : __builtin_va_arg(ap, unsigned);
			s = fmt_num(nb + sizeof(nb), v, 16, 0); break; }
		case 'p': s = fmt_num(nb + sizeof(nb), (u64)__builtin_va_arg(ap, void *), 16, 0);
			out[o++] = '0'; out[o++] = 'x'; break;
		case 's': s = __builtin_va_arg(ap, char *); if (!s) s = "(null)"; break;
		case 'c': out[o++] = (char)__builtin_va_arg(ap, int); break;
		case '%': out[o++] = '%'; break;
		default: out[o++] = '?'; break;
		}
		if (s) {
			int n = (int)strlen(s), pad = width > n ? width - n : 0;
			if (!left && zero && (*s == '-')) { out[o++] = *s++; n--; } /* sign before the zeros */
			if (!left) while (pad-- > 0 && o < sizeof(out) - 1) out[o++] = zero ? '0' : ' ';
			while (*s && o < sizeof(out) - 1) out[o++] = *s++;
			if (left) while (pad-- > 0 && o < sizeof(out) - 1) out[o++] = ' ';
		}
	}
	__builtin_va_end(ap);
	um_write_all(um_out_fd, out, o);
}

__attribute__((noreturn)) void um_exit(int status)
{
	for (;;) sys1(SYS_exit, status);
}

/* Darwin fork: parent rax = child pid, rdx = 0; child rdx = 1 (bsd/kern/kern_fork.c, child_return) */
long um_fork(void)
{
	long r = sys0(SYS_fork);
	if (r < 0) return r;
	return um_last_rdx ? 0 : r;
}

/* Darwin pipe(): the two descriptors come back in rax and rdx */
int um_pipe(int fds[2])
{
	long r = sys0(SYS_pipe);
	if (r < 0) return (int)r;
	fds[0] = (int)r;
	fds[1] = (int)um_last_rdx;
	return 0;
}

void um_sleep_ms(long ms)
{
	struct timeval tv = { ms / 1000, (s32)((ms % 1000) * 1000), 0 };
	sys5(SYS_select, 0, 0, 0, 0, &tv);
}

void *um_mmap(void *addr, size_t len, int prot, int flags, int fd, s64 off)
{
	long r = sys6(SYS_mmap, addr, len, prot, flags, fd, off);
	return (r < 0 && r > -4096) ? MAP_FAILED : (void *)r;
}

__attribute__((noreturn, used)) void um_start_c(long *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);
	char **envp = argv + argc + 1;
	um_exit(um_main(argc, argv, envp));
}
