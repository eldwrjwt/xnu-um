/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * inproc: process-shared locks, malloc on shared memory, and turning this program's data into shared memory. */
#include "runtime_int.h"
#include "inproc_arch.h"
#include <elf.h>
#include <errno.h>
#include <linux/futex.h>
#include <malloc.h>
#include <signal.h>
#include <ucontext.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static long fx(void *w, int op, uint32_t v) { return syscall(SYS_futex, w, op, v, NULL, NULL, 0); }
static void die(const char *m)
{
	(void)!write(2, "xnu-um inproc: ", 15);
	(void)!write(2, m, strlen(m));
	(void)!write(2, "\n", 1);
	_exit(134);
}

/* ---- mutex: 0 free, 1 held, 2 held with waiters. Uses the first word; the static initialiser is all zero ---- */
static void lk(_Atomic uint32_t *w)
{
	uint32_t c = 0;
	if (atomic_compare_exchange_strong_explicit(w, &c, 1, memory_order_acquire, memory_order_relaxed))
		return;
	for (int i = 0; i < 100; i++) {
		ia_pause();
		c = 0;
		if (atomic_compare_exchange_weak_explicit(w, &c, 1, memory_order_acquire, memory_order_relaxed))
			return;
	}
	while (atomic_exchange_explicit(w, 2, memory_order_acquire) != 0)
		fx(w, FUTEX_WAIT, 2);
}
static void unlk(_Atomic uint32_t *w)
{
	if (atomic_exchange_explicit(w, 0, memory_order_release) == 2)
		fx(w, FUTEX_WAKE, 1);
}
#define W(p) ((_Atomic uint32_t *)(void *)(p))
int um_sh_lock(pthread_mutex_t *m) { lk(W(m)); return 0; }
int um_sh_trylock(pthread_mutex_t *m)
{
	uint32_t c = 0;
	return atomic_compare_exchange_strong(W(m), &c, 1) ? 0 : EBUSY;
}
int um_sh_unlock(pthread_mutex_t *m) { unlk(W(m)); return 0; }
int um_sh_minit(pthread_mutex_t *m, const pthread_mutexattr_t *a) { (void)a; memset(m, 0, sizeof(*m)); return 0; }
int um_sh_mdestroy(pthread_mutex_t *m) { (void)m; return 0; }
/* ---- condition variable: a sequence number ---- */
int um_sh_cwait(pthread_cond_t *c, pthread_mutex_t *m)
{
	const uint32_t s = atomic_load(W(c));
	unlk(W(m));
	fx(c, FUTEX_WAIT, s);
	lk(W(m));
	return 0;
}
/* absolute time of CLOCK_REALTIME or CLOCK_MONOTONIC */
int um_sh_cclockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t k, const struct timespec *ts)
{
	const uint32_t s = atomic_load(W(c));
	unlk(W(m));
	const long r = syscall(SYS_futex, c, FUTEX_WAIT_BITSET | (k == CLOCK_REALTIME ? FUTEX_CLOCK_REALTIME : 0), s, ts, NULL, FUTEX_BITSET_MATCH_ANY);
	const int e = r < 0 ? errno : 0;
	lk(W(m));
	return e == ETIMEDOUT ? ETIMEDOUT : 0;
}
/* CLOCK_REALTIME is the default clock of a condition variable (no caller sets another) */
int um_sh_ctimedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *ts) { return um_sh_cclockwait(c, m, CLOCK_REALTIME, ts); }
int um_sh_csignal(pthread_cond_t *c) { atomic_fetch_add(W(c), 1); fx(c, FUTEX_WAKE, 1); return 0; }
int um_sh_cbroadcast(pthread_cond_t *c) { atomic_fetch_add(W(c), 1); fx(c, FUTEX_WAKE, INT32_MAX); return 0; }
int um_sh_cinit(pthread_cond_t *c, const pthread_condattr_t *a) { (void)a; memset(c, 0, sizeof(*c)); return 0; }
int um_sh_cdestroy(pthread_cond_t *c) { (void)c; return 0; }
/* ---- once: 0 not run, 1 running, 2 done ---- */
int um_sh_once(pthread_once_t *o, void (*fn)(void))
{
	uint32_t c = 0;
	if (atomic_load_explicit(W(o), memory_order_acquire) == 2)
		return 0;
	if (atomic_compare_exchange_strong(W(o), &c, 1)) {
		fn();
		atomic_store_explicit(W(o), 2, memory_order_release);
		fx(o, FUTEX_WAKE, INT32_MAX);
	} else {
		while (atomic_load_explicit(W(o), memory_order_acquire) != 2)
			fx(o, FUTEX_WAIT, 1);
	}
	return 0;
}

