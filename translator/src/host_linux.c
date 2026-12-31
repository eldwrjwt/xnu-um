/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Test stand-in for XNU on Linux: only the calls our own test programs make. Not part of the product. */
#define _GNU_SOURCE
#include "run.h"
#include "um_a64sr.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

int a64r_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending);

static const struct { int g, h; } sigs[] = { { 10, SIGBUS }, { 11, SIGSEGV }, { 30, SIGUSR1 }, { 31, SIGUSR2 }, { 20, SIGCHLD },
	{ 12, SIGSYS }, { 16, SIGURG }, { 17, SIGSTOP }, { 18, SIGTSTP }, { 19, SIGCONT }, { 23, SIGIO }, { 7, 0 }, { 29, SIGPWR } };

int host_sig(int g)
{
	for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		if (sigs[i].g == g)
			return sigs[i].h;
	return g;
}

int guest_sig(int h)
{
	for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		if (sigs[i].h == h)
			return sigs[i].g;
	return h;
}

static int derr(int e)
{
	return e == EAGAIN ? G_EAGAIN : e == ENOSYS ? G_ENOSYS : e; /* the others our tests can see are the same */
}

/* A64SR_GUARD: a free of the program over a place with nothing mapped ends it, as XNU does where the guard for that is deadly. The word says what
 * another thread does between a64run's look and the free: "map" maps the 4 KiB behind the free, "gone" unmaps its first 4 KiB.
 * "cut": before the first look at the block at 0x3000400000 all but its first 4 KiB is gone, without a call of the program (see host_region). */
static void guard(uint64_t lo, uint64_t n)
{
	const char *how = getenv("A64SR_GUARD");
	int prot;
	if (!how)
		return;
	say("test host: free of %#llx size %#llx", (unsigned long long)lo, (unsigned long long)n);
	if (!strcmp(how, "map") && (host_claim(lo + n, 4096) || mprotect((void *)(lo + n), 4096, PROT_READ)))
		say("test host: nothing could be mapped there");
	if (!strcmp(how, "gone"))
		munmap((void *)lo, 4096);
	for (uint64_t at = lo; at < lo + n; at += 4096)
		if (!host_region(at, &prot)) {
			say("test host: guard, nothing is mapped at %#llx", (unsigned long long)at);
			kill(getpid(), SIGKILL);
		}
}

/* Own tests only. A64_SIGNAL=N: the first time call N is about to be made, a signal arrives. A64_PUSHED=N: the first time, the signal handler has pushed the
 * thread out right before the kernel. With one of them set the calls below only count: "made" is written when the stub really went to the kernel. */
static bool first_time(const char *what, uint64_t nr, bool *was)
{
	const char *s = getenv(what);
	const bool now = s && !*was && strtoull(s, NULL, 10) == nr;
	*was |= now;
	return now;
}

