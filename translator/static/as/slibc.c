/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * slibc.c: the C library of the static a64run: only the functions that a64run and its engine use, under their own names and with Apple's types. System calls go to the
 * kernel directly. Threads, locks and signals are in ../thr/st.c. */
#include "as.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/vm_statistics.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define ROUND(x, n) (((x) + (n) - 1) & ~(uint64_t)((n) - 1))
typedef unsigned long long ull;

char **as_apple;

/* ---- start ---- */

int main(int argc, char **argv, char **envp);
bool host_exec_told(char **apple);	/* run.h: what region_who() goes by */
typedef void begin_fn(int, char **, char **, char **);
extern begin_fn *const g_begin[] __asm__("section$start$__DATA$__mod_init_func"), *const g_begin_end[] __asm__("section$end$__DATA$__mod_init_func");

int st_main(int argc, char **argv, char **envp, char **apple, bool told)
{
	if (told != host_exec_told(apple))	/* told: the first word on the stack; a program that exec started must always meet the rule */
		st_die("it is unclear whether the kernel started this program, first word", told);
	as_sandbox_rule(told);
	as_apple = apple;
	for (begin_fn *const *f = g_begin; f < g_begin_end; f++)	/* the C++ files' own data */
		(*f)(argc, argv, envp, apple);
	return main(argc, argv, envp);
}

/* ---- system calls ---- */

static long ret(int e, const uint64_t r[2])
{
	if (!e)
		return (long)r[0];
	errno = e;
	return -1;
}
#define CALL(nr, a, b, c, d, e, f) ({ uint64_t r_[2] = { 0, 0 }; int e_ = st_sys(nr, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f), r_); ret(e_, r_); })

ssize_t write(int fd, const void *p, size_t n) { return CALL(4, fd, p, n, 0, 0, 0); }
int close(int fd) { return (int)CALL(6, fd, 0, 0, 0, 0, 0); }
ssize_t pread(int fd, void *p, size_t n, off_t at) { return CALL(153, fd, p, n, at, 0, 0); }
int fstat(int fd, struct stat *s) { return (int)CALL(339, fd, s, 0, 0, 0, 0); }
int stat(const char *path, struct stat *s) { return (int)CALL(338, path, s, 0, 0, 0, 0); }
int faccessat(int fd, const char *path, int mode, int flag) { return (int)CALL(466, fd, path, mode, flag, 0, 0); }
pid_t getpid(void) { return (pid_t)CALL(20, 0, 0, 0, 0, 0, 0); }
uid_t geteuid(void) { return (uid_t)CALL(25, 0, 0, 0, 0, 0, 0); }
gid_t getegid(void) { return (gid_t)CALL(43, 0, 0, 0, 0, 0, 0); }
int issetugid(void) { return (int)CALL(327, 0, 0, 0, 0, 0, 0); }
int chdir(const char *path) { return (int)CALL(12, path, 0, 0, 0, 0, 0); }
int fchdir(int fd) { return (int)CALL(13, fd, 0, 0, 0, 0, 0); }
int chroot(const char *path) { return (int)CALL(61, path, 0, 0, 0, 0, 0); }
int getdtablesize(void) { return (int)CALL(89, 0, 0, 0, 0, 0, 0); }
int kill(pid_t p, int sig) { return (int)CALL(37, p, sig, 1, 0, 0, 0); }	/* 1: by POSIX's rules */
int getrusage(int who, struct rusage *u) { return (int)CALL(117, who, u, 0, 0, 0, 0); }
int munmap(void *p, size_t n) { return (int)CALL(73, p, n, 0, 0, 0, 0); }
int mprotect(void *p, size_t n, int prot) { return (int)CALL(74, p, n, prot, 0, 0, 0); }
void *mmap(void *p, size_t n, int prot, int flags, int fd, off_t at) { return (void *)CALL(197, p, n, prot, flags, (int64_t)fd, at); }
void _exit(int code) { st_end(code); }