#undef fprintf
int um_sh_fprintf(FILE *f, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n;
	if (f == stderr) {                /* no stdio lock: unbuffered like stderr itself */
		char b[2048];
		n = vsnprintf(b, sizeof(b), fmt, ap);
		if (n > 0)
			(void)!write(2, b, n < (int)sizeof(b) ? (size_t)n : sizeof(b) - 1);
	} else {
		n = vfprintf(f, fmt, ap);
	}
	va_end(ap);
	return n;
}

/* ---- malloc: power-of-two and 3/2 classes from a bump region; big blocks give their pages back when freed ---- */
#define BIGB 65536u
struct hd { uint64_t cls; uint64_t off; };           /* 16 bytes before the block; off = distance to the raw block */
struct fr { struct fr *next; };
#define NCLS 72
static struct { _Atomic uint32_t lock; int fd; uint64_t next; struct fr *fl[NCLS]; } H = { .fd = -1 };
/* bytes in use by calling code (class sizes); the last entry takes the rest. Changed under H.lock */
#define NCALL 512
static struct { uint64_t pc, n, b; } g_call[NCALL + 1];
static uint64_t g_freeb;
static unsigned call_of(uint64_t pc)
{
	for (unsigned i = (unsigned)(pc * 0x9e3779b97f4a7c15ull >> 55), k = 0; k < 16; k++, i = (i + 1) % NCALL)
		if (g_call[i].pc == pc || !g_call[i].pc) {
			g_call[i].pc = pc;
			return i;
		}
	return NCALL;
}
static uint64_t csize(unsigned c) { return (c & 1) ? 3ull << (c / 2 + 4) : 1ull << (c / 2 + 5); }  /* 32 48 64 96 ... */
static unsigned cls_of(uint64_t n)
{
	unsigned c = 0;
	while (c < NCLS && csize(c) < n)
		c++;
	return c;
}
/* memlog.c (own use for the room): the shared heap's memfd, -1 before it exists */
int um_ip_heap_fd(void)
{
	return H.fd;
}
static void heap_init(void)
{
	H.fd = memfd_create("xnu-um-ipheap", 0);
	if (H.fd < 0 || ftruncate(H.fd, (off_t)IP_HEAPSZ) ||
	    mmap((void *)IP_HEAP, IP_HEAPSZ, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED_NOREPLACE, H.fd, 0) !=
	        (void *)IP_HEAP)
		die("cannot map the shared heap");
	H.next = IP_HEAP;
}
static void *raw_alloc(uint64_t n, unsigned *cp, uint64_t pc)     /* zeroed: *cp says nothing about contents of reused blocks */
{
	const unsigned c = cls_of(n);
	if (c >= NCLS || csize(c) > IP_HEAPSZ)
		return NULL;
	lk(&H.lock);
	if (H.fd < 0)
		heap_init();
	struct fr *p = H.fl[c];
	if (p) {
		H.fl[c] = p->next;
		g_freeb -= csize(c);
	} else {
		const uint64_t sz = csize(c), al = sz >= 4096 ? 4096 : 16, a = (H.next + al - 1) & ~(al - 1);
		if (a + sz <= IP_HEAP + IP_HEAPSZ) {
			p = (struct fr *)a;
			H.next = a + sz;
		}
	}
	if (p) {
		const unsigned k = call_of(pc);
		g_call[k].n++;
		g_call[k].b += csize(c);
		*cp = c | k << 8;
	}
	unlk(&H.lock);
	return p;
}
static void *al_alloc(uint64_t al, uint64_t n, uint64_t pc)
{
	unsigned c = 0;
	if (al < 16)
		al = 16;
	if (n > IP_HEAPSZ) {
		errno = ENOMEM;
		return NULL;
	}
	uint8_t *r = raw_alloc(n + sizeof(struct hd) + (al > 16 ? al : 0), &c, pc);
	if (!r) {
		errno = ENOMEM;
		return NULL;
	}
	uint8_t *u = (uint8_t *)(((uintptr_t)r + sizeof(struct hd) + al - 1) & ~(uintptr_t)(al - 1));
	((struct hd *)(void *)u)[-1] = (struct hd){ c, (uint64_t)(u - r) };
	return u;
}
#define PC ((uint64_t)(uintptr_t)__builtin_return_address(0))
void *malloc(size_t n) { return al_alloc(16, n, PC); }
void free(void *u)
{
	if (!u)
		return;
	const int e = errno;
	struct hd h = ((struct hd *)u)[-1];
	uint8_t *r = (uint8_t *)u - h.off;
	const unsigned k = (unsigned)(h.cls >> 8);
	h.cls &= 255;
	if ((uint64_t)(uintptr_t)r < IP_HEAP || h.cls >= NCLS || k > NCALL)
		die("free: bad pointer");
	if (csize((unsigned)h.cls) >= BIGB)
		if (madvise(r, csize((unsigned)h.cls), MADV_REMOVE))
			memset(r, 0, csize((unsigned)h.cls));          /* calloc counts on it */
	lk(&H.lock);
	g_call[k].n--;
	g_call[k].b -= csize((unsigned)h.cls);
	g_freeb += csize((unsigned)h.cls);
	((struct fr *)(void *)r)->next = H.fl[h.cls];
	H.fl[h.cls] = (struct fr *)(void *)r;
	unlk(&H.lock);
	errno = e;
}
void *calloc(size_t a, size_t b)
{
	size_t n;
	if (__builtin_mul_overflow(a, b, &n)) {
		errno = ENOMEM;
		return NULL;
	}
	void *p = al_alloc(16, n, PC);
	if (!p)
		return NULL;
	/* a big block is fresh or was given back when freed: only the page with the list link and the header was written */
	const uint64_t c = csize((unsigned)((struct hd *)p)[-1].cls & 255);
	return memset(p, 0, c >= BIGB && n > 4096 ? 4096 : n);
}
static size_t usable(void *u) { const struct hd h = ((struct hd *)u)[-1]; return csize((unsigned)h.cls & 255) - h.off; }
void *realloc(void *u, size_t n)
{
	if (!u)
		return al_alloc(16, n, PC);
	const size_t o = usable(u);
	if (n <= o && n >= o / 4)
		return u;
	void *p = al_alloc(16, n, PC);
	if (p) {
		memcpy(p, u, n < o ? n : o);
		free(u);
	}
	return p;
}
void *memalign(size_t al, size_t n) { return al_alloc(al, n, PC); }
void *aligned_alloc(size_t al, size_t n) { return al_alloc(al, n, PC); }
int posix_memalign(void **o, size_t al, size_t n) { void *p = al_alloc(al, n, PC); if (!p) return ENOMEM; *o = p; return 0; }
void *valloc(size_t n) { return al_alloc(4096, n, PC); }
size_t malloc_usable_size(void *u) { return u ? usable(u) : 0; }