static int counted(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
{
	if (!getenv("A64_SIGNAL") && !getenv("A64_PUSHED"))
		return G_ENOSYS;
	if (a64r_call(SYS_getpid, a, r, pending) == 2)
		return -1;
	say("test host: call %llu made", (unsigned long long)nr);
	if (nr == 520 || nr == 521)
		_exit(77);
	r[0] = 4000 + nr, r[1] = 0;
	return 0;
}

int host_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
{
	static bool signalled, pushed;
	if (first_time("A64_SIGNAL", nr, &signalled))
		raise(SIGUSR1);
	if (((nr != 73 && nr != 74) || a[1] == 0x8000) && first_time("A64_PUSHED", nr, &pushed)) {	/* 32 KiB: the test program's, not one of a64run's own */
		say("test host: call %llu pushed out", (unsigned long long)nr);
		return -1;
	}
	uint64_t b[8];
	long l;
	memcpy(b, a, sizeof b);
	switch (nr) {
	case 1: l = SYS_exit_group; break;
	case 3: l = SYS_read; break;
	case 4: l = SYS_write; break;
	case 7: l = SYS_wait4; break;
	case 42: {
		int fd[2];
		if (pipe(fd))
			return errno;
		r[0] = (uint64_t)fd[0];
		r[1] = (uint64_t)fd[1];
		return 0;
	}
	case 59: l = SYS_execve; break;
	case 244: {	/* posix_spawn: no file actions; the attributes only show that the processor types were taken out for an arm64 program */
		const uint64_t *d = (const uint64_t *)a[2];
		pid_t p;
		if (d && d[2])
			return G_EINVAL;
		if (d && d[0])
			for (int i = 0; i < 4; i++)
				if (((const int32_t *)d[1])[4 + i] == 0x0100000c)
					return 86;	/* EBADARCH */
		int e = posix_spawn(&p, (const char *)a[1], NULL, NULL, (char **)a[3], (char **)a[4]);
		if (!e && a[0])
			*(int32_t *)a[0] = p;
		r[0] = r[1] = 0;
		return e;
	}
	case 90: l = SYS_dup2; break;
	case 5:		/* open: for reading, or reading and writing; O_TRUNC is taken, but nothing is cut */
		if (a[1] & ~0x402ull)
			return G_EINVAL;
		b[1] = a[1] & 2;
		l = SYS_open;
		break;
	case 6: l = SYS_close; break;
	case 20: l = SYS_getpid; break;
	case 92:	/* fcntl: only a signature to register; the comparison comes when code is mapped */
		return a[1] == 97 ? 0 : G_EINVAL;
	case 37: l = SYS_kill; b[1] = (uint64_t)host_sig((int)a[1]); break;
	case 194: l = SYS_getrlimit; b[0] = a[0] & 0xfff; break;	/* own tests: the stack only, the same number on both */
	case 195: l = SYS_setrlimit; b[0] = a[0] & 0xfff; break;
	case 73: guard(a[0], a[1]); l = SYS_munmap; break;
	case 74: l = SYS_mprotect; break;
	case 75:	/* madvise: only XNU's answer to a hole */
		if (getenv("A64SR_GUARD"))
			say("test host: advice %llu for %#llx size %#llx", (unsigned long long)a[2], (unsigned long long)a[0], (unsigned long long)a[1]);
		for (uint64_t at = a[0] & ~0xfffull; at < a[0] + a[1]; at += 4096) {
			int prot;
			if (!host_region(at, &prot))
				return G_EINVAL;
		}
		return 0;
	case 78:	/* mincore: a byte for each 4 KiB as XNU has it, for memory without a file; a page that is not mapped is no error */
		for (uint64_t at = a[0] & ~0xfffull, i = 0; at < a[0] + a[1]; at += 4096, i++) {
			unsigned char in = 0;
			if (mincore((void *)at, 4096, &in))
				in = 0;
			((unsigned char *)a[2])[i] = 0x80 | (in & 1);
		}
		return 0;
	case 111: case 394: {	/* sigsuspend, pselect with a mask */
		uint32_t m = (uint32_t)a[0];
		if (nr == 394 && a[5])
			memcpy(&m, (const void *)a[5], 4);
		uint64_t set = 0, how[2] = { (uint64_t)&set, 8 };
		struct timespec ts;
		for (int g = 1; g < 32; g++)
			if ((m & 1u << (g - 1)) && host_sig(g) > 0)
				set |= 1ull << (host_sig(g) - 1);
		if (nr == 111) {
			b[0] = (uint64_t)&set, b[1] = 8;
			l = SYS_rt_sigsuspend;
		} else {
			if (a[4])		/* Linux writes the rest of the time there */
				memcpy(&ts, (const void *)a[4], sizeof ts), b[4] = (uint64_t)&ts;
			b[5] = a[5] ? (uint64_t)how : 0;
			l = SYS_pselect6;
		}
		if (a64r_call((uint64_t)l, b, r, pending) == 2)
			return -1;
		int64_t v = (int64_t)r[0];
		r[1] = 0;
		return v < 0 && v > -4096 ? derr((int)-v) : 0;
	}
	case 372: l = SYS_gettid; break;
	case 515: l = SYS_futex; b[0] = a[1]; b[1] = FUTEX_WAIT_PRIVATE; b[2] = a[2]; b[3] = 0; break;
	case 516: l = SYS_futex; b[0] = a[1]; b[1] = FUTEX_WAKE_PRIVATE; b[2] = a[0] & 0x100 ? 1 << 30 : 1; b[3] = 0; break;
	case 26: case 202: case 274: case 367: case 368: case 381: case 520: case 521: {
		const int e = counted(nr, a, r, pending);
		if (e != G_ENOSYS)
			return e;
	}	/* fall through */
	default:
		say("test host: system call %llu is not in the stand-in", (unsigned long long)nr);
		return G_ENOSYS;
	}
	if (a64r_call((uint64_t)l, b, r, pending) == 2)
		return -1;
	int64_t v = (int64_t)r[0];
	r[1] = 0;
	return v < 0 && v > -4096 ? derr((int)-v) : 0;
}

bool host_region(uint64_t addr, int *prot)
{
	char l[512], p[5];
	unsigned long long lo, hi;
	bool yes = false;
	const char *how = getenv("A64SR_GUARD");
	if (how && !strcmp(how, "cut") && addr >> 14 == 0x3000400000 >> 14)
		munmap((void *)0x3000401000, 0x3000);
	FILE *f = fopen("/proc/thread-self/maps", "r");
	while (f && !yes && fgets(l, sizeof l, f))
		if (sscanf(l, "%llx-%llx %4s", &lo, &hi, p) == 3 && addr >= lo && addr < hi) {
			*prot = (p[0] == 'r') | (p[1] == 'w') << 1 | (p[2] == 'x') << 2;
			yes = true;
		}
	if (f)
		fclose(f);
	return yes;
}

uint64_t host_region_end(uint64_t addr)
{
	char l[512];
	unsigned long long lo, hi, end = 0;
	FILE *f = fopen("/proc/thread-self/maps", "r");
	while (f && !end && fgets(l, sizeof l, f))
		if (sscanf(l, "%llx-%llx", &lo, &hi) == 2 && addr >= lo && addr < hi)
			end = hi;
	if (f)
		fclose(f);
	return end;
}

uint64_t host_space(void)
{
	unsigned long long n = 0;
	FILE *f = fopen("/proc/thread-self/statm", "r");
	if (f) {
		if (fscanf(f, "%llu", &n) != 1)
			n = 0;
		fclose(f);
	}
	return n * 4096;
}

int host_maps(struct host_map *m, int max)
{
	char l[512];
	unsigned long long lo, hi;
	int n = 0;
	FILE *f = fopen("/proc/thread-self/maps", "r");
	while (f && n < max && fgets(l, sizeof l, f))
		if (sscanf(l, "%llx-%llx", &lo, &hi) == 2)
			m[n++] = (struct host_map){ lo, hi, 0 };
	if (f)
		fclose(f);
	return n;
}

uint64_t host_describe(uint64_t at, char *b, size_t n)
{
	char l[512], p[5];
	unsigned long long lo, hi;
	uint64_t end = 0;
	FILE *f = fopen("/proc/thread-self/maps", "r");
	snprintf(b, n, "nothing");
	while (f && !end && fgets(l, sizeof l, f))
		if (sscanf(l, "%llx-%llx %4s", &lo, &hi, p) == 3 && hi > at) {
			if (lo <= at)
				snprintf(b, n, "rights %s", p);
			end = lo <= at ? hi : lo;
		}
	if (f)
		fclose(f);
	return end;
}

int host_pages(struct host_page *m, int max)
{
	char l[512];
	unsigned long long lo = 0, hi = 0, kb;
	int n = 0;
	FILE *f = fopen("/proc/thread-self/smaps", "r");
	while (f && n < max && fgets(l, sizeof l, f)) {
		if (sscanf(l, "%llx-%llx ", &lo, &hi) == 2)
			continue;
		if (sscanf(l, "Private_Dirty: %llu", &kb) == 1 && kb)
			m[n++] = (struct host_page){ lo, hi, 0, (uint32_t)(kb / 4) };
	}
	if (f)
		fclose(f);
	return n;
}

/* A stand-in for the kernel's second shared region, only with A64SR_FAKE=1, =signs or =cache in the environment: one page of code, one of data. cache: it begins
 * with the first bytes of a shared cache's header, and the code comes 4 KiB later. */
bool host_region_inner(uint64_t addr, int *prot)
{
	char l[512], p[5];
	unsigned long long lo, hi;
	bool yes = false;
	const char *how = getenv("A64SR_FAKE"), *file = how && !strcmp(how, "large") ? getenv("A64SR_FILE") : NULL;
	FILE *f = fopen("/proc/thread-self/maps", "r");
	while (f && !yes && fgets(l, sizeof l, f))
		if (sscanf(l, "%llx-%llx %4s", &lo, &hi, p) == 3 && addr >= lo && addr < hi && strstr(l, file ? file : "memfd:a64sr")) {
			*prot = (p[0] == 'r') | (p[1] == 'w') << 1 | (p[2] == 'x') << 2;
			yes = true;
		}
	if (f)
		fclose(f);
	return yes;
}

/* What exec does with um_a64exec, for A64SR_FAKE=exec (the region is filled), =execempty (no region):
 * thin files only, A64_PROG and A64_DYLD in the environment. Not as our kernel does it: =execold (a kernel that says so only when asked), =execshort,
 * =execversion, =execsigns. A64SR_SANDBOX: every question about the region is refused, as in a sandbox (boot r7). */
static bool load(const char *path, bool dyld, struct um_a64_file *f)
{
	static _Alignas(8) unsigned char b[0x8000];
	struct seg { uint32_t cmd, size; char name[16]; uint64_t vmaddr, vmsize, fileoff, filesize; uint32_t maxprot, prot, nsects, flags; } *s;
	const uint32_t *h = (const uint32_t *)b;
	struct stat st;
	int fd = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
	uint64_t slide = 0x8000, lo = ~0ull, hi = 0;
	if (fd < 0 || fstat(fd, &st) || pread(fd, b, sizeof b, 0) < 32 || h[0] != 0xfeedfacf)
		return false;
	for (int pass = 0; pass < 2; pass++) {
		uint32_t at = 32;
		for (uint32_t i = 0; i < h[4]; i++, at += s->size) {
			s = (struct seg *)(b + at);
			if (s->cmd != 0x19 || !s->vmsize || (!s->prot && !s->filesize))
				continue;
			if (!pass) {
				lo = s->vmaddr < lo ? s->vmaddr : lo;
				hi = s->vmaddr + s->vmsize > hi ? s->vmaddr + s->vmsize : hi;
				continue;
			}
			uint64_t to = s->vmaddr + slide, n = (s->filesize + 0xfff) & ~0xfffull;
			if (mmap((void *)to, GROUND(s->vmsize), (int)s->prot & 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED
				|| (n && mmap((void *)to, n, (int)s->prot, MAP_PRIVATE | MAP_FIXED, fd, (off_t)s->fileoff) == MAP_FAILED))
				return false;
			if (!s->fileoff && s->filesize)
				f->header = to;
		}
		if (!pass && dyld) {
			uint64_t to;
			if (host_reserve(0, GROUND(hi - lo), GPAGE, &to))
				return false;
			slide = to - lo;
		}
	}
	close(fd);
	f->fsid = (uint32_t)st.st_dev;
	f->fileid = st.st_ino;
	return true;
}

const char *host_exec_path(char **apple) { (void)apple; return getenv("A64_PROG"); }

const char *host_exec_string(char **apple, const char *key)	/* the stand-in's kernel strings: A64_APPLE0 to A64_APPLE7 */
{
	(void)apple;
	char name[] = "A64_APPLE0";
	for (; name[9] < '8'; name[9]++) {
		const char *s = getenv(name);
		if (s && !strncmp(s, key, strlen(key)))
			return s;
	}
	return NULL;
}

static int fake_region(const struct um_a64sr_req *q, struct um_a64sr_rep *r);

/* As XNU for a program that may run signed pages only: from now on no call gives execute to memory without a file, or execute together with write. */
static bool strict_code(void)
{
	enum { NR = 0, PROT = 16 + 2 * 8, FLAGS = 16 + 3 * 8 };	/* struct seccomp_data; low halves of the arguments */
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, NR),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_mprotect, 5, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_pkey_mprotect, 4, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_mmap, 0, 7),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, PROT),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 0, 5),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, PROT_WRITE, 5, 2),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, PROT),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 3, 2),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, FLAGS),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, MAP_ANONYMOUS, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
	};
	struct sock_fprog p = { sizeof f / sizeof *f, f };
	return !prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && !prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p);
}