int open(const char *path, int flags, ...)
{
	va_list ap;
	va_start(ap, flags);
	const int mode = flags & O_CREAT ? va_arg(ap, int) : 0;
	va_end(ap);
	return (int)CALL(5, path, flags, mode, 0, 0, 0);
}

int fcntl(int fd, int what, ...)
{
	va_list ap;
	va_start(ap, what);
	const uint64_t arg = va_arg(ap, uint64_t);	/* an int or a pointer: the kernel takes what belongs to the request */
	va_end(ap);
	return (int)CALL(92, fd, what, arg, 0, 0, 0);
}

int usleep(useconds_t us)
{
	struct timeval t = { us / 1000000, (int)(us % 1000000) };
	return (int)CALL(93, 0, 0, 0, 0, &t, 0);	/* select on nothing */
}

int pause(void)
{
	sigset_t now = 0;
	pthread_sigmask(SIG_BLOCK, NULL, &now);
	return (int)CALL(111, now, 0, 0, 0, 0, 0);	/* sigsuspend */
}

int sysctlbyname(const char *name, void *old, size_t *oldn, void *new, size_t newn)
{
	return (int)CALL(274, name, strlen(name), old, oldn, new, newn);
}

long sysconf(int what)
{
	if (what == _SC_PAGESIZE)
		return 4096;
	st_die("sysconf was asked for", what);
}

int clock_gettime(clockid_t c, struct timespec *t)	/* only the engine's figures and pthread_cond_timedwait's caller ask: one clock for both, whichever is named */
{
	extern uint64_t mach_absolute_time(void);
	(void)c;
	const uint64_t n = mach_absolute_time();
	*t = (struct timespec){ (time_t)(n / 1000000000), (long)(n % 1000000000) };
	return 0;
}

void (*signal(int sig, void (*h)(int)))(int)
{
	struct sigaction a = { .sa_flags = SA_RESTART }, o;
	a.sa_handler = h;
	return sigaction(sig, &a, &o) ? SIG_ERR : o.sa_handler;
}

/* setjmp without the signal mask: the only form the engine uses */
__asm__(".text\n .globl _sigsetjmp, _siglongjmp\n_sigsetjmp:\n testl %esi, %esi\n jne 1f\n movq (%rsp), %rax\n movq %rbx, (%rdi)\n movq %rbp, 8(%rdi)\n movq %r12, 16(%rdi)\n movq %r13, 24(%rdi)\n"
	" movq %r14, 32(%rdi)\n movq %r15, 40(%rdi)\n leaq 8(%rsp), %rdx\n movq %rdx, 48(%rdi)\n movq %rax, 56(%rdi)\n xorl %eax, %eax\n ret\n1: ud2\n"
	"_siglongjmp:\n movl %esi, %eax\n testl %eax, %eax\n jne 2f\n incl %eax\n2: movq (%rdi), %rbx\n movq 8(%rdi), %rbp\n movq 16(%rdi), %r12\n movq 24(%rdi), %r13\n movq 32(%rdi), %r14\n"
	" movq 40(%rdi), %r15\n movq 48(%rdi), %rsp\n jmpq *56(%rdi)\n");
_Static_assert(sizeof(sigjmp_buf) >= 64, "eight registers");

/* ---- bytes and texts ---- */

int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *p = a, *q = b;
	for (; n; n--, p++, q++)
		if (*p != *q)
			return *p - *q;
	return 0;
}

void *memmove(void *to, const void *from, size_t n)
{
	unsigned char *t = to;
	const unsigned char *f = from;
	if ((uintptr_t)t - (uintptr_t)f >= n)
		return memcpy(to, from, n);
	while (n >= 8) {	/* overlapping, to is above from: from the end */
		uint64_t v;
		n -= 8;
		__builtin_memcpy_inline(&v, f + n, 8);
		__builtin_memcpy_inline(t + n, &v, 8);
	}
	while (n--)
		t[n] = f[n];
	return to;
}