/* the callers with most bytes in use */
void um_ip_heap_stats(void)
{
	char b[1200];
	int o = 0;
	uint64_t last = UINT64_MAX, all = 0;
	for (unsigned i = 0; i <= NCALL; i++)
		all += g_call[i].b;
	for (int t = 0; t < 24 && o < (int)sizeof(b) - 64; t++) {
		unsigned m = NCALL + 1;
		for (unsigned i = 0; i <= NCALL; i++)
			if (g_call[i].b && g_call[i].b < last && (m > NCALL || g_call[i].b > g_call[m].b))
				m = i;
		if (m > NCALL)
			break;
		last = g_call[m].b;
		o += snprintf(b + o, sizeof(b) - (size_t)o, " %llx:%llu/%lluK", (unsigned long long)(g_call[m].pc - IP_HOST), (unsigned long long)g_call[m].n,
		              (unsigned long long)last >> 10);
	}
	um_log("inproc: heap: in use %llu KiB, free lists %llu KiB; by caller%s", (unsigned long long)all >> 10, (unsigned long long)g_freeb >> 10, o ? b : "");
}

/* ---- this program's data becomes shared memory ---- */
int um_ip_on;
/*
 * Pointers into [lo, hi) in [a, b), which memfd fd maps from base at offset 0, move by d. Only pages that exist:
 * reading a hole of a shared file allocates it, and nearly all of our bss is holes. The memfd says which exist
 * (SEEK_DATA counts resident and swapped-out pages; mincore would call a swapped-out page absent and leave its
 * pointers unchanged).
 */
