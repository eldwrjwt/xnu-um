/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * os.h on Linux, the part that is used where each instruction counts. */
#include <dirent.h>
#include <errno.h>
#include <linux/futex.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
/* For um_ip_on alone, and nothing else of an engine: in fast mode the words lie in memory that several processes share,
   and only a shared futex finds a sleeper in another process. Otherwise a private one, which needs no page lookup. */
#include "inproc.h"
#include "um_falloc.h"

_Static_assert(OS_READ == PROT_READ && OS_WRITE == PROT_WRITE && OS_EXEC == PROT_EXEC, "passed on as they are");
#define OS_NOTHING (MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE)

OS_HERE uint64_t os_page_size(void) { return (uint64_t)sysconf(_SC_PAGESIZE); }

OS_HERE void os_area_drop(void *area, uint64_t size) { munmap(area, size); }
OS_HERE int os_area_take(void *at, uint64_t size, uint64_t align, bool exact, void **area)
{
	const uint64_t page = os_page_size();
	*area = NULL;
	if (align < page)
		align = page;
	if (exact || (at && !((uintptr_t)at & (align - 1)))) {
		void *p = mmap(at, size, PROT_NONE, OS_NOTHING | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != MAP_FAILED && (p == at || !exact)) {
			*area = p;
			return 0;
		}
		if (p != MAP_FAILED)               /* Linux before 4.17 takes the address as a wish */
			munmap(p, size);
		if (exact)
			return p == MAP_FAILED ? errno : EEXIST;
	}
	const uint64_t total = align > page ? size + align : size;
	uint8_t *p = mmap(at, total, PROT_NONE, OS_NOTHING, -1, 0);
	if (p == MAP_FAILED)
		return errno;
	uint8_t *a = p;
	if (total > size) {
		a = (uint8_t *)(((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1));
		if (a > p)
			munmap(p, (size_t)(a - p));
		if (p + total > a + size)
			munmap(a + size, (size_t)(p + total - (a + size)));
	}
	*area = a;
	return 0;
}

OS_HERE void os_ram_drop(os_ram_t ram) { close(ram); }
OS_HERE int os_ram_make(const char *name, uint64_t size, os_ram_t *ram)
{
	/* not CLOEXEC: the processes of guest programs map it. Sealed against shrinking, as udmabuf wants it; never against
	   growing or writing, and holes may be punched */
	const int fd = memfd_create(name, MFD_ALLOW_SEALING);
	if (fd >= 0 && !ftruncate(fd, (off_t)size) && !fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		*ram = fd;
		return 0;
	}
	const int e = errno;
	if (fd >= 0)
		close(fd);
	return e;
}
OS_HERE int os_ram_show(void *at, uint64_t size, int prot, os_ram_t ram, uint64_t off)
{
	return mmap(at, size, prot, MAP_SHARED | MAP_FIXED, ram, (off_t)off) == MAP_FAILED ? errno : 0;
}
OS_HERE int os_ram_show_pages(void *at, uint64_t size, int prot, os_ram_t ram, uint64_t off)
{
	return os_ram_show(at, size, prot, ram, off);
}
OS_HERE int os_ram_give_back(os_ram_t ram, uint64_t off, uint64_t size) { return um_fpunch(ram, off, size); }
OS_HERE int os_ram_used(os_ram_t ram, uint64_t *bytes)
{
	*bytes = 0;
	struct stat st;
	if (fstat(ram, &st))
		return errno;
	*bytes = (uint64_t)st.st_blocks * 512;
	return 0;
}

OS_HERE int os_zeros(void *at, uint64_t size, int prot)
{
	return mmap(at, size, prot, OS_NOTHING | MAP_FIXED, -1, 0) == MAP_FAILED ? errno : 0;
}
OS_HERE int os_empty(void *at, uint64_t size) { return os_zeros(at, size, PROT_NONE); }
OS_HERE int os_protect(void *at, uint64_t size, int prot) { return mprotect(at, size, prot) ? errno : 0; }
OS_HERE int os_resident(const void *at, uint64_t pages, uint8_t *yes)
{
	return mincore((void *)(uintptr_t)at, pages * os_page_size(), yes) ? errno : 0;
}
OS_HERE uint64_t os_memory_limit(void)     /* cgroup v2 */
{
	FILE *f = fopen("/sys/fs/cgroup/memory.max", "re");
	char b[32] = "";
	if (!f)
		return 0;
	if (!fgets(b, sizeof(b), f))
		b[0] = 0;
	fclose(f);
	return b[0] >= '0' && b[0] <= '9' ? strtoull(b, NULL, 10) : 0;
}
OS_HERE void os_malloc_trim(void) { malloc_trim(0); }
OS_HERE int os_undumped(void *at, uint64_t size) { return madvise(at, size, MADV_DONTDUMP) ? errno : 0; }

OS_HERE void os_file_close(os_file_t f) { close(f); }
OS_HERE int os_file_open(const char *path, os_file_t *f)
{
	*f = open(path, O_RDONLY | O_CLOEXEC);
	return *f < 0 ? errno : 0;
}
OS_HERE int os_file_size(os_file_t f, uint64_t *size)
{
	struct stat st;
	*size = 0;
	if (fstat(f, &st))
		return errno;
	*size = (uint64_t)st.st_size;
	return 0;
}
OS_HERE int os_file_show(void *at, uint64_t size, int prot, os_file_t f, uint64_t off, bool own)
{
	return mmap(at, size, prot, (own ? MAP_PRIVATE : MAP_SHARED) | MAP_FIXED, f, (off_t)off) == MAP_FAILED ? errno : 0;
}
OS_HERE int os_file_view(os_file_t f, uint64_t size, const void **p)
{
	void *m = mmap(NULL, size, PROT_READ, MAP_PRIVATE, f, 0);
	*p = m == MAP_FAILED ? NULL : m;
	return *p ? 0 : errno;
}
OS_HERE void os_file_view_end(const void *p, uint64_t size) { munmap((void *)(uintptr_t)p, size); }
OS_HERE void os_file_view_idle(const void *p, uint64_t size)
{
	/* only the references of this process go; clean pages stay in the page cache and come back when touched */
	const uintptr_t page = os_page_size(), at = (uintptr_t)p, lo = at & ~(page - 1);
	madvise((void *)lo, (at + size - lo + page - 1) & ~(page - 1), MADV_DONTNEED);
}
OS_HERE enum os_kind os_kind_of(const char *path)
{
	struct stat st;
	if (stat(path, &st))
		return OS_NOT_THERE;
	return S_ISREG(st.st_mode) ? OS_FILE : S_ISDIR(st.st_mode) ? OS_FOLDER : OS_OTHER;
}
OS_HERE int os_folder_each(const char *path, void (*fn)(void *arg, const char *name), void *arg)
{
	DIR *d = opendir(path);
	if (!d)
		return errno;
	for (const struct dirent *e; (e = readdir(d));)
		fn(arg, e->d_name);
	closedir(d);
	return 0;
}

OS_HERE void os_say(const void *b, uint64_t n) { (void)!write(2, b, n); }
OS_HERE int64_t os_console_write(const void *b, uint64_t n)
{
	const ssize_t w = write(1, b, n);
	return w >= 0 ? w : errno == EINTR || errno == EAGAIN ? 0 : -errno;
}
OS_HERE bool os_console_ready(void)
{
	struct pollfd p = { .fd = 0, .events = POLLIN };
	return poll(&p, 1, 0) > 0 && p.revents & POLLIN;
}
OS_HERE int64_t os_console_read(void *b, uint64_t n)
{
	const ssize_t r = read(0, b, n);
	return r >= 0 ? r : errno == EINTR || errno == EAGAIN ? 0 : -errno;
}
OS_HERE bool os_console_size(uint32_t *columns, uint32_t *rows)
{
	struct winsize ws;
	if ((ioctl(0, TIOCGWINSZ, &ws) && ioctl(1, TIOCGWINSZ, &ws)) || !ws.ws_row || !ws.ws_col)
		return false;
	*columns = ws.ws_col;
	*rows = ws.ws_row;
	return true;
}

static long os_futex(volatile uint32_t *word, int op, uint32_t v, const struct timespec *ts)
{
	if (!um_ip_on)
		op |= FUTEX_PRIVATE_FLAG;
	return syscall(SYS_futex, (uint32_t *)(uintptr_t)word, op, v, ts, NULL, 0);
}

static inline uint64_t os_clock(clockid_t c)
{
	struct timespec ts;
	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
OS_HERE uint64_t os_now_ns(void) { return os_clock(CLOCK_MONOTONIC); }
OS_HERE uint64_t os_wall_ns(void) { return os_clock(CLOCK_REALTIME); }
OS_HERE uint64_t os_thread_cpu_ns(void) { return os_clock(CLOCK_THREAD_CPUTIME_ID); }

OS_HERE enum os_parked os_park(volatile uint32_t *word, uint32_t value, uint64_t until)
{
	struct timespec ts, *tp = NULL;
	if (until != UINT64_MAX) {
		uint64_t now = os_now_ns();
		if (until <= now)
			return OS_LATE;
		uint64_t d = until - now;
		ts.tv_sec = (time_t)(d / 1000000000ull);
		ts.tv_nsec = (long)(d % 1000000000ull);
		tp = &ts;
	}
	if (!os_futex(word, FUTEX_WAIT, value, tp))
		return OS_WOKEN;
	return errno == ETIMEDOUT ? OS_LATE : errno == EAGAIN ? OS_DIFFERED : OS_WOKEN;
}

OS_HERE int os_wake(volatile uint32_t *word, uint32_t n)
{
	return (int)os_futex(word, FUTEX_WAKE, n > INT32_MAX ? INT32_MAX : n, NULL);
}

OS_HERE void os_park_exact(uint64_t ns) { prctl(PR_SET_TIMERSLACK, (unsigned long)ns, 0, 0, 0); }
OS_HERE void os_yield(void) { (void)sched_yield(); }

OS_HERE void os_sleep_ns(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
	while (nanosleep(&ts, &ts))
		;
}

/* ---------------- interrupted threads: a signal handler's ucontext_t ---------------- */
#if defined(__x86_64__)
/* os_regs has the order of Linux' own record, so that it is one copy */
_Static_assert(sizeof(struct os_regs) == 18 * sizeof(greg_t) && REG_R8 == 0 && REG_RDI == 8 && REG_RBP == 10 &&
               REG_RDX == 12 && REG_RCX == 14 && REG_RSP == 15 && REG_RIP == 16 && REG_EFL == 17, "one copy");
OS_HERE void os_context_get(const os_context *c, struct os_regs *r)
{
	memcpy(r, ((const ucontext_t *)(const void *)c)->uc_mcontext.gregs, sizeof(*r));
}
OS_HERE void os_context_set(os_context *c, const struct os_regs *r)
{
	memcpy(((ucontext_t *)(void *)c)->uc_mcontext.gregs, r, sizeof(*r));
}
#endif

/* For core/crash.c too, which has the signals in the host program. false: a signal that is none of the four kinds.
   arm64: access stays OS_READ, arch.c knows more. */
OS_HERE bool os_fault_of(int sig, const siginfo_t *si, const void *uc, struct os_fault *f)
{
	*f = (struct os_fault){ .access = OS_READ, .addr = ~0ull };
	switch (sig) {
	case SIGSEGV:
	case SIGBUS:
		f->kind = OS_FAULT_MEMORY;
		if (si->si_code != SI_KERNEL)
			f->addr = (uint64_t)(uintptr_t)si->si_addr;
#if defined(__x86_64__)
		/* the page fault's error code: bit 1 a write, bit 4 an instruction fetch */
		const uint64_t err = (uint64_t)((const ucontext_t *)uc)->uc_mcontext.gregs[REG_ERR];
		f->access = err & 0x10 ? OS_EXEC : err & 2 ? OS_WRITE : OS_READ;
#else
		(void)uc;
#endif
		return true;
	case SIGILL:
		f->kind = OS_FAULT_ILLEGAL;
		return true;
	case SIGTRAP:
		f->kind = OS_FAULT_BREAK;
		return si->si_code == SI_KERNEL || si->si_code == TRAP_BRKPT;
	case SIGFPE:
		f->kind = OS_FAULT_DIVIDE;
		return true;
	}
	return false;
}
static __attribute__((unused)) bool (*os_fault_fn)(os_context *, const struct os_fault *);
OS_HERE void os_fault_signal(int sig, siginfo_t *si, void *uc)
{
	const int e = errno;
	struct os_fault f;
	if (!os_fault_of(sig, si, uc, &f) || !os_fault_fn(uc, &f))
		signal(sig, SIG_DFL);              /* the instruction faults once more */
	errno = e;
}
OS_HERE int os_on_fault(bool (*fn)(os_context *, const struct os_fault *))
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };
	struct sigaction sa = { .sa_sigaction = os_fault_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER };
	os_fault_fn = fn;
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		if (sigaction(sigs[i], &sa, NULL))
			return errno;
	return 0;
}

