/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
/* memlog.so (LD_PRELOAD, tests only): what the private memory of a program is made of when it is largest, and at its end.
 * Counts are exact: smaps_rollup walks the page tables. Asked before every free, realloc or unmapping of 4 KiB or more, after every mapping, at every
 * 64th other call, and at the end. At a new maximum (and at the end): the whole of smaps, and all live allocations by caller. Its own tables are
 * MAP_SHARED pages of a file, so they are not private memory. MEMLOG=FILE.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

extern void *__libc_malloc(size_t), *__libc_calloc(size_t, size_t), *__libc_realloc(void *, size_t), *__libc_memalign(size_t, size_t);
extern void __libc_free(void *);

#define NLIVE (1u << 20)
#define NMAP 8192
#define TEXT (4u << 20)
struct shared {
	struct live { uint64_t p, who; uint32_t size, usable; } live[NLIVE];	/* open addressing; p 1: was used */
	struct map { uint64_t at, len, who; } map[NMAP];
	uint32_t nmap;
	uint64_t calls, asked, most, status_most, dropped;
	char text[TEXT], peak[TEXT], end[TEXT];
};
static struct shared *g;
static int g_fd = -1, g_pid;
static char g_out[256];
static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_in __attribute__((tls_model("initial-exec")));
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static int (*real_munmap)(void *, size_t);

static size_t slurp(const char *path, char *to, size_t room)
{
	size_t n = 0;
	int f = syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
	if (f < 0)
		return 0;
	for (ssize_t k; n < room - 1 && (k = syscall(SYS_read, f, to + n, room - 1 - n)) > 0;)
		n += (size_t)k;
	syscall(SYS_close, f);
	to[n] = 0;
	return n;
}

static uint64_t field(const char *text, const char *name)
{
	const char *p = strstr(text, name);
	return p ? strtoull(p + strlen(name), NULL, 10) : 0;
}

/* which pages of the code memory (the mappings with rwxp) are there: P first last, in pages from its start */
static void pages(char *to, size_t *n)
{
	static uint64_t e[32768];
	const size_t end = *n;
	int f = syscall(SYS_openat, AT_FDCWD, "/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	for (const char *l = to; f >= 0 && l && l < to + end; l = strchr(l, '\n'), l = l ? l + 1 : l) {
		unsigned long long a, b;
		char mode[8];
		if (sscanf(l, "%llx-%llx %7s", &a, &b, mode) != 3 || strcmp(mode, "rwxp") || (b - a) / 4096 > 32768)
			continue;
		const ssize_t k = pread(f, e, (b - a) / 512, (off_t)(a / 512));
		for (ssize_t i = 0, from = -1; i <= k / 8; i++) {
			const int there = i < k / 8 && e[i] >> 63;
			if (there && from < 0)
				from = i;
			if (!there && from >= 0) {
				*n += (size_t)snprintf(to + *n, TEXT - *n, "P %llx %zd %zd\n", a, from, i - 1);
				from = -1;
			}
		}
	}
	if (f >= 0)
		syscall(SYS_close, f);
}

/* a new text in `to`: figures, smaps, live allocations, mappings with their callers */
static void snapshot(char *to, const char *why, uint64_t anon, uint64_t status)
{
	size_t n = (size_t)snprintf(to, TEXT, "SNAP %s anon %llu KiB, status RssAnon %llu KiB, call %llu\n", why, (unsigned long long)anon, (unsigned long long)status, (unsigned long long)g->calls);
	n += slurp("/proc/self/smaps", to + n, TEXT / 2);
	pages(to, &n);
	for (uint32_t i = 0; i < NLIVE && n < TEXT - 200; i++)
		if (g->live[i].p > 1)
			n += (size_t)snprintf(to + n, TEXT - n, "L %llx %u %u %llx\n", (unsigned long long)g->live[i].p, g->live[i].size, g->live[i].usable, (unsigned long long)g->live[i].who);
	for (uint32_t i = 0; i < g->nmap && n < TEXT - 200; i++)
		n += (size_t)snprintf(to + n, TEXT - n, "M %llx %llx %llx\n", (unsigned long long)g->map[i].at, (unsigned long long)g->map[i].len, (unsigned long long)g->map[i].who);
	if (n >= TEXT - 200)
		g->dropped++;
}