void *memchr(const void *s, int c, size_t n)
{
	for (const unsigned char *p = s; n; n--, p++)
		if (*p == (unsigned char)c)
			return (void *)p;
	return NULL;
}

void memset_pattern16(void *to, const void *pat, size_t n)
{
	unsigned char *t = to;
	for (; n >= 16; n -= 16, t += 16)
		__builtin_memcpy_inline(t, pat, 16);
	memcpy(t, pat, n);
}

void as_bzero(void *p, size_t n) { memset(p, 0, n); }
__asm__(".globl ___bzero, _bzero\n .set ___bzero, _as_bzero\n .set _bzero, _as_bzero\n");

int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
	for (; n && *a && *a == *b; n--)
		a++, b++;
	return n ? (unsigned char)*a - (unsigned char)*b : 0;
}

char *strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c)
			return (char *)s;
		if (!*s)
			return NULL;
	}
}

char *strrchr(const char *s, int c)
{
	const char *r = NULL;
	do
		if (*s == (char)c)
			r = s;
	while (*s++);
	return (char *)r;
}

char *strstr(const char *s, const char *what)
{
	const size_t n = strlen(what);
	for (; *s || !n; s++)
		if (!strncmp(s, what, n))
			return (char *)s;
	return NULL;
}

size_t strcspn(const char *s, const char *any)
{
	size_t n = 0;
	while (s[n] && !strchr(any, s[n]))
		n++;
	return n;
}

long strtol(const char *s, char **end, int base)	/* plain decimal numbers: a kernel's version, an option */
{
	unsigned long v = 0;
	const char *p = s;
	const bool minus = *p == '-';
	if (base != 10 && base)
		st_die("strtol was asked for base", base);
	p += minus;
	while (*p >= '0' && *p <= '9')
		v = v * 10 + (unsigned long)(*p++ - '0');
	if (end)
		*end = (char *)p;
	return minus ? -(long)v : (long)v;
}

/* ---- printing ---- */

struct out { char *b; size_t n, max; };

static void put(struct out *o, char c)
{
	if (o->n + 1 < o->max)
		o->b[o->n] = c;
	o->n++;
}

static void field(struct out *o, const char *sign, const char *s, size_t n, size_t zeros, int width, bool left, bool zero)
{
	const size_t l = strlen(sign) + zeros + n, w = width > 0 ? (size_t)width : 0;
	size_t pad = w > l ? w - l : 0;
	if (!left && !zero)
		for (; pad; pad--)
			put(o, ' ');
	for (; *sign; sign++)
		put(o, *sign);
	if (!left)
		for (; pad; pad--)
			put(o, '0');
	for (; zeros; zeros--)
		put(o, '0');
	for (size_t i = 0; i < n; i++)
		put(o, s[i]);
	for (; pad; pad--)
		put(o, ' ');
}