#define FAKE_CODE_AT 0x2000000000ull	/* also in guestd/fill.c and asks.c: a64run takes the WHO page away before the program runs */
/* A64SR_CODE: "region" = as exec makes it, "none" = the strict rule without a region (then no code can be made), "16" = room for 16 MiB, "small" = one page less, "grant" = "region" without the strict rule: a kernel that says yes */
static uint64_t g_code_size;
/* As exec: the region is there and the rule holds before anything of a64run runs. Priority 101: before the engine's static constructors. */
__attribute__((constructor(101))) static void fake_code(void)
{
	const char *how = getenv("A64SR_CODE");
	if (!how)
		return;
	if (strcmp(how, "none")) {
		g_code_size = !strcmp(how, "small") ? 0x1000000 : !strcmp(how, "16") ? 0x1004000 : 0x8004000;
		void *p = mmap((void *)FAKE_CODE_AT, g_code_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != (void *)FAKE_CODE_AT)
			_exit(99);
	}
	if (strcmp(how, "grant") && !strict_code())
		_exit(99);
}

/* the region of a kernel with um_os27=1 */
static uint64_t fake_size(void)
{
	const char *how = getenv("A64SR_FAKE");
	return how && strstr(how, "27") ? UM_A64SR_SIZE27 : UM_A64SR_SIZE;
}