static void ask(const char *why, int last)
{
	static char b[4096];
	slurp("/proc/self/smaps_rollup", b, sizeof b);
	const uint64_t anon = field(b, "\nAnonymous:");
	slurp("/proc/self/status", b, sizeof b);
	const uint64_t status = field(b, "\nRssAnon:");
	g->asked++;
	if (status > g->status_most)
		g->status_most = status;
	if (anon > g->most) {
		g->most = anon;
		snapshot(g->peak, why, anon, status);
	}
	if (last)
		snapshot(g->end, "end", anon, status);
}

static int enter(void)
{
	if (!g || t_in || getpid() != g_pid)
		return 0;
	t_in = 1;
	pthread_mutex_lock(&g_m);
	return 1;
}
static void leave(void) { pthread_mutex_unlock(&g_m); t_in = 0; }

static uint32_t slot(uint64_t p) { return (uint32_t)((p >> 4) * 0x9E3779B97F4A7C15ull >> 44) & (NLIVE - 1); }
static void put(void *q, size_t size, void *who)
{
	uint32_t i = slot((uint64_t)q);
	for (uint32_t k = 0; k < NLIVE; k++, i = (i + 1) & (NLIVE - 1))
		if (g->live[i].p <= 1) {
			g->live[i] = (struct live){ (uint64_t)q, (uint64_t)who, (uint32_t)size, (uint32_t)malloc_usable_size(q) };
			return;
		}
	g->dropped++;
}
static uint32_t take(void *q)
{
	uint32_t i = slot((uint64_t)q);
	for (uint32_t k = 0; k < NLIVE && g->live[i].p; k++, i = (i + 1) & (NLIVE - 1))
		if (g->live[i].p == (uint64_t)q) {
			g->live[i].p = 1;
			return g->live[i].usable;
		}
	return 0;
}
static uint32_t size_of(void *q)
{
	uint32_t i = slot((uint64_t)q);
	for (uint32_t k = 0; k < NLIVE && g->live[i].p; k++, i = (i + 1) & (NLIVE - 1))
		if (g->live[i].p == (uint64_t)q)
			return g->live[i].usable;
	return 0;
}

static void *made(void *q, size_t size, void *who)
{
	if (q && enter()) {
		put(q, size, who);
		if (++g->calls % 64 == 0)
			ask("call", 0);
		leave();
	}
	return q;
}
static void gone(void *q)
{
	if (q && enter()) {
		if (++g->calls % 64 == 0 || size_of(q) >= 4096)
			ask("before a free", 0);
		take(q);
		leave();
	}
}
#define WHO __builtin_return_address(0)
void *malloc(size_t n) { return made(__libc_malloc(n), n, WHO); }
void *calloc(size_t a, size_t b) { return made(__libc_calloc(a, b), a * b, WHO); }
void *realloc(void *p, size_t n) { gone(p); return made(__libc_realloc(p, n), n, WHO); }
void free(void *p) { gone(p); __libc_free(p); }
void *memalign(size_t a, size_t n) { return made(__libc_memalign(a, n), n, WHO); }
void *aligned_alloc(size_t a, size_t n) { return made(__libc_memalign(a, n), n, WHO); }
int posix_memalign(void **p, size_t a, size_t n) { *p = made(__libc_memalign(a, n), n, WHO); return *p ? 0 : ENOMEM; }
/* C++: only for the caller's name; a failure ends the test */
static void *cxx(size_t n, void *who) { void *q = __libc_malloc(n ? n : 1); if (!q) abort(); return made(q, n, who); }
static void *cxxa(size_t n, size_t a, void *who) { void *q = __libc_memalign(a, n ? n : 1); if (!q) abort(); return made(q, n, who); }
void *_Znwm(size_t n) { return cxx(n, WHO); }
void *_Znam(size_t n) { return cxx(n, WHO); }
void *_ZnwmRKSt9nothrow_t(size_t n, const void *x) { (void)x; return cxx(n, WHO); }
void *_ZnamRKSt9nothrow_t(size_t n, const void *x) { (void)x; return cxx(n, WHO); }
void *_ZnwmSt11align_val_t(size_t n, size_t a) { return cxxa(n, a, WHO); }
void *_ZnamSt11align_val_t(size_t n, size_t a) { return cxxa(n, a, WHO); }
void _ZdlPv(void *p) { free(p); }
void _ZdaPv(void *p) { free(p); }
void _ZdlPvm(void *p, size_t n) { (void)n; free(p); }
void _ZdaPvm(void *p, size_t n) { (void)n; free(p); }
void _ZdlPvSt11align_val_t(void *p, size_t a) { (void)a; free(p); }
void _ZdlPvmSt11align_val_t(void *p, size_t n, size_t a) { (void)n; (void)a; free(p); }