int vsnprintf(char *b, size_t max, const char *f, va_list ap)
{
	struct out o = { b, 0, max };
	for (; *f; f++) {
		bool left = false, zero = false, alt = false, plus = false, space = false;
		int width = 0, prec = -1, size = 4;
		char d[32], sign[4] = "";
		if (*f != '%') {
			put(&o, *f);
			continue;
		}
		for (f++;; f++) {
			if (*f == '-') left = true;
			else if (*f == '0') zero = true;
			else if (*f == '#') alt = true;
			else if (*f == '+') plus = true;
			else if (*f == ' ') space = true;
			else break;
		}
		if (*f == '*') {
			width = va_arg(ap, int), f++;
			if (width < 0)
				left = true, width = -width;
		} else {
			while (*f >= '0' && *f <= '9')
				width = width * 10 + (*f++ - '0');
		}
		if (*f == '.') {
			prec = 0;
			if (*++f == '*')
				prec = va_arg(ap, int), f++;
			else
				while (*f >= '0' && *f <= '9')
					prec = prec * 10 + (*f++ - '0');
		}
		for (;; f++) {
			if (*f == 'h') size = size == 2 ? 1 : 2;
			else if (*f == 'l' || *f == 'z' || *f == 'j' || *f == 't' || *f == 'q') size = 8;
			else break;
		}
		int i = sizeof d;
		uint64_t v;
		switch (*f) {
		case '%':
			put(&o, '%');
			continue;
		case 'c':
			d[0] = (char)va_arg(ap, int);
			field(&o, "", d, 1, 0, width, left, false);
			continue;
		case 's': {
			const char *s = va_arg(ap, const char *);
			size_t n = 0;
			if (!s)
				s = "(null)";
			while ((prec < 0 || n < (size_t)prec) && s[n])
				n++;
			field(&o, "", s, n, 0, width, left, false);
			continue;
		}
		case 'f': case 'e': case 'g': {		/* figures for people: always the plain form */
			double x = va_arg(ap, double);
			uint64_t p10 = 1;
			if (prec < 0) prec = 6;
			if (prec > 9) prec = 9;
			for (int k = 0; k < prec; k++) p10 *= 10;
			if (__builtin_signbit(x)) sign[0] = '-', x = -x;
			if (!(x < 9e18 / (double)p10)) {	/* also NaN */
				field(&o, sign, x != x ? "nan" : "huge", x != x ? 3 : 4, 0, width, left, false);
				continue;
			}
			v = (uint64_t)(x * (double)p10 + 0.5);
			for (int k = 0; k < prec; k++, v /= 10) d[--i] = (char)('0' + v % 10);
			if (prec) d[--i] = '.';
			do d[--i] = (char)('0' + v % 10); while (v /= 10);
			field(&o, sign, d + i, sizeof d - (size_t)i, 0, width, left, zero && !left);
			continue;
		}
		case 'd': case 'i': {
			int64_t x = size == 8 ? va_arg(ap, int64_t) : va_arg(ap, int);
			if (size == 2) x = (short)x;
			if (size == 1) x = (signed char)x;
			v = x < 0 ? 0 - (uint64_t)x : (uint64_t)x;
			if (x < 0) sign[0] = '-';
			else if (plus) sign[0] = '+';
			else if (space) sign[0] = ' ';
			break;
		}
		case 'p':
			alt = true, size = 8;
			__attribute__((fallthrough));
		case 'u': case 'x': case 'X': case 'o':
			v = size == 8 ? va_arg(ap, uint64_t) : va_arg(ap, unsigned);
			if (size == 2) v = (unsigned short)v;
			if (size == 1) v = (unsigned char)v;
			break;
		default:
			st_die("a message has a form that is not known here:", *f);
		}
		const unsigned base = *f == 'x' || *f == 'X' || *f == 'p' ? 16 : *f == 'o' ? 8 : 10;
		if (alt && base == 16 && (v || *f == 'p'))
			sign[0] = '0', sign[1] = *f == 'X' ? 'X' : 'x';
		if (v || prec)
			do
				d[--i] = (*f == 'X' ? "0123456789ABCDEF" : "0123456789abcdef")[v % base];
			while (v /= base);
		const size_t n = sizeof d - (size_t)i;
		field(&o, sign, d + i, n, prec > 0 && (size_t)prec > n ? (size_t)prec - n : 0, width, left, zero && !left && prec < 0);
	}
	if (max)
		b[o.n < max ? o.n : max - 1] = 0;
	return (int)o.n;
}

int snprintf(char *b, size_t max, const char *f, ...)
{
	va_list ap;
	va_start(ap, f);
	const int n = vsnprintf(b, max, f, ap);
	va_end(ap);
	return n;
}