static void shift_ptrs(int fd, uint64_t base, uint64_t a, uint64_t b, uint64_t lo, uint64_t hi, int64_t d)
{
	for (uint64_t at = a; at < b;) {
		const off_t s = lseek(fd, (off_t)(at - base), SEEK_DATA);
		if (s < 0 && errno == ENXIO)
			return;
		const off_t h = s < 0 ? -1 : lseek(fd, s, SEEK_HOLE);
		if (s < 0 || h < 0)
			die("seek on the host's data failed");
		if (base + (uint64_t)s >= b)
			return;
		const uint64_t ds = base + (uint64_t)s, dh = base + (uint64_t)h, x = ds > at ? ds : at, e = dh < b ? dh : b;
		for (uint64_t *q = (uint64_t *)(uintptr_t)((x + 7) & ~7ull); (uint64_t)(uintptr_t)(q + 1) <= e; q++)
			if (*q >= lo && *q < hi)
				*q += (uint64_t)d;
		at = e > at ? e : b;
	}
}
static void move_vdso(const int *dfd)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[512];
	uint64_t lo = 0, hi = 0, v = getauxval(AT_SYSINFO_EHDR);
	while (f && fgets(l, sizeof(l), f)) {
		unsigned long long a, b;
		if ((strstr(l, "[vvar") || strstr(l, "[vdso]")) && sscanf(l, "%llx-%llx", &a, &b) == 2) {
			/* one mapping at a time, same distances */
			if (!lo)
				lo = a;
			hi = b;
		}
	}
	if (f)
		rewind(f);
	if (!lo || !v || hi - lo > 0x100000)
		die("vdso not found");
	while (f && fgets(l, sizeof(l), f)) {
		unsigned long long a, b;
		if ((strstr(l, "[vvar") || strstr(l, "[vdso]")) && sscanf(l, "%llx-%llx", &a, &b) == 2 &&
		    mremap((void *)(uintptr_t)a, b - a, b - a, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)(uintptr_t)(IP_VDSO + (a - lo))) == MAP_FAILED)
			die("vdso: mremap failed");
	}
	if (f)
		fclose(f);
	/* every pointer libc keeps into the old place: its vdso link map, _dl_vdso_*, resolved time()/gettimeofday() */
	const int64_t d = (int64_t)IP_VDSO - (int64_t)lo;
	const Elf64_Phdr *ph = (const Elf64_Phdr *)getauxval(AT_PHDR);
	for (unsigned i = 0; i < (unsigned)getauxval(AT_PHNUM); i++)
		if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_W))
			shift_ptrs(dfd[i], (IP_HOST + ph[i].p_vaddr) & ~4095ull, IP_HOST + ph[i].p_vaddr,
			           IP_HOST + ph[i].p_vaddr + ph[i].p_memsz, lo, hi, d);
	shift_ptrs(H.fd, IP_HEAP, IP_HEAP, H.next, lo, hi, d);
	char **e = environ;
	while (*e)
		e++;
	for (Elf64_auxv_t *av = (Elf64_auxv_t *)(void *)(e + 1); av->a_type != AT_NULL; av++)
		if (av->a_type == AT_SYSINFO_EHDR)
			av->a_un.a_val += (uint64_t)d;
}

