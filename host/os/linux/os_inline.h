/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * os.h on Linux, the part that is used where each instruction counts. */
#include <dirent.h>
#include <errno.h>
#include <linux/futex.h>
#include <malloc.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