/* Three streams without a buffer: 1, 2, and one whose text goes nowhere (a set-id program keeps the engine's messages to itself). */
static FILE g_file[3] = { { ._flags = __SNBF | __SWR, ._file = 1 }, { ._flags = __SNBF | __SWR, ._file = 2 }, { ._flags = __SNBF | __SWR, ._file = -1 } };
FILE *__stdoutp = &g_file[0], *__stderrp = &g_file[1];

size_t fwrite(const void *restrict p, size_t s, size_t n, FILE *restrict f)
{
	const char *b = p;
	for (size_t l = s * n; l && f->_file >= 0;) {
		const ssize_t k = write(f->_file, b, l);
		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			return 0;
		b += k, l -= (size_t)k;
	}
	return n;
}

int __swbuf(int c, FILE *f)
{
	const char b = (char)c;
	f->_w = 0;
	return fwrite(&b, 1, 1, f) ? (unsigned char)c : EOF;
}

int puts(const char *s) { return fwrite(s, 1, strlen(s), stdout) == strlen(s) && __swbuf('\n', stdout) != EOF ? 0 : EOF; }
int fflush(FILE *f) { return (void)f, 0; }
void flockfile(FILE *f) { (void)f; }
void funlockfile(FILE *f) { (void)f; }
FILE *fmemopen(void *restrict b, size_t n, const char *restrict mode) { return (void)b, (void)n, (void)mode, &g_file[2]; }
FILE *fopen(const char *restrict path, const char *restrict mode) { return (void)path, (void)mode, NULL; }	/* only the engine's debug files, off here */

int fprintf(FILE *restrict f, const char *restrict m, ...)
{
	char b[1024];
	va_list ap;
	va_start(ap, m);
	const int n = vsnprintf(b, sizeof b, m, ap);
	va_end(ap);
	fwrite(b, 1, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1, f);
	return n;
}

void abort(void)
{
	signal(SIGABRT, SIG_DFL);
	sigset_t s = 1u << (SIGABRT - 1);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	kill(getpid(), SIGABRT);
	st_die("abort", 0);
}

void __assert_rtn(const char *fn, const char *file, int line, const char *what)
{
	fprintf(stderr, "a64run: %s:%d: %s: not true: %s\n", file, line, fn ? fn : "", what);
	abort();
}

void as_thrown(const char *file, int line);
void as_thrown(const char *file, int line)
{
	fprintf(stderr, "a64run: the translator can not go on: %s:%d (errno %d)\n", file, line, errno);
	abort();
}

/* ---- memory ----
 * Small blocks come in 40 sizes from pieces of 1 MiB that are never given back; larger ones are mappings of their own. Each block has 16 bytes in front. Not for signal handlers. */
struct head { uint32_t magic, kind; void *raw; };	/* raw: where the block begins; an aligned one lies further in */
enum { MAGIC = 0x61363472, KINDS = 40, BIG = 255, PIECE = 1 << 20 };
_Static_assert(sizeof(struct head) == 16, "keeps blocks on 16 bytes");
static pthread_mutex_t g_heap = PTHREAD_MUTEX_INITIALIZER;
static void *g_free[KINDS];
static char *g_new, *g_new_end;

static size_t kind_size(unsigned k) { return k < 8 ? 16 * ((size_t)k + 1) : (size_t)(4 + k % 4 + 1) << (5 + (k - 8) / 4); }	/* 16 .. 128, then four in each doubling: 160, 192, 224, 256, 320 .. 32768 */

static unsigned kind_for(size_t n)
{
	if (n <= 128)
		return n ? (unsigned)((n - 1) / 16) : 0;
	const unsigned top = 63 - (unsigned)__builtin_clzll(n - 1);	/* 2^top < n <= 2^(top + 1) */
	return 8 + (top - 7) * 4 + (unsigned)((n - 1) >> (top - 2) & 3);
}