/* faults before crash.c has its handlers: print where, then die */
static void early_segv(int sig, siginfo_t *si, void *u)
{
	const uint64_t v[2] = { um_arch_uc_pc(u), (uint64_t)(uintptr_t)si->si_addr };
	char b[80] = "xnu-um inproc: early fault pc ";
	size_t k = strlen(b);
	for (int j = 0; j < 2; j++) {
		for (int i = 60; i >= 0; i -= 4)
			b[k++] = "0123456789abcdef"[(v[j] >> i) & 15];
		b[k++] = j ? '\n' : ' ';
	}
	(void)!write(2, b, k);
	_exit(128 + sig);
}

void um_ip_share_self(int argc, char ***argvp)
{
	{
		static char st[16384];
		stack_t ss = { .ss_sp = st, .ss_size = sizeof(st) };
		struct sigaction sa = { .sa_sigaction = early_segv, .sa_flags = SA_SIGINFO | SA_ONSTACK };
		sigaltstack(&ss, NULL);
		sigaction(SIGSEGV, &sa, NULL);
		sigaction(SIGBUS, &sa, NULL);
	}
	const Elf64_Phdr *ph = (const Elf64_Phdr *)getauxval(AT_PHDR);
	const unsigned n = (unsigned)getauxval(AT_PHNUM);
	const char *e = getenv("XNU_UM_INPROC");
	um_ip_on = e && *e == '1';
	int dfd[64];   /* the memfd of each writable segment, until move_vdso has looked at it */
	if (n > 64)
		die("the host program has too many segments");
	for (unsigned i = 0; i < n; i++) {
		dfd[i] = -1;
		if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_W))
			continue;
		const uint64_t v = IP_HOST + ph[i].p_vaddr, a = v & ~4095ull, b = (v + ph[i].p_memsz + 4095) & ~4095ull;
		if ((uint64_t)(uintptr_t)ph != IP_HOST + (uint64_t)((const uint8_t *)ph - (const uint8_t *)IP_HOST) || b > IP_VDSO || !ph[0].p_memsz)
			die("the host program is not linked at its fixed address");
		int fd = memfd_create("xnu-um-ipdata", 0);
		if (fd < 0 || ftruncate(fd, (off_t)(b - a)))
			die("memfd for data failed");
		/* skip zero pages: bss stays sparse */
		for (uint64_t p = a; p < b; p += 4096) {
			const uint64_t *q = (const uint64_t *)p;
			unsigned k = 0;
			while (k < 512 && !q[k])
				k++;
			if (k < 512 && pwrite(fd, q, 4096, (off_t)(p - a)) != 4096)
				die("copying data failed");
		}
		if (mmap((void *)a, b - a, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != (void *)a)
			die("mapping data failed");
		dfd[i] = fd;
	}
	move_vdso(dfd);
	for (unsigned i = 0; i < n; i++)
		if (dfd[i] >= 0)
			close(dfd[i]);
	char **av = malloc(sizeof(char *) * ((size_t)argc + 1));
	for (int i = 0; i < argc; i++)
		av[i] = strdup((*argvp)[i]);
	av[argc] = NULL;
	*argvp = av;
	size_t ne = 0;
	while (environ[ne])
		ne++;
	char **ev = malloc(sizeof(char *) * (ne + 1));
	for (size_t i = 0; i < ne; i++)
		ev[i] = strdup(environ[i]);
	ev[ne] = NULL;
	environ = ev;
}

/* the rest of malloc.o's interface: without these the linker pulls in glibc's own allocator */
int malloc_trim(size_t p) { (void)p; return 0; }
int mallopt(int a, int b) { (void)a; (void)b; return 1; }
struct mallinfo2 mallinfo2(void) { return (struct mallinfo2){ .arena = H.next - IP_HEAP }; }
void *__libc_memalign(size_t al, size_t n);
void *__libc_memalign(size_t al, size_t n) { return al_alloc(al, n, PC); }
/* build: -fno-builtin */