void *mmap(void *at, size_t n, int prot, int flags, int f, off_t off)
{
	if (!real_mmap)
		real_mmap = dlsym(RTLD_NEXT, "mmap");
	void *q = real_mmap(at, n, prot, flags, f, off);
	const int e = errno;
	if (q != MAP_FAILED && enter()) {
		if (g->nmap < NMAP)
			g->map[g->nmap++] = (struct map){ (uint64_t)q, n, (uint64_t)WHO };
		else
			g->dropped++;
		ask("after a mapping", 0);
		leave();
	}
	errno = e;
	return q;
}
void *mmap64(void *at, size_t n, int prot, int flags, int f, off_t off) __attribute__((alias("mmap")));
int munmap(void *at, size_t n)
{
	if (!real_munmap)
		real_munmap = dlsym(RTLD_NEXT, "munmap");
	if (enter()) {
		ask("before an unmapping", 0);
		leave();
	}
	return real_munmap(at, n);
}

static void finish(void)
{
	if (!enter())
		return;
	ask("end", 1);
	int f = syscall(SYS_openat, AT_FDCWD, g_out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	dprintf(f, "TOTAL calls %llu, asked %llu, largest exact count seen %llu KiB, largest status RssAnon %llu KiB, dropped %llu\n", (unsigned long long)g->calls, (unsigned long long)g->asked,
		(unsigned long long)g->most, (unsigned long long)g->status_most, (unsigned long long)g->dropped);
	dprintf(f, "%s", g->peak);
	dprintf(f, "%s", g->end);
	dprintf(f, "DONE\n");
	syscall(SYS_close, f);
	g_pid = 0;	/* once */
	leave();
}
void _exit(int c)
{
	finish();
	syscall(SYS_exit_group, c);
	__builtin_unreachable();
}
void _Exit(int c) { _exit(c); }
__attribute__((destructor)) static void at_exit(void) { finish(); }

__attribute__((constructor)) static void start(void)
{
	const char *out = getenv("MEMLOG");
	char path[300];
	if (!out || strlen(out) > 240)
		return;
	strcpy(g_out, out);
	unsetenv("MEMLOG");
	unsetenv("LD_PRELOAD");
	snprintf(path, sizeof path, "/tmp/memlog.tab");
	g_fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (g_fd < 0 || ftruncate(g_fd, sizeof *g))
		return;
	real_mmap = dlsym(RTLD_NEXT, "mmap");
	real_munmap = dlsym(RTLD_NEXT, "munmap");
	struct shared *s = real_mmap(NULL, sizeof *g, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, 0);
	if (s == MAP_FAILED)
		return;
	close(g_fd);
	g_pid = getpid();
	g = s;
}