static void *pages(size_t n)	/* n in 16 KiB pages, zero; on 16 KiB, so that no page is shared with the arm64 program */
{
	uint64_t a = 0;
	return as_vm_map(&a, n, 0x3fff, VM_FLAGS_ANYWHERE, PROT_READ | PROT_WRITE) ? NULL : (void *)a;
}

static void *take(size_t n, size_t align)
{
	const size_t front = align > 16 ? align : 16;
	char *raw, *p;
	if (n > PTRDIFF_MAX - align - PIECE)
		goto none;
	const unsigned k = n + front > 32768 ? BIG : kind_for(n + front);
	if (k == BIG) {
		const size_t len = ROUND(n + front + 16, 0x4000);
		if (!(raw = pages(len)))
			goto none;
		*(size_t *)raw = len;
		p = (char *)ROUND((uintptr_t)raw + 32, front);
	} else {
		pthread_mutex_lock(&g_heap);
		raw = g_free[k];
		if (raw) {
			g_free[k] = *(void **)raw;
		} else {
			const size_t s = kind_size(k);
			if ((size_t)(g_new_end - g_new) < s) {
				if (!(g_new = pages(PIECE))) {
					g_new_end = NULL;
					pthread_mutex_unlock(&g_heap);
					goto none;
				}
				g_new_end = g_new + PIECE;
			}
			raw = g_new;
			g_new += s;
		}
		pthread_mutex_unlock(&g_heap);
		p = (char *)ROUND((uintptr_t)raw + 16, front);
	}
	*((struct head *)p - 1) = (struct head){ MAGIC, k, raw };
	return p;
none:
	errno = ENOMEM;
	return NULL;
}

static struct head *head_of(void *p)
{
	struct head *h = (struct head *)p - 1;
	if (h->magic != MAGIC)
		st_die("a block of memory was not made here or was written over:", (long)h->magic);
	return h;
}

static size_t room(void *p)
{
	const struct head *h = head_of(p);
	return (h->kind == BIG ? *(size_t *)h->raw : kind_size(h->kind)) - (size_t)((char *)p - (char *)h->raw);
}

void free(void *p)
{
	if (!p)
		return;
	struct head *h = head_of(p);
	void *raw = h->raw;
	const unsigned k = h->kind;
	h->magic = 0;
	if (k == BIG) {
		if (munmap(raw, *(size_t *)raw))
			st_die("memory is not taken back, error", errno);
		return;
	}
	pthread_mutex_lock(&g_heap);
	*(void **)raw = g_free[k];
	g_free[k] = raw;
	pthread_mutex_unlock(&g_heap);
}

void *malloc(size_t n) { return take(n, 16); }
void *aligned_alloc(size_t align, size_t n) { return take(n, align); }

void *calloc(size_t n, size_t s)
{
	size_t all;
	if (__builtin_mul_overflow(n, s, &all)) {
		errno = ENOMEM;
		return NULL;
	}
	void *p = take(all, 16);
	if (p && (head_of(p)->kind != BIG))
		memset(p, 0, all);
	return p;
}

void *realloc(void *p, size_t n)
{
	if (!p)
		return malloc(n);
	const size_t have = room(p);
	if (n <= have)
		return p;
	void *q = malloc(n);
	if (q) {
		memcpy(q, p, have);
		free(p);
	}
	return q;
}

char *strdup(const char *s)
{
	const size_t n = strlen(s) + 1;
	char *p = malloc(n);
	return p ? memcpy(p, s, n) : NULL;
}

/* ---- the rest of the locks ---- */

int pthread_mutex_trylock(pthread_mutex_t *m)		/* as in st.c: the word after __sig is 0 or the owner's port */
{
	uint32_t none = 0;
	return atomic_compare_exchange_strong_explicit((_Atomic uint32_t *)((char *)m + 8), &none, st_port(), memory_order_acquire, memory_order_relaxed) ? 0 : EBUSY;
}

/* Waiting for a word: the word after __sig counts the calls that wake. A thread reads it under the lock and sleeps only while it is unchanged. It may also wake without
 * a reason, as POSIX allows. */