/* Kicks: a realtime signal. core/runtime.h um_sig_irq names it for the thread setup, which blocks it where no kick may
   come, and for the arm64 engine. */
#define OS_KICK_SIGNAL (SIGRTMIN + 2)
static __attribute__((unused)) void (*os_kick_fn)(os_context *);
__attribute__((common)) int os_pid;            /* glibc asks the kernel for it each time. common: one for all files */
OS_HERE void os_pid_now(void) { __atomic_store_n(&os_pid, (int)getpid(), __ATOMIC_RELAXED); }
OS_HERE void os_kick_signal(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	const int e = errno;
	os_kick_fn(uc);
	errno = e;
}
OS_HERE int os_on_kick(void (*fn)(os_context *))
{
	/* SA_RESTART: system calls that a kick interrupts start again. No SA_NODEFER: kicks must not nest on the signal
	   stack */
	struct sigaction sa = { .sa_sigaction = os_kick_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART };
#if defined(__aarch64__)
	/* The trampoline of a kick ends by raising the next signal. If another kick is pending too, Linux builds the kick's
	   frame first and, were that signal not blocked in it, its frame on top. It would then resume the interrupted code
	   straight from there: the kick's handler never runs, and the thread goes on with kicks blocked for good. */
	sigaddset(&sa.sa_mask, OS_KICK_SIGNAL + 1);
#endif
	if (!os_pid && pthread_atfork(NULL, NULL, os_pid_now))
		return ENOMEM;
	os_pid_now();
	os_kick_fn = fn;
	return sigaction(OS_KICK_SIGNAL, &sa, NULL) ? errno : 0;
}
OS_HERE os_thread_t os_thread_self(void) { return (os_thread_t)syscall(SYS_gettid); }
OS_HERE int os_kick(os_thread_t t)
{
	return syscall(SYS_tgkill, __atomic_load_n(&os_pid, __ATOMIC_RELAXED), t, OS_KICK_SIGNAL) ? errno : 0;
}