bool host_exec_told(char **apple)
{
	const char *how = getenv("A64SR_FAKE");
	(void)apple;
	if (!how || strncmp(how, "exec", 4) || !strcmp(how, "execold"))
		return false;
	g_stats = getenv("A64SR_STATS");
	static struct um_a64_who w = { .version = UM_A64_WHO_VERSION, .size = sizeof w };
	const struct um_a64sr_req enter = { .version = UM_A64SR_VERSION, .action = UM_A64SR_ENTER };
	struct um_a64sr_rep r = { 0 };
	void *held = (void *)UM_A64_HELD, *page = (void *)UM_A64_WHO;
	w.code_addr = g_code_size ? FAKE_CODE_AT : 0;
	w.code_size = g_code_size;
	w.sr_in = strcmp(how, "execempty") != 0;
	if (!load(getenv("A64_PROG"), false, &w.program) || !load(getenv("A64_DYLD"), true, &w.dyld) || (w.sr_in && fake_region(&enter, &r)))
		_exit(99);
	if (w.sr_in) {
		w.sr_start = UM_A64SR_BASE;
		w.sr_nmap = 2;
		w.sr_map[0] = (struct um_a64sr_map){ UM_A64SR_BASE, 0x4000, 5, 1 };
		w.sr_map[1] = (struct um_a64sr_map){ UM_A64SR_BASE + 0x4000, 0x4000, 1, 1 };
	}
	w.sr_size = fake_size();
	if (!strcmp(how, "exec26"))		/* a kernel before the size */
		w.size = offsetof(struct um_a64_who, app_sandbox);
	if (!strcmp(how, "execsize"))
		w.sr_size += 0x4000;
	if (!strcmp(how, "execshort"))
		w.size = offsetof(struct um_a64_who, sr_in);
	w.version += !strcmp(how, "execversion");
	w.sr_signs = !strcmp(how, "execsigns");
	if (mmap(held, UM_A64_HELD_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != held
		|| mprotect(page, UM_A64_WHO_SIZE, PROT_READ | PROT_WRITE))
		_exit(99);
	memcpy(page, &w, sizeof w);
	if (mprotect(page, UM_A64_WHO_SIZE, PROT_READ))
		_exit(99);
	return true;
}

static int fake_region(const struct um_a64sr_req *q, struct um_a64sr_rep *r)
{
	static const uint32_t code[] = { 0x52800540, 0xd65f03c0,	/* mov w0, #42; ret */
		0xb9400001, 0x34ffffe1, 0x52800560, 0xd65f03c0 };	/* ldr w1, [x0]; cbz w1, -1; mov w0, #43; ret */
	const char *how = getenv("A64SR_FAKE");
	void *at = (void *)UM_A64SR_BASE;
	if (!how || !strcmp(how, "none"))
		return 2;		/* as a kernel without it */
	if (q->action == UM_A64SR_WHO)
		return strcmp(how, "execold") ? G_EINVAL : 0;
	r->version = UM_A64SR_VERSION;
	r->signs = !strcmp(how, "signs");
	if (!strcmp(how, "large") && q->action != UM_A64SR_LEAVE) {	/* a file of our own (A64SR_FILE), all of it code */
		static off_t size;
		if (q->action == UM_A64SR_ENTER) {
			const char *name = getenv("A64SR_FILE");
			int fd = name ? open(name, O_RDONLY | O_CLOEXEC) : -1;
			if (fd < 0 || (size = lseek(fd, 0, SEEK_END)) <= 0 || (size & 0x3fff)
				|| mmap(at, fake_size(), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) != at
				|| mmap(at, (size_t)size, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) != at)
				return 12;
			close(fd);
		}
		r->start = UM_A64SR_BASE;
		r->nmap = 1;
		r->map[0] = (struct um_a64sr_map){ UM_A64SR_BASE, (uint64_t)size, 5, 1 };
		return 0;
	}
	if (q->action == UM_A64SR_ENTER) {
		int fd = memfd_create("a64sr", 0);
		const bool cache = !strcmp(how, "cache") || !strcmp(how, "execcache");
		if (fd < 0 || pwrite(fd, code, sizeof code, cache ? 0x1000 : 0) != sizeof code || (cache && pwrite(fd, "dyld_v1  arm64e", 16, 0) != 16) || ftruncate(fd, 0x8000)
			|| mmap(at, fake_size(), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) != at
			|| mmap(at, 0x8000, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) != at)
			return 12;
		close(fd);
	} else if (q->action == UM_A64SR_CHECK) {
		r->start = UM_A64SR_BASE;
		r->nmap = 2;
		r->map[0] = (struct um_a64sr_map){ UM_A64SR_BASE, 0x4000, 5, 1 };
		r->map[1] = (struct um_a64sr_map){ UM_A64SR_BASE + 0x4000, 0x4000, 1, 1 };
	} else if (q->action == UM_A64SR_LEAVE) {
		munmap(at, fake_size());
	}
	return 0;
}
int host_unmap(uint64_t addr, uint64_t len) { return munmap((void *)addr, len) ? derr(errno) : 0; }
int host_region_call(const void *req, size_t n, void *rep, size_t m) { (void)n, (void)m; return getenv("A64SR_SANDBOX") ? G_EPERM : fake_region(req, rep); }

/* One number for each 4 KiB: present, referenced, dirty, and validated when the page's first byte is not 0; mapped but not in core: paged out. */
int host_page_query(uint64_t at, uint32_t n, uint32_t *out)
{
	for (uint32_t i = 0; i < n; i++, at += 4096) {
		unsigned char in = 0;
		out[i] = mincore((void *)at, 4096, &in) ? 0 : !(in & 1) ? 0x10 : *(volatile unsigned char *)at ? 0x10d : 0xd;
	}
	return 0;
}

/* What XNU does with the memory messages the tests send (new set only). It answers in the same buffer. */
/* Threads of this process as the kernel counts them, ours included. */
static unsigned threads(void)
{
	unsigned n = 0;
	DIR *d = opendir("/proc/self/task");
	for (struct dirent *e; d && (e = readdir(d));)
		n += e->d_name[0] != '.';
	if (d)
		closedir(d);
	return n;
}

static uint32_t message(unsigned char *m, uint32_t id)
{
	struct __attribute__((packed)) { uint64_t addr, size; uint32_t x, y; } *s = (void *)(m + 32);	/* allocate, deallocate, protect */
	struct __attribute__((packed)) { uint64_t addr, size, mask; uint32_t flags; uint64_t src; uint32_t copy, cur, max, inherit; } *b = (void *)(m + 48);
	uint64_t at = 0;
	uint32_t e = 0, cur = 0;
	static uint64_t entry_at, entry_size;	/* of the last memory entry; a copy stands for the shared mapping */
	const bool entry = id == 4811 && *(uint32_t *)(m + 28);
	if ((id == 4811 || id == 4821) && (b->cur & 4)) {	/* executable memory: the strict rule answers, or it is there */
		e = host_mmap(&at, b->size, (int)b->cur, G_MAP_PRIVATE | G_MAP_ANON, -1, 0) ? 2 : 0;
		cur = b->cur;
	} else if (entry && b->src + b->size > entry_size) {
		e = 4;
	} else if (id == 4800) {
		at = s->addr;
		if (s->x & 1 ? host_reserve(0, s->size, 0x1000, &at) : host_mmap(&at, s->size, 3, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0))
			e = 3;
	} else if (id == 4801 || id == 3802) {
		guard(s->addr, s->size);
		munmap((void *)s->addr, s->size);
	} else if (id == 4802) {
		e = mprotect((void *)s->addr, s->size, (int)s->y) ? 2 : 0;
	} else if (id == 4811 || id == 4813 || id == 4821) {
		at = b->addr;
		if (b->flags & 1 ? host_reserve(0, b->size, b->mask + 1, &at)
			: b->flags & 0x4000 ? host_mmap(&at, b->size, 3, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0) : host_claim(at, b->size)) {
			e = 3;
		} else if (id == 4811) {
			if (entry)
				memcpy((void *)at, (void *)(entry_at + b->src), b->size);
			mprotect((void *)at, b->size, (int)b->cur);
		} else {	/* a copy stands for the second mapping */
			int p = 0;
			host_region(b->src, &p);
			mprotect((void *)at, b->size, 3);
			memcpy((void *)at, (void *)b->src, b->size);
			cur = id == 4821 ? b->cur : (uint32_t)p;
			mprotect((void *)at, b->size, (int)cur);
		}
	} else if (id == 4829) {	/* first in place, then moved (vm_map_relocate); A64_REALLOCATE=move | refuse */
		struct __attribute__((packed)) { uint64_t src, size, dst, room, mask; uint32_t options, flags; } *v = (void *)(m + 32);
		const char *how = getenv("A64_REALLOCATE");
		int p = 3;
		host_region(v->src, &p);
		at = v->src;
		if (how && *how == 'r') {
			e = 1, at = 0;
		} else if (v->room < v->size) {
			e = 4, at = 0;
		} else if (v->room == v->size && (v->flags & 1)) {
			;
		} else if (!how && (v->flags & 1) && !host_claim(v->src + v->size, v->room - v->size)) {
			mprotect((void *)(v->src + v->size), v->room - v->size, p);
		} else if (at = v->dst, v->flags & 1 ? host_reserve(0, v->room, v->mask + 1, &at) : v->flags & 0x4000 ? host_mmap(&at, v->room, 3, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0) : host_claim(at, v->room)) {
			e = 3, at = 0;
		} else {
			mprotect((void *)at, v->room, 3);
			memcpy((void *)at, (void *)v->src, v->size);
			mprotect((void *)at, v->room, p);
			munmap((void *)v->src, v->size);
			if (v->options & 1)
				host_mmap(&v->src, v->size, p, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0);
		}
	} else if (id == 4820) {	/* with a count the numbers would be written for each 4 KiB: a64run must not ask that */
		struct __attribute__((packed)) { uint64_t addr, size, to, count; } *v = (void *)(m + 32);
		if (v->addr + v->size < v->addr)
			e = 4;
		else if (v->size && v->count)
			quit("test host: a page query with a count reached the kernel");
		at = v->count;
	} else if (id == 4817) {	/* the form of the answer: complex, one port */
		entry_size = *(uint64_t *)(m + 48);
		entry_at = *(uint64_t *)(m + 56);
		uint32_t h[13] = { 0x80001200, 52, 0, 0, 0, id + 100, 1, 0x909, 0, 0x110000, 0, 1 };
		memcpy(m, h, 48);
		return 0;
	} else if (id == 8000) {	/* restartable ranges: only while the process has one thread, no matter whose */
		if (threads() != 1)
			e = 46;
	} else if (id != 8001) {
		e = (uint32_t)-303;	/* MIG_BAD_ID */
	}
	uint32_t h[6] = { 0x1200, 36, 0, 0, 0, id + 100 };
	memcpy(m, h, sizeof h);
	memcpy(m + 32, &e, 4);
	memcpy(m + 36, &at, 8);
	memcpy(m + 44, &cur, 4);
	return 0;
}

void host_trap(int nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending, bool *skipped)
{
	(void)pending;
	*skipped = false;
	uint64_t at = 0;
	r[0] = 0;
	switch (-nr) {
	case 31:
	case 47:
		if ((a[1] & 3) == 3 && (uint32_t)(nr == -47 ? a[3] : ((uint32_t *)a[0])[2]) == host_task_port()) {
			r[0] = message((unsigned char *)a[0], nr == -47 ? (uint32_t)(a[4] >> 32) : ((uint32_t *)a[0])[5]);
			return;
		}
		break;
	case 26:
		r[0] = 0x707;
		return;
	case 28:
		r[0] = host_task_port();
		return;
	case 12:
		guard(a[1], a[2]);
		munmap((void *)a[1], a[2]);
		return;
	case 14:
		r[0] = mprotect((void *)a[1], a[2], (int)a[4]) ? 2 : 0;
		return;
	case 15:	/* mach_vm_map(task, &address, size, mask, flags, protection) */
		if (a[5] & 4) {
			r[0] = host_mmap(&at, a[2], (int)a[5], G_MAP_PRIVATE | G_MAP_ANON, -1, 0) ? 2 : 0;
			if (!r[0])
				*(uint64_t *)a[1] = at;
			return;
		}
		if (a[4] & 1)
			r[0] = host_reserve(*(uint64_t *)a[1], a[2], a[3] + 1, &at) ? 3 : 0;
		else if ((at = *(uint64_t *)a[1]), a[4] & 0x4000)
			r[0] = host_mmap(&at, a[2], 3, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0) ? 3 : 0;
		else
			r[0] = host_claim(at, a[2]) ? 3 : 0;
		if (!r[0]) {
			mprotect((void *)at, a[2], (int)a[5]);
			*(uint64_t *)a[1] = at;
		}
		return;
	}
	say("test host: mach trap %d is not in the stand-in", nr);
	r[0] = 46; /* KERN_NOT_SUPPORTED */
}

int host_mmap(uint64_t *addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	int f = (flags & G_MAP_SHARED ? MAP_SHARED : MAP_PRIVATE) | (flags & G_MAP_FIXED ? MAP_FIXED : 0) | (flags & G_MAP_ANON ? MAP_ANONYMOUS : 0);
	void *p = mmap((void *)*addr, len, prot, f, flags & G_MAP_ANON ? -1 : fd, (off_t)off);
	if (p == MAP_FAILED)
		return derr(errno);
	*addr = (uint64_t)p;
	return 0;
}

int host_reserve(uint64_t hint, uint64_t len, uint64_t align, uint64_t *addr)
{
	if (hint > 0x7fffffe00000 - len)
		return G_ENOMEM;
	char *p = mmap((void *)hint, len + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED)
		return G_ENOMEM;
	uint64_t a = ((uint64_t)p + align - 1) & ~(align - 1);
	if (a > (uint64_t)p)
		munmap(p, a - (uint64_t)p);
	munmap((void *)(a + len), (uint64_t)p + align - a);
	mprotect((void *)a, len, PROT_READ | PROT_WRITE);
	*addr = a;
	return 0;
}


int host_sign_flags(uint32_t *flags)
{
	const char *s = getenv("A64SR_FLAGS");		/* what csops says of a program that exec started; "none": it fails */
	if (s) {
		*flags = (uint32_t)strtoul(s, NULL, 0);
		return strcmp(s, "none") ? 0 : G_EINVAL;
	}
	bool fake = getenv("A64SR_FAKE");
	*flags = fake ? 0x100 : 0;
	return fake ? 0 : G_ENOSYS;
}

int host_mark_hard(uint32_t *before, uint32_t *after)
{
	*before = *after = 0;
	if (!getenv("A64SR_FAKE"))
		return G_ENOSYS;
	*after = 0x100;		/* as XNU answers an unsigned process */
	return G_EINVAL;
}

int host_claim(uint64_t addr, uint64_t len)
{
	void *p = mmap((void *)addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	return p == MAP_FAILED ? (errno == EEXIST ? G_ENOMEM : G_EINVAL) : 0;
}

int host_register_code(int fd, uint64_t slice, uint32_t off, uint32_t size, uint64_t *end, struct code_id *id)
{
	/* No kernel to ask: the hash comes from the file itself, so the comparison is only exercised here, not proven. */
	*end = off;
	bool k16;
	return sig_check(fd, slice + off, size, 0, &k16, NULL, id) ? G_EPERM : 0;
}

void host_figures(const char *names[NFIG], int64_t v[NFIG])
{
	for (int i = 0; i < NFIG; i++)
		names[i] = "none on Linux", v[i] = -1;
}

/* No workqueues here: their tests need XNU. */
int host_wq_setup(const struct wq_config *c, wq_up *up)
{
	(void)c, (void)up;
	return getenv("A64_SIGNAL") ? 0 : G_ENOSYS;	/* own test: the setup alone, so that thread requests are passed on */
}

uint64_t host_counter(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
uint32_t host_counter_hz(void) { return 1000000000; }

void host_random(void *p, size_t n)
{
	if (getrandom(p, n, 0) != (ssize_t)n)
		quit("no random numbers");
}

uint32_t host_thread_port(void) { return (uint32_t)gettid(); }

struct gate { sem_t made, go; uint32_t tid; void *(*fn)(void *); void *arg; };

static void *gate_main(void *v)
{
	struct gate *g = v;
	void *(*fn)(void *) = g->fn, *arg = g->arg;
	g->tid = (uint32_t)gettid();
	sem_post(&g->made);
	while (sem_wait(&g->go))
		;
	free(g);
	return fn(arg);
}

int host_thread_new(struct host_thread *h, uint32_t sched, void *(*fn)(void *), void *arg)
{
	struct gate *g = calloc(1, sizeof *g);
	pthread_attr_t at;
	pthread_t p;
	(void)sched;
	if (!g)
		return ENOMEM;
	g->fn = fn;
	g->arg = arg;
	sem_init(&g->made, 0, 0);
	sem_init(&g->go, 0, 0);
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&at, 1 << 20);
	int e = pthread_create(&p, &at, gate_main, g);
	pthread_attr_destroy(&at);
	if (e) {
		free(g);
		return e;
	}
	while (sem_wait(&g->made))
		;
	h->port = g->tid;
	h->gate = g;
	return 0;
}

void host_thread_go(struct host_thread *h) { sem_post(&((struct gate *)h->gate)->go); }

/* Fixed answers in XNU's form (PTHREAD_FEATURE_SUPPORTED, the default class) */
uint32_t host_thread_facts(uint64_t *main_qos)
{
	*main_qos = 0x8ff;
	return 0x400001df;
}

uint32_t host_task_port(void) { return 0x103; }
int host_protect(uint64_t addr, uint64_t len, int prot) { return mprotect((void *)addr, len, prot) ? derr(errno) : 0; }

bool host_own_path(char path[1024])
{
	ssize_t n = readlink("/proc/self/exe", path, 1023);
	path[n > 0 ? n : 0] = 0;
	return n > 0;
}

bool host_setid(void) { return getenv("A64SR_SETID"); }
bool host_sandboxed(void) { return false; }

int host_quarantined(int fd)
{
	return fgetxattr(fd, "user.com.apple.quarantine", NULL, 0) >= 0 ? 1 : errno == ENODATA || errno == ENOTSUP ? 0 : -1;
}

bool host_fd_path(int fd, char path[1024])
{
	char l[40];
	snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
	ssize_t n = readlink(l, path, 1023);
	path[n > 0 ? n : 0] = 0;
	return n > 0;
}

void host_facts(struct host_facts *f)
{
	*f = g_started ? (struct host_facts){ 5, 3, 7ull << 30, 1700000000000000, 0 }	/* no real machine here: guestd/reg.c facts */
		: (struct host_facts){ (uint32_t)sysconf(_SC_NPROCESSORS_ONLN), 0, (uint64_t)sysconf(_SC_PHYS_PAGES) * 4096, 0, 0 };
}