static _Atomic uint32_t *calls(pthread_cond_t *c) { return (_Atomic uint32_t *)((char *)c + 8); }

static int ulock(uint32_t nr, uint32_t op, _Atomic uint32_t *p, uint32_t v)	/* COMPARE_AND_WAIT, NO_ERRNO: the answer is 0 or -error */
{
	uint64_t r[2];
	const int e = st_sys(nr, op | 1 | 0x1000000, (uint64_t)p, v, 0, 0, 0, r);
	return e ? e : -(int)r[0];
}

int pthread_cond_wait(pthread_cond_t *restrict c, pthread_mutex_t *restrict m)
{
	const uint32_t v = atomic_load_explicit(calls(c), memory_order_relaxed);
	pthread_mutex_unlock(m);
	const int e = ulock(515, 0, calls(c), v);
	if (e > 0 && e != EINTR && e != EFAULT)
		st_die("a condition can not be waited for, error", e);
	pthread_mutex_lock(m);
	return 0;
}

/* until: on the clock of clock_gettime above. ETIMEDOUT when it is over, else 0, also when woken without a reason: the caller looks again. */
int pthread_cond_timedwait(pthread_cond_t *restrict c, pthread_mutex_t *restrict m, const struct timespec *restrict until)
{
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	const int64_t us = ((int64_t)until->tv_sec - now.tv_sec) * 1000000 + (until->tv_nsec - now.tv_nsec) / 1000;
	if (us <= 0)
		return ETIMEDOUT;
	const uint32_t v = atomic_load_explicit(calls(c), memory_order_relaxed);
	uint64_t r[2];
	pthread_mutex_unlock(m);
	int e = st_sys(515, 1 | 0x1000000, (uint64_t)calls(c), v, us < 1000000 ? (uint64_t)us : 1000000, 0, 0, r);	/* microseconds, 0 would be for ever; at most a second at once */
	if (!e)
		e = -(int)r[0];
	if (e > 0 && e != EINTR && e != EFAULT && e != ETIMEDOUT)
		st_die("a condition can not be waited for, error", e);
	pthread_mutex_lock(m);
	return e == ETIMEDOUT && us <= 1000000 ? ETIMEDOUT : 0;
}

int pthread_cond_broadcast(pthread_cond_t *c)
{
	int e;
	atomic_fetch_add_explicit(calls(c), 1, memory_order_release);
	while ((e = ulock(516, 0x100, calls(c), 0)) == EINTR)	/* WAKE_ALL */
		;
	if (e > 0 && e != ENOENT)
		st_die("those who wait for a condition can not be woken, error", e);
	return 0;
}

/* A lock its owner may take again (std::recursive_mutex, the one for static data of functions): owner and number behind the lock's own word. */
struct again { pthread_mutex_t *m; _Atomic uint32_t *owner; uint32_t *n; };
static struct again again(pthread_mutex_t *m) { return (struct again){ m, (_Atomic uint32_t *)((char *)m + 16), (uint32_t *)((char *)m + 20) }; }

int as_again_lock(pthread_mutex_t *m);
int as_again_try(pthread_mutex_t *m);
int as_again_unlock(pthread_mutex_t *m);
int as_again_lock(pthread_mutex_t *m)
{
	const struct again a = again(m);
	if (atomic_load_explicit(a.owner, memory_order_relaxed) != st_port()) {
		pthread_mutex_lock(m);
		atomic_store_explicit(a.owner, st_port(), memory_order_relaxed);
	}
	++*a.n;
	return 0;
}
int as_again_try(pthread_mutex_t *m)
{
	const struct again a = again(m);
	if (atomic_load_explicit(a.owner, memory_order_relaxed) != st_port()) {
		if (pthread_mutex_trylock(m))
			return EBUSY;
		atomic_store_explicit(a.owner, st_port(), memory_order_relaxed);
	}
	++*a.n;
	return 0;
}
int as_again_unlock(pthread_mutex_t *m)
{
	const struct again a = again(m);
	if (atomic_load_explicit(a.owner, memory_order_relaxed) != st_port())
		st_die("a lock is given back by a thread that does not have it:", (long)st_port());
	if (!--*a.n) {
		atomic_store_explicit(a.owner, 0, memory_order_relaxed);
		pthread_mutex_unlock(m);
	}
	return 0;
}