OS_HERE int os_fault_stack(void)
{
	const size_t size = 128 * 1024;
	stack_t ss = { .ss_size = size };
	ss.ss_sp = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return ss.ss_sp == MAP_FAILED || sigaltstack(&ss, NULL) ? errno : 0;
}
OS_HERE void os_take_kicks(bool yes)
{
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, OS_KICK_SIGNAL);
	sigaddset(&s, OS_KICK_SIGNAL + 1);         /* by which arm64 returns from one */
	pthread_sigmask(yes ? SIG_UNBLOCK : SIG_BLOCK, &s, NULL);
}
OS_HERE void os_thread_words(void *a, void *b) { (void)a; (void)b; }   /* it reads them itself, through fs */
OS_HERE uint32_t os_thread_id(void) { return (uint32_t)syscall(SYS_gettid); }

OS_HERE uint32_t os_cpus(void)             /* the affinity, and at most ceil(cgroup v2 cpu.max) */
{
	uint32_t n = 0;
	cpu_set_t set;
	if (!sched_getaffinity(0, sizeof(set), &set))
		n = (uint32_t)CPU_COUNT(&set);
	FILE *f = fopen("/sys/fs/cgroup/cpu.max", "r");
	if (f) {
		char q[32];
		unsigned long long per = 0;
		if (fscanf(f, "%31s %llu", q, &per) == 2 && strcmp(q, "max") && per) {
			unsigned long long c = (strtoull(q, NULL, 10) + per - 1) / per;
			if (c && (n == 0 || c < n))
				n = (uint32_t)c;
		}
		fclose(f);
	}
	return n ? n : 1;
}
OS_HERE int os_thread_pin(uint32_t n)
{
	static cpu_set_t all;                      /* read once: later threads are started by a pinned one */
	static int have;
	cpu_set_t one;
	if (!__atomic_load_n(&have, __ATOMIC_ACQUIRE) && !sched_getaffinity(0, sizeof(all), &all))
		__atomic_store_n(&have, 1, __ATOMIC_RELEASE);
	if (!__atomic_load_n(&have, __ATOMIC_ACQUIRE) || CPU_COUNT(&all) <= 0)
		return -1;
	int k = (int)(n % (uint32_t)CPU_COUNT(&all)), c = -1;
	for (int i = 0; i < CPU_SETSIZE && k >= 0; i++)
		if (CPU_ISSET(i, &all) && k-- == 0)
			c = i;
	if (c < 0)
		return -1;
	CPU_ZERO(&one);
	CPU_SET(c, &one);
	return sched_setaffinity(0, sizeof(one), &one) ? -1 : c;
}