/* ---- what C++ asks of the C side ---- */

static pthread_mutex_t g_once = PTHREAD_MUTEX_INITIALIZER;
int __cxa_guard_acquire(_Atomic uint8_t *g);
void __cxa_guard_release(_Atomic uint8_t *g);
int __cxa_guard_acquire(_Atomic uint8_t *g)	/* one lock for all; a function's static data may need another function's */
{
	if (atomic_load_explicit(g, memory_order_acquire))
		return 0;
	as_again_lock(&g_once);
	if (!atomic_load_explicit(g, memory_order_relaxed))
		return 1;
	as_again_unlock(&g_once);
	return 0;
}
void __cxa_guard_release(_Atomic uint8_t *g)
{
	atomic_store_explicit(g, 1, memory_order_release);
	as_again_unlock(&g_once);
}

int __cxa_atexit(void (*f)(void *), void *arg, void *dso);
int __cxa_atexit(void (*f)(void *), void *arg, void *dso) { return (void)f, (void)arg, (void)dso, 0; }	/* the process ends with _exit */

struct dtor { void (*f)(void *); void *arg; struct dtor *next; };
static __thread struct dtor *t_dtors;
void _tlv_atexit(void (*f)(void *), void *arg);
void _tlv_atexit(void (*f)(void *), void *arg)
{
	struct dtor *d = malloc(sizeof *d);
	if (!d)
		st_die("out of memory for a thread's end", 0);
	*d = (struct dtor){ f, arg, t_dtors };
	t_dtors = d;
}
int __cxa_thread_atexit(void (*f)(void *), void *arg, void *dso);
int __cxa_thread_atexit(void (*f)(void *), void *arg, void *dso) { return (void)dso, _tlv_atexit(f, arg), 0; }

void as_thread_ends(void)
{
	for (struct dtor *d; (d = t_dtors);) {
		t_dtors = d->next;
		d->f(d->arg);
		free(d);
	}
}
void as_thread_exit(void *v);		/* run.c's pthread_exit */
void as_thread_exit(void *v)
{
	as_thread_ends();
	pthread_exit(v);
}

/* ---- fork ----
 * run.c has its own and the engine's locks. Here: the handlers of pthread_atfork, then the locks of this file, so that nothing they guard is half done in the child. */
static struct { void (*before)(void), (*parent)(void), (*child)(void); } g_at[4];
static int g_nat;
int pthread_atfork(void (*before)(void), void (*parent)(void), void (*child)(void))
{
	if (g_nat == 4)
		return ENOMEM;
	g_at[g_nat++] = (__typeof__(g_at[0])){ before, parent, child };
	return 0;
}

pid_t as_fork(void);			/* run.c's fork */
pid_t as_fork(void)
{
	for (int i = g_nat; i--;)
		if (g_at[i].before)
			g_at[i].before();
	as_again_lock(&g_once);
	pthread_mutex_lock(&g_heap);
	const pid_t p = fork();
	const int e = errno;
	if (p) {
		pthread_mutex_unlock(&g_heap);
		as_again_unlock(&g_once);
	} else {	/* the owner's name in them was this thread's port in the parent */
		g_heap = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
		g_once = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
	}
	for (int i = 0; i < g_nat; i++)
		if (p ? g_at[i].parent : g_at[i].child)
			(p ? g_at[i].parent : g_at[i].child)();
	errno = e;
	return p;
}
