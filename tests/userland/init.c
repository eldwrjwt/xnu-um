/*
 * xnu-um tests/userland: Darwin x86_64 conformance suite, installed as /sbin/launchd (pid 1).
 * Static MH_EXECUTE, raw syscalls only (lib/). Runs the tests in order of rising difficulty, prints
 *   [RUN ] name / [PASS] name: detail / [FAIL] name: detail / [SKIP] name: reason
 * on /dev/console, then "xnu-um-userland: DONE pass=P fail=F skip=S" and reboot(RB_HALT), after N seconds if
 * /xnu-um/hold holds N (memory sampling at rest); if reboot returns, exits with status 0 (all passed) or 1.
 * Every assumption is from the XNU sources (see lib/sys.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "lib/sys.h"

static int g_pass, g_fail, g_skip;
static const char *g_test;
static int g_bad;                 /* failures inside the current test */
static char g_why[160];

enum { PASS = 0, FAIL = 1, SKIP = 2 };

static void expect(int ok, const char *what)
{
	if (ok)
		return;
	if (!g_bad) {
		size_t n = strlen(what);
		if (n >= sizeof(g_why)) n = sizeof(g_why) - 1;
		memcpy(g_why, what, n);
		g_why[n] = 0;
	}
	g_bad++;
	um_printf("    check failed: %s\n", what);
}

/* Skip list: /xnu-um/skip holds one test name per line ('#' comments). It lets the suite get past a
 * test that currently takes the whole kernel down (see host/BOOTLOG.md) while it is being fixed. */
static char g_skiplist[4096];
static long g_skiplen;

static void load_skiplist(void)
{
	long fd = sys3(SYS_open, "/xnu-um/skip", O_RDONLY, 0);
	if (fd < 0) return;
	long n = sys3(SYS_read, fd, g_skiplist, sizeof(g_skiplist) - 1);
	sys1(SYS_close, fd);
	g_skiplen = n > 0 ? n : 0;
	for (long i = 0; i < g_skiplen; i++)
		if (g_skiplist[i] == '\n' || g_skiplist[i] == '\r') g_skiplist[i] = 0;
	g_skiplist[g_skiplen] = 0;
	um_printf("xnu-um-userland: /xnu-um/skip loaded (%ld bytes)\n", n);
}

static int skiplisted(const char *name)
{
	for (long i = 0; i < g_skiplen; i += (long)strlen(g_skiplist + i) + 1)
		if (g_skiplist[i] && g_skiplist[i] != '#' && !strcmp(g_skiplist + i, name)) return 1;
	return 0;
}

static void run(const char *name, int (*fn)(void))
{
	g_test = name;
	g_bad = 0;
	g_why[0] = 0;
	um_printf("[RUN ] %s\n", name);
	if (skiplisted(name)) { g_skip++; um_printf("[SKIP] %s: listed in /xnu-um/skip\n", name); return; }
	int r = fn();
	if (r == PASS && g_bad) r = FAIL;
	if (r == PASS) { g_pass++; um_printf("[PASS] %s\n", name); }
	else if (r == SKIP) { g_skip++; um_printf("[SKIP] %s: %s\n", name, g_why[0] ? g_why : "-"); }
	else { g_fail++; um_printf("[FAIL] %s: %s (%d failed checks)\n", name, g_why[0] ? g_why : "-", g_bad); }
}

static void skip_reason(const char *why)
{
	size_t n = strlen(why);
	memcpy(g_why, why, n + 1 < sizeof(g_why) ? n + 1 : sizeof(g_why));
}

/* ======================= 1. write / getpid / exit ======================= */
static int t_basic(void)
{
	static const char m[] = "    write(2) to the console works\n";
	expect(sys3(SYS_write, um_out_fd, m, sizeof(m) - 1) == (long)sizeof(m) - 1, "write returns its length");
	long pid = sys0(SYS_getpid);
	expect(pid == 1, "getpid() == 1 for init");
	expect(sys0(SYS_getppid) == 0, "getppid() == 0 for init");
	expect(sys0(SYS_getuid) == 0, "getuid() == 0");
	expect(sys3(SYS_write, 999, m, 1) == -EBADF, "write to a bad fd -> EBADF");
	expect(sys1(SYS_close, 999) == -EBADF, "close(bad fd) -> EBADF");
	/* exit status through fork+wait4 is checked in the process tests */
	return PASS;
}

/* ======================= 2. files on hostfs ======================= */
static const char k_hello[] = "hello from the xnu-um hostfs root\n"; /* build.sh writes /xnu-um/hello.txt */

static int t_file_read(void)
{
	char buf[128];
	long fd = sys3(SYS_open, "/xnu-um/hello.txt", O_RDONLY, 0);
	expect(fd >= 0, "open /xnu-um/hello.txt");
	if (fd < 0) return FAIL;
	long n = sys3(SYS_read, fd, buf, sizeof(buf));
	expect(n == (long)sizeof(k_hello) - 1 && !memcmp(buf, k_hello, sizeof(k_hello) - 1), "read returns the file contents");
	expect(sys3(SYS_read, fd, buf, sizeof(buf)) == 0, "read at EOF returns 0");
	expect(sys3(SYS_lseek, fd, 6, 0) == 6, "lseek SEEK_SET");
	expect(sys3(SYS_read, fd, buf, 4) == 4 && !memcmp(buf, "from", 4), "read after lseek");
	struct stat64 st;
	memset(&st, 0, sizeof(st));
	expect(sys2(SYS_fstat64, fd, &st) == 0 && st.st_size == (s64)sizeof(k_hello) - 1 && (st.st_mode & S_IFMT) == S_IFREG,
	       "fstat64 size/mode");
	sys1(SYS_close, fd);
	memset(&st, 0, sizeof(st));
	expect(sys2(SYS_stat64, "/xnu-um/dir", &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR, "stat64 of a directory");
	expect(sys2(SYS_stat64, "/xnu-um/nonexistent", &st) == -ENOENT, "stat64 of a missing file -> ENOENT");
	expect(sys3(SYS_open, "/xnu-um/nonexistent", O_RDONLY, 0) == -ENOENT, "open of a missing file -> ENOENT");
	return PASS;
}

static int t_file_write(void)
{
	const char *p = "/private/tmp/xnu-um-test.txt";
	long fd = sys3(SYS_open, p, O_RDWR | O_CREAT | O_TRUNC, 0644);
	expect(fd >= 0, "open O_CREAT in /private/tmp");
	if (fd < 0) return FAIL;
	expect(sys3(SYS_write, fd, "abcdefgh", 8) == 8, "write 8 bytes");
	expect(sys1(SYS_fsync, fd) == 0, "fsync");
	char b[8] = { 0 };
	expect(sys3(SYS_lseek, fd, 0, 0) == 0 && sys3(SYS_read, fd, b, 8) == 8 && !memcmp(b, "abcdefgh", 8), "read back");
	sys1(SYS_close, fd);
	struct stat64 st;
	expect(sys2(SYS_stat64, "/tmp/xnu-um-test.txt", &st) == 0 && st.st_size == 8, "visible through the /tmp symlink");
	expect(sys1(SYS_unlink, p) == 0, "unlink");
	expect(sys2(SYS_stat64, p, &st) == -ENOENT, "gone after unlink");
	return PASS;
}

static int t_getdirentries(void)
{
	static char buf[8192];
	long fd = sys3(SYS_open, "/xnu-um/dir", O_RDONLY | O_DIRECTORY, 0);
	expect(fd >= 0, "open directory");
	if (fd < 0) return FAIL;
	int seen = 0, entries = 0;
	for (int iter = 0; iter < 16; iter++) {
		s64 base = 0;
		long n = sys4(SYS_getdirentries64, fd, buf, sizeof(buf), &base);
		expect(n >= 0, "getdirentries64 succeeds");
		if (n <= 0) break;
		for (long off = 0; off < n;) {
			struct dirent64 *d = (struct dirent64 *)(buf + off);
			if (d->d_reclen == 0) { expect(0, "zero d_reclen"); break; }
			entries++;
			if (d->d_namlen == 1 && (d->d_name[0] == 'a' || d->d_name[0] == 'b' || d->d_name[0] == 'c'))
				seen |= 1 << (d->d_name[0] - 'a');
			off += d->d_reclen;
		}
	}
	sys1(SYS_close, fd);
	um_printf("    %d entries\n", entries);
	expect(seen == 7, "entries a, b and c present");
	return PASS;
}

static int t_getattrlistbulk(void)
{
	static char buf[8192];
	long fd = sys3(SYS_open, "/xnu-um/dir", O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0) { expect(0, "open directory"); return FAIL; }
	struct attrlist al = { ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE, 0, 0, 0, 0 };
	int seen = 0, total = 0;
	for (int iter = 0; iter < 16; iter++) {
		long n = sys5(SYS_getattrlistbulk, fd, &al, buf, sizeof(buf), 0);
		if (n == -ENOSYS || n == -ENOTSUP) { sys1(SYS_close, fd); skip_reason("getattrlistbulk not supported by the fs"); return SKIP; }
		expect(n >= 0, "getattrlistbulk succeeds");
		if (n <= 0) break;
		char *p = buf;
		for (long i = 0; i < n; i++) {
			u32 len = *(u32 *)p;
			u32 *ret = (u32 *)(p + 4);                     /* attribute_set_t returned */
			struct attrreference *nr = (struct attrreference *)(p + 24);
			char *name = (char *)nr + nr->attr_dataoffset;
			u32 type = *(u32 *)(p + 32);
			expect(ret[0] & ATTR_CMN_NAME, "name returned");
			if ((ret[0] & ATTR_CMN_OBJTYPE) && name[0] >= 'a' && name[0] <= 'c' && name[1] == 0 && type == VREG)
				seen |= 1 << (name[0] - 'a');
			total++;
			if (!len) break;
			p += len;
		}
	}
	sys1(SYS_close, fd);
	um_printf("    %d entries\n", total);
	expect(seen == 7, "a, b, c returned as VREG");
	return PASS;
}

/* ======================= 3. memory ======================= */
static int t_mmap_anon(void)
{
	size_t len = 1ul << 20;
	u8 *p = um_mmap(0, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	expect(p != MAP_FAILED, "mmap anon 1 MiB");
	if (p == MAP_FAILED) return FAIL;
	expect(p[0] == 0 && p[len - 1] == 0, "anon memory is zero-filled");
	for (size_t i = 0; i < len; i += 4096) p[i] = (u8)(i >> 12);
	int ok = 1;
	for (size_t i = 0; i < len; i += 4096) ok &= p[i] == (u8)(i >> 12);
	expect(ok, "pattern readback");
	expect(sys3(SYS_mprotect, p, 4096, PROT_READ) == 0, "mprotect RO");
	expect(p[0] == 0, "read after mprotect RO");
	expect(sys3(SYS_mprotect, p, 4096, PROT_READ | PROT_WRITE) == 0, "mprotect RW");
	p[1] = 7;
	expect(sys2(SYS_munmap, p, len) == 0, "munmap");
	u8 *q = um_mmap(p, 4096, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
	expect(q == p && q[1] == 0, "MAP_FIXED remap gives fresh zero pages");
	sys2(SYS_munmap, q, 4096);
	return PASS;
}

static int t_mmap_file(void)
{
	long fd = sys3(SYS_open, "/xnu-um/hello.txt", O_RDONLY, 0);
	if (fd < 0) { expect(0, "open"); return FAIL; }
	char *p = um_mmap(0, 4096, PROT_READ, MAP_PRIVATE, (int)fd, 0);
	expect(p != MAP_FAILED, "mmap file MAP_PRIVATE");
	if (p != MAP_FAILED) {
		expect(!memcmp(p, k_hello, sizeof(k_hello) - 1), "mapped contents match");
		expect(p[sizeof(k_hello) - 1] == 0, "zero fill past EOF");
		sys2(SYS_munmap, p, 4096);
	}
	sys1(SYS_close, fd);
	/* MAP_SHARED write-back */
	const char *path = "/private/tmp/xnu-um-mmap.bin";
	fd = sys3(SYS_open, path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { expect(0, "create tmp file"); return FAIL; }
	expect(sys2(SYS_ftruncate, fd, 8192) == 0, "ftruncate 8 KiB");
	char *w = um_mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
	expect(w != MAP_FAILED, "mmap MAP_SHARED RW");
	if (w != MAP_FAILED) {
		memcpy(w + 4096, "shared-map", 10);
		expect(sys3(SYS_msync, w, 8192, MS_SYNC) == 0, "msync");
		sys2(SYS_munmap, w, 8192);
		char b[10] = { 0 };
		expect(sys3(SYS_lseek, fd, 4096, 0) == 4096 && sys3(SYS_read, fd, b, 10) == 10 && !memcmp(b, "shared-map", 10),
		       "MAP_SHARED write visible through read()");
	}
	sys1(SYS_close, fd);
	sys1(SYS_unlink, path);
	return PASS;
}

static int t_fault_storm(void)
{
	size_t len = 64ul << 20, pages = len / 4096;
	u64 t0 = um_rdtsc();
	u8 *p = um_mmap(0, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	expect(p != MAP_FAILED, "mmap anon 64 MiB");
	if (p == MAP_FAILED) return FAIL;
	for (size_t i = 0; i < pages; i++) *(u64 *)(p + i * 4096) = i * 0x9e3779b97f4a7c15ul;
	u64 bad = 0;
	for (size_t i = 0; i < pages; i++) bad += *(u64 *)(p + i * 4096) != i * 0x9e3779b97f4a7c15ul;
	expect(bad == 0, "16384 faulted pages hold their values");
	expect(sys2(SYS_munmap, p, len) == 0, "munmap 64 MiB");
	um_printf("    %lu pages, %lu Mcycles\n", (u64)pages, (um_rdtsc() - t0) >> 20);
	return PASS;
}

/* ======================= 4. Mach traps ======================= */
static mach_port_t task_self(void) { return (mach_port_t)um_mach_trap(MACH_task_self_trap, 0, 0, 0, 0, 0); }

static int t_mach_ports(void)
{
	mach_port_t task = task_self(), thread = (mach_port_t)um_mach_trap(MACH_thread_self_trap, 0, 0, 0, 0, 0);
	mach_port_t host = (mach_port_t)um_mach_trap(MACH_host_self_trap, 0, 0, 0, 0, 0);
	mach_port_t reply = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
	um_printf("    task_self=%x thread_self=%x host_self=%x reply_port=%x\n", task, thread, host, reply);
	expect(task != 0 && task == task_self(), "mach_task_self is a stable nonzero name");
	expect(thread != 0 && host != 0 && reply != 0, "thread_self / host_self / mach_reply_port nonzero");
	expect(reply != task && reply != thread, "reply port is a new name");
	mach_port_t name = 0;
	kern_return_t kr = (kern_return_t)um_mach_trap(MACH_port_allocate_trap, task, MACH_PORT_RIGHT_RECEIVE, (long)&name, 0, 0);
	expect(kr == KERN_SUCCESS && name != 0, "_kernelrpc_mach_port_allocate_trap(RECEIVE)");
	kr = (kern_return_t)um_mach_trap(MACH_port_insert_right_trap, task, name, name, MACH_MSG_TYPE_MAKE_SEND, 0);
	expect(kr == KERN_SUCCESS, "_kernelrpc_mach_port_insert_right_trap(MAKE_SEND)");
	return PASS;
}

/* grow the task's IPC entry table past 682 names (16 KiB) several times: every new right is a name. Regression test
 * for kalloc_large arrays on low kernel VAs (xnu/patches/um/kalloc-array-low-kernel-va.patch): the 20 KiB table
 * used to decode as 5 bytes and ipc_space_rand_freelist wrote past it (fatal kernel SIGSEGV). */
static int t_port_table_grow(void)
{
	mach_port_t task = task_self();
	for (int i = 0; i < 6000; i++) {
		mach_port_t name = 0;
		kern_return_t kr = (kern_return_t)um_mach_trap(MACH_port_allocate_trap, task, MACH_PORT_RIGHT_RECEIVE,
		    (long)&name, 0, 0);
		if (kr != KERN_SUCCESS || name == 0) {
			expect(0, "_kernelrpc_mach_port_allocate_trap(RECEIVE) x6000");
			return FAIL;
		}
	}
	return PASS;
}

struct test_msg { struct mach_msg_header h; u32 payload[4]; u8 trailer[64]; };

static int t_mach_msg(void)
{
	mach_port_t port = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
	static struct test_msg m, r;
	memset(&m, 0, sizeof(m));
	m.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
	m.h.size = sizeof(struct mach_msg_header) + sizeof(m.payload);
	m.h.remote_port = port;
	m.h.id = 0x55aa;
	for (int i = 0; i < 4; i++) m.payload[i] = 0x1000u + (u32)i;
	kern_return_t kr = um_mach_msg_trap(&m, MACH_SEND_MSG | MACH_SEND_TIMEOUT, m.h.size, 0, 0, 1000, 0);
	expect(kr == KERN_SUCCESS, "mach_msg send to own port");
	memset(&r, 0, sizeof(r));
	kr = um_mach_msg_trap(&r, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(r), port, 1000, 0);
	expect(kr == KERN_SUCCESS, "mach_msg receive");
	expect(r.h.id == 0x55aa && r.h.size == m.h.size && r.payload[0] == 0x1000 && r.payload[3] == 0x1003,
	       "received id/size/payload");
	/* empty queue: receive times out */
	kr = um_mach_msg_trap(&r, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(r), port, 10, 0);
	expect(kr == MACH_RCV_TIMED_OUT, "receive on an empty port times out");
	/* combined send + receive in one trap */
	m.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
	m.h.remote_port = port;
	m.h.local_port = 0;
	m.h.id = 0x77;
	kr = um_mach_msg_trap(&m, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, m.h.size, sizeof(m), port, 1000, 0);
	expect(kr == KERN_SUCCESS && m.h.id == 0x77, "send+receive in one mach_msg");
	return PASS;
}

/* semaphore_create is a MIG routine of the task subsystem (task.defs, msgh_id 3418) */
struct sem_create_req { struct mach_msg_header h; u8 ndr[8]; s32 policy; s32 value; };
struct sem_create_rep { struct mach_msg_header h; u32 desc_count; struct mach_port_descriptor sem; u8 trailer[64]; };
static const u8 k_ndr[8] = { 0, 0, 0, 0, 1, 0, 0, 0 }; /* NDR_record: little-endian int, ASCII, IEEE float */

static int t_semaphores(void)
{
	mach_port_t task = task_self(), reply = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
	static union { struct sem_create_req q; struct sem_create_rep r; } u;
	memset(&u, 0, sizeof(u));
	u.q.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	u.q.h.size = sizeof(u.q);
	u.q.h.remote_port = task;
	u.q.h.local_port = reply;
	u.q.h.id = 3418;
	memcpy(u.q.ndr, k_ndr, 8);
	u.q.policy = 0; /* SYNC_POLICY_FIFO */
	u.q.value = 0;
	kern_return_t kr = um_mach_msg_trap(&u, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, sizeof(u.q), sizeof(u), reply, 2000, 0);
	expect(kr == KERN_SUCCESS, "semaphore_create RPC (msgh_id 3418) to the task port");
	if (kr) return FAIL;
	expect(u.r.h.id == 3518, "reply id 3518");
	if (!(u.r.h.bits & MACH_MSGH_BITS_COMPLEX)) {
		um_printf("    MIG error reply, RetCode=%d\n", *(s32 *)((u8 *)&u + 32));
		expect(0, "complex reply with a semaphore port");
		return FAIL;
	}
	mach_port_t sem = u.r.sem.name;
	expect(u.r.desc_count == 1 && sem != 0, "semaphore port descriptor");
	expect(um_mach_trap(MACH_semaphore_signal_trap, sem, 0, 0, 0, 0) == KERN_SUCCESS, "semaphore_signal");
	expect(um_mach_trap(MACH_semaphore_wait_trap, sem, 0, 0, 0, 0) == KERN_SUCCESS, "semaphore_wait after signal");
	u64 t0 = um_rdtsc();
	kr = (kern_return_t)um_mach_trap(MACH_semaphore_timedwait_trap, sem, 0, 20000000, 0, 0);
	expect(kr == KERN_OPERATION_TIMED_OUT, "semaphore_timedwait(20 ms) times out");
	um_printf("    timedwait took %lu Mcycles\n", (um_rdtsc() - t0) >> 20);
	return PASS;
}

/* ======================= 5. bsdthread (pthread kext ABI) ======================= */
static volatile u64 g_thr_flag, g_thr_tid;
static u8 g_thr_stack[64 * 1024] __attribute__((aligned(16)));
static u8 g_thr_pthread[8192] __attribute__((aligned(4096)));

static void thread_fn(void *arg)
{
	g_thr_tid = (u64)sys0(SYS_thread_selfid);
	__atomic_store_n(&g_thr_flag, (u64)arg, __ATOMIC_SEQ_CST);
}

static int t_bsdthread(void)
{
	long r = sys6(SYS_bsdthread_register, um_thread_start, um_wqthread_start, sizeof(g_thr_pthread), 0, 0, 0);
	if (r == -ENOSYS || r == -ENOTSUP) { skip_reason("bsdthread_register unsupported (no pthread kext)"); return SKIP; }
	expect(r >= 0, "bsdthread_register");
	if (r < 0) { um_printf("    bsdthread_register = %ld\n", r); return FAIL; }
	um_printf("    pthread kext features 0x%lx\n", r);
	u64 main_tid = (u64)sys0(SYS_thread_selfid);
	r = sys5(SYS_bsdthread_create, thread_fn, 0x7e57, g_thr_stack + sizeof(g_thr_stack), g_thr_pthread, PTHREAD_START_CUSTOM);
	expect(r >= 0, "bsdthread_create (PTHREAD_START_CUSTOM)");
	if (r < 0) { um_printf("    bsdthread_create = %ld\n", r); return FAIL; }
	for (int i = 0; i < 2000 && !__atomic_load_n(&g_thr_flag, __ATOMIC_SEQ_CST); i++)
		um_sleep_ms(1);
	expect(g_thr_flag == 0x7e57, "new thread ran func(arg)");
	expect(g_thr_tid != 0 && g_thr_tid != main_tid, "thread_selfid differs from the main thread");
	return PASS;
}

/* ======================= 6. processes ======================= */
static char *k_envp[] = { "XNU_UM=1", 0 };

static int wait_child(long pid, int *status)
{
	*status = -1;
	long r;
	do r = sys4(SYS_wait4, pid, status, 0, 0); while (r == -EINTR);
	return r == pid ? 0 : -1;
}

static int t_fork_wait(void)
{
	long pid = um_fork();
	expect(pid >= 0, "fork");
	if (pid < 0) return FAIL;
	if (pid == 0) {
		long me = sys0(SYS_getpid), pp = sys0(SYS_getppid);
		um_exit(me > 1 && pp == 1 ? 33 : 34);
	}
	int st;
	expect(wait_child(pid, &st) == 0, "wait4 returns the child pid");
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 33, "child saw getppid()==1 and exited 33");
	expect(sys4(SYS_wait4, -1, &st, 0, 0) == -ECHILD, "no more children -> ECHILD");
	return PASS;
}

static int t_execve(void)
{
	long pid = um_fork();
	if (pid < 0) { expect(0, "fork"); return FAIL; }
	if (pid == 0) {
		char *argv[] = { "/bin/hello", "42", "from-execve", 0 };
		long r = sys3(SYS_execve, "/bin/hello", argv, k_envp);
		um_printf("    execve failed: %ld\n", r);
		um_exit(99);
	}
	int st;
	expect(wait_child(pid, &st) == 0 && WIFEXITED(st), "child exited");
	expect(WEXITSTATUS(st) == 42, "exec'd /bin/hello exited 42");
	return PASS;
}

static int t_posix_spawn(void)
{
	s32 pid = 0;
	char *argv[] = { "/bin/hello", "43", "from-posix_spawn", 0 };
	long r = sys5(SYS_posix_spawn, &pid, "/bin/hello", 0, argv, k_envp);
	expect(r == 0 && pid > 1, "posix_spawn(NULL attributes)");
	if (r) return FAIL;
	int st;
	expect(wait_child(pid, &st) == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 43, "spawned /bin/hello exited 43");
	return PASS;
}

/* fork + execve + wait4, 100 times: exercises proc/task/thread/map creation and teardown on every exec */
static int t_fork_exec_stress(void)
{
	enum { N = 100 };
	int ok = 0;
	u64 t0 = um_rdtsc();
	for (int i = 0; i < N; i++) {
		int want = 1 + i % 100;
		char num[4];
		num[0] = (char)('0' + want / 100); num[1] = (char)('0' + want / 10 % 10); num[2] = (char)('0' + want % 10); num[3] = 0;
		long pid = um_fork();
		if (pid < 0) { um_printf("    iteration %d: fork failed %ld\n", i, pid); expect(0, "fork"); break; }
		if (pid == 0) {
			char *argv[] = { "/bin/hello", num, "-q", 0 };
			long r = sys3(SYS_execve, "/bin/hello", argv, k_envp);
			um_printf("    iteration %d: execve failed: %ld\n", i, r);
			um_exit(250);
		}
		int st;
		if (wait_child(pid, &st) || !WIFEXITED(st) || WEXITSTATUS(st) != want) {
			um_printf("    iteration %d: pid %ld status 0x%x (want exit %d)\n", i, pid, st, want);
			expect(0, "child exit status");
			break;
		}
		ok++;
	}
	int st;
	expect(sys4(SYS_wait4, -1, &st, 0, 0) == -ECHILD, "no leftover children");
	um_printf("    %d/%d fork+execve+wait4 iterations ok (%lu Mcycles)\n", ok, N, (um_rdtsc() - t0) >> 20);
	expect(ok == N, "all 100 iterations");
	return PASS;
}

/* Dynamic exec path: /bin/dyntest is a PIE MH_EXECUTE with LC_LOAD_DYLINKER /usr/lib/dyld (our own tiny
 * dylinker from tests/userland/dyld/, not Apple's), LC_MAIN and one LC_LOAD_DYLIB (/usr/lib/libumtest.dylib).
 * The kernel maps both and enters the dylinker, which mmaps the dylib, binds, and calls main -> exit 77. */
static int t_exec_dynamic(void)
{
	long pid = um_fork();
	if (pid < 0) { expect(0, "fork"); return FAIL; }
	if (pid == 0) {
		char *argv[] = { "/bin/dyntest", "dyn", 0 };
		long r = sys3(SYS_execve, "/bin/dyntest", argv, k_envp);
		um_printf("    execve(/bin/dyntest) failed: %ld\n", r);
		um_exit(99);
	}
	int st;
	expect(wait_child(pid, &st) == 0, "wait4");
	um_printf("    /bin/dyntest status 0x%x\n", st);
	expect(WIFEXITED(st), "dyntest exited normally (no signal)");
	expect(!WIFEXITED(st) || WEXITSTATUS(st) != 99, "execve of the dynamic executable succeeded");
	expect(!WIFEXITED(st) || WEXITSTATUS(st) != 127, "dylinker did its job (127 = dylinker error, see its message)");
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 77, "dyntest main ran with binds/rebases applied (exit 77)");
	return PASS;
}

/* Shared region: shared_region_check_np(294) + shared_region_map_and_slide_2_np(536) of the synthetic
 * cache that tools/mkcache.c writes to /System/Library/dyld/dyld_shared_cache_x86_64 (XNU on x86_64 macOS
 * enforces that directory, bsd/vm/vm_unix.c scdir_enforce). Runs in a child so a fault cannot take pid 1. */
struct shared_file_np { s32 sf_fd; u32 sf_mappings_count; u32 sf_slide; };
struct shared_file_mapping_slide_np { u64 sms_address, sms_size, sms_file_offset, sms_slide_size, sms_slide_start; s32 sms_max_prot, sms_init_prot; };
#define SR_BASE 0x7FF800000000ul

static int sr_child(void)
{
	u64 a0 = 0, a1 = 0;
	long r0 = sys1(SYS_shared_region_check_np, &a0);
	um_printf("    check_np before map: %ld addr 0x%lx\n", r0, a0);
	if (r0 != 0 && r0 != -ENOMEM && r0 != -EINVAL) return 10;
	long fd = sys3(SYS_open, "/System/Library/dyld/dyld_shared_cache_x86_64", O_RDONLY, 0);
	if (fd < 0) { um_printf("    open cache: %ld\n", fd); return 11; }
	/* like dyld: register the cache's code signature (header codeSignatureOffset/Size) before mapping;
	   with code-signing enforcement every file-backed mapping must be covered (bsd/vm/vm_unix.c) */
	u8 hdr[0x60];
	if (sys3(SYS_read, fd, hdr, sizeof(hdr)) != (long)sizeof(hdr)) return 20;
	struct { s64 fs_file_start; u64 fs_blob_start, fs_blob_size; } fsig = { 0, *(u64 *)(hdr + 0x28), *(u64 *)(hdr + 0x30) };
	long rs = sys3(SYS_fcntl, fd, F_ADDFILESIGS_RETURN, &fsig);
	um_printf("    fcntl(F_ADDFILESIGS_RETURN, sig @0x%lx size %lu): %ld, signed end 0x%lx\n", *(u64 *)(hdr + 0x28),
	          *(u64 *)(hdr + 0x30), rs, (u64)fsig.fs_file_start);
	if (rs) return 21;
	struct shared_file_np sf = { (s32)fd, 2, 0 };
	struct shared_file_mapping_slide_np m[2] = {
		{ SR_BASE, 0x4000, 0, 0, 0, PROT_READ | PROT_EXEC, PROT_READ | PROT_EXEC },
		{ SR_BASE + 0x4000, 0x4000, 0x4000, 0, 0, PROT_READ | PROT_WRITE, PROT_READ | PROT_WRITE },
	};
	long r = sys4(SYS_shared_region_map_and_slide_2_np, 1, &sf, 2, m);
	um_printf("    map_and_slide_2_np: %ld (slide %u)\n", r, sf.sf_slide);
	if (r == -EPERM) return 12;
	if (r) return 13;
	long r1 = sys1(SYS_shared_region_check_np, &a1);
	um_printf("    check_np after map: %ld addr 0x%lx\n", r1, a1);
	if (r1 || a1 != SR_BASE) return 14;
	const u8 *b = (const u8 *)a1;
	if (memcmp(b, "dyld_v1  x86_64", 16)) return 15;
	for (int i = 0; i < 16; i++) if (b[0x58 + i] != 0xa0 + i) return 16;
	if (strcmp((const char *)b + 0x1000, "xnu-um synthetic shared cache")) return 17;
	u64 *d = (u64 *)(b + 0x4000);
	for (int i = 0; i < 0x4000 / 8; i += 97) if (d[i] != (u64)i * 0x0101010101010101ul) return 18;
	d[1] = 0x1234;    /* the data mapping is copy-on-write for this task */
	if (d[1] != 0x1234) return 19;
	sys1(SYS_close, fd);
	return 0;
}

static int t_shared_region(void)
{
	static const char *const why[] = {
		[10] = "check_np before map: unexpected error", [11] = "open /System/Library/dyld/dyld_shared_cache_x86_64",
		[12] = "map_and_slide_2_np EPERM (root vnode / uid / SF_RESTRICTED / mount / scdir parent check)",
		[13] = "map_and_slide_2_np failed (EINVAL: e.g. mapping not covered by a code signature)", [14] = "check_np after map: not 0 / not at SHARED_REGION_BASE_X86_64",
		[15] = "cache header magic not visible", [16] = "cache header uuid", [17] = "text mapping contents",
		[18] = "data mapping contents", [19] = "write to the COW data mapping", [20] = "read cache header",
		[21] = "fcntl(F_ADDFILESIGS_RETURN) rejected the ad-hoc cache signature",
	};
	long pid = um_fork();
	if (pid < 0) { expect(0, "fork"); return FAIL; }
	if (pid == 0) um_exit(sr_child());
	int st;
	expect(wait_child(pid, &st) == 0, "wait4");
	expect(WIFEXITED(st), "child exited normally (no signal)");
	if (WIFEXITED(st) && WEXITSTATUS(st)) {
		int c = WEXITSTATUS(st);
		expect(0, c < (int)(sizeof(why) / sizeof(why[0])) && why[c] ? why[c] : "unknown step");
	}
	return PASS;
}

/* ======================= 7. signals ======================= */
static volatile int g_usr1, g_segv, g_trap;
static volatile u64 g_segv_addr;
static u8 *volatile g_ro_page;

static void on_usr1(int sig, struct siginfo *si, void *uc) { (void)si; (void)uc; if (sig == SIGUSR1) g_usr1++; }

static void on_segv(int sig, struct siginfo *si, void *vuc)
{
	struct ucontext64 *uc = vuc;
	struct mcontext64_head *mc = (struct mcontext64_head *)uc->uc_mcontext64;
	g_segv_addr = mc ? mc->faultvaddr : 0;
	if ((sig == SIGSEGV || sig == SIGBUS) && (u8 *)si->si_addr == g_ro_page) {
		g_segv++;
		sys3(SYS_mprotect, g_ro_page, 4096, PROT_READ | PROT_WRITE); /* the store is retried */
	}
}

static void on_trap(int sig, struct siginfo *si, void *vuc)
{
	(void)si;
	struct ucontext64 *uc = vuc;
	struct mcontext64_head *mc = (struct mcontext64_head *)uc->uc_mcontext64;
	if (sig == SIGTRAP && mc) {
		g_trap++;
		mc->rbx = 0x5ca1ab1e; /* sigreturn must restore this into the interrupted context */
	}
}

static long set_handler(int sig, void (*h)(int, struct siginfo *, void *))
{
	struct __sigaction sa = { (void *)h, (void *)um_sigtramp, 0, SA_SIGINFO };
	struct sigaction_old old;
	return sys3(SYS_sigaction, sig, &sa, &old);
}

static int t_signals(void)
{
	expect(set_handler(SIGUSR1, on_usr1) == 0, "sigaction(SIGUSR1)");
	expect(sys2(SYS_kill, sys0(SYS_getpid), SIGUSR1) == 0, "kill(self, SIGUSR1)");
	for (int i = 0; i < 100 && !g_usr1; i++) um_sleep_ms(1);
	expect(g_usr1 == 1, "SIGUSR1 handler ran once, sigreturn resumed");
	/* SIGSEGV on a read-only page: handler fixes the protection, the store is retried */
	g_ro_page = um_mmap(0, 4096, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	expect(g_ro_page != MAP_FAILED, "mmap RO page");
	expect(set_handler(SIGSEGV, on_segv) == 0 && set_handler(SIGBUS, on_segv) == 0, "sigaction(SIGSEGV/SIGBUS)");
	*(volatile u8 *)g_ro_page = 0x42;
	expect(g_segv == 1 && g_ro_page[0] == 0x42, "write fault -> handler -> mprotect -> retried store");
	expect(g_segv_addr == (u64)g_ro_page, "mcontext es.faultvaddr is the fault address");
	/* SIGTRAP: the handler rewrites rbx in the Darwin mcontext; sigreturn must load it */
	expect(set_handler(SIGTRAP, on_trap) == 0, "sigaction(SIGTRAP)");
	int rbx = um_int3_rbx();
	expect(g_trap == 1 && (u32)rbx == 0x5ca1ab1eu, "sigreturn restores a modified ucontext (rbx)");
	return PASS;
}

/* ======================= 8. pipes, kqueue, select, time, commpage ======================= */
static int t_pipe(void)
{
	int fds[2];
	expect(um_pipe(fds) == 0 && fds[0] >= 0 && fds[1] >= 0 && fds[0] != fds[1], "pipe() returns two fds");
	char b[16];
	expect(sys3(SYS_write, fds[1], "pipe!", 5) == 5, "write into the pipe");
	expect(sys3(SYS_read, fds[0], b, sizeof(b)) == 5 && !memcmp(b, "pipe!", 5), "read from the pipe");
	/* across fork */
	long pid = um_fork();
	if (pid == 0) {
		sys3(SYS_write, fds[1], "child", 5);
		um_exit(0);
	}
	expect(sys3(SYS_read, fds[0], b, 5) == 5 && !memcmp(b, "child", 5), "data from a forked child");
	int st;
	wait_child(pid, &st);
	sys1(SYS_close, fds[0]);
	sys1(SYS_close, fds[1]);
	return PASS;
}

static int t_kqueue(void)
{
	long kq = sys0(SYS_kqueue);
	expect(kq >= 0, "kqueue()");
	if (kq < 0) return FAIL;
	int fds[2];
	um_pipe(fds);
	struct kevent ch[2], ev[4];
	memset(ch, 0, sizeof(ch));
	ch[0].ident = (u64)fds[0]; ch[0].filter = EVFILT_READ; ch[0].flags = EV_ADD | EV_ENABLE;
	ch[1].ident = 7; ch[1].filter = EVFILT_TIMER; ch[1].flags = EV_ADD | EV_ONESHOT; ch[1].data = 20; /* ms */
	struct timespec zero = { 0, 0 }, two = { 2, 0 };
	expect(sys6(SYS_kevent, kq, ch, 2, ev, 4, &zero) == 0, "register EVFILT_READ + EVFILT_TIMER, nothing ready");
	/* let the timer fall due before the write (select with no fds = sleep): both events are then pending in the
	   next call, the case that made this test flaky under host load */
	struct timeval nap = { 0, 40000, 0 };
	sys5(SYS_select, 0, 0, 0, 0, &nap);
	sys3(SYS_write, fds[1], "xyz", 3);
	/* under host load the 20 ms timer can be due already: it may come back in the same call, before or after the
	   READ event, so look at every returned event (ev[0] is not necessarily READ; a timer seen here is not
	   reported again, it is EV_ONESHOT) */
	long n = sys6(SYS_kevent, kq, 0, 0, ev, 4, &two);
	int rd = 0, timer = 0;
	for (long k = 0; k < n; k++) {
		rd |= ev[k].filter == EVFILT_READ && ev[k].ident == (u64)fds[0] && ev[k].data == 3;
		timer |= ev[k].filter == EVFILT_TIMER && ev[k].ident == 7;
	}
	expect(n >= 1 && rd, "EVFILT_READ fires with data=3");
	char b[3];
	sys3(SYS_read, fds[0], b, 3);
	for (int i = 0; i < 3 && !timer; i++) {
		n = sys6(SYS_kevent, kq, 0, 0, ev, 4, &two);
		for (long k = 0; k < n; k++) timer |= ev[k].filter == EVFILT_TIMER && ev[k].ident == 7;
	}
	expect(timer, "EVFILT_TIMER (20 ms) fires");
	sys1(SYS_close, fds[0]);
	sys1(SYS_close, fds[1]);
	sys1(SYS_close, kq);
	return PASS;
}

static int t_select(void)
{
	int fds[2];
	um_pipe(fds);
	struct fd_set rs;
	struct timeval tv = { 0, 10000, 0 };
	memset(&rs, 0, sizeof(rs));
	rs.bits[fds[0] / 32] |= 1 << (fds[0] % 32);
	expect(sys5(SYS_select, fds[0] + 1, &rs, 0, 0, &tv) == 0, "select times out on an empty pipe");
	sys3(SYS_write, fds[1], "s", 1);
	memset(&rs, 0, sizeof(rs));
	rs.bits[fds[0] / 32] |= 1 << (fds[0] % 32);
	tv.tv_sec = 1; tv.tv_usec = 0;
	expect(sys5(SYS_select, fds[0] + 1, &rs, 0, 0, &tv) == 1 && (rs.bits[fds[0] / 32] & (1 << (fds[0] % 32))), "select reports the readable fd");
	sys1(SYS_close, fds[0]);
	sys1(SYS_close, fds[1]);
	return PASS;
}

static u64 commpage_abs_time(int *ok)
{
	volatile u32 *gen = (volatile u32 *)COMM_PAGE_NT_GENERATION;
	for (int tries = 0; tries < 1000000; tries++) {
		u32 g = *gen;
		if (!g) continue;
		u64 tsc = um_rdtsc();
		u64 d = (tsc - *(volatile u64 *)COMM_PAGE_NT_TSC_BASE) << (*(volatile u32 *)COMM_PAGE_NT_SHIFT & 0x1f);
		u64 ns = (u64)(((__uint128_t)d * *(volatile u32 *)COMM_PAGE_NT_SCALE) >> 32) + *(volatile u64 *)COMM_PAGE_NT_NS_BASE;
		if (g == *gen) { *ok = 1; return ns; }
	}
	*ok = 0;
	return 0;
}

static int t_time(void)
{
	struct timeval tv = { 0, 0, 0 };
	u64 mabs = 0;
	expect(sys3(SYS_gettimeofday, &tv, 0, &mabs) == 0, "gettimeofday(tp, NULL, &mach_absolute_time)");
	um_printf("    gettimeofday: %ld.%06d s, kernel mach_absolute_time %lu\n", tv.tv_sec, tv.tv_usec, mabs);
	expect(tv.tv_sec > 1600000000 && tv.tv_usec >= 0 && tv.tv_usec < 1000000, "wall clock is plausible (after 2020)");
	int ok;
	u64 a = commpage_abs_time(&ok);
	expect(ok, "commpage nanotime generation is nonzero");
	if (!ok) return FAIL;
	um_sleep_ms(20);
	u64 b = commpage_abs_time(&ok);
	um_printf("    commpage mach_absolute_time %lu -> %lu (+%lu ns over a 20 ms select)\n", a, b, b - a);
	expect(b > a && b - a >= 15000000ul && b - a < 2000000000ul, "commpage time advances ~20 ms");
	expect(a >= mabs && a - mabs < 5000000000ul, "commpage time agrees with the kernel's mach_absolute_time");
	return PASS;
}

static int t_commpage(void)
{
	const char *sig = (const char *)COMM_PAGE_SIGNATURE;
	u64 caps = *(volatile u64 *)COMM_PAGE_CPU_CAPABILITIES64;
	u16 ver = *(volatile u16 *)COMM_PAGE_VERSION;
	u8 ncpus = *(volatile u8 *)COMM_PAGE_NCPUS;
	char s[17];
	memcpy(s, sig, 16);
	s[16] = 0;
	um_printf("    signature \"%s\" version %u cpu_capabilities 0x%lx ncpus %u\n", s, ver, caps, ncpus);
	expect(!memcmp(sig, "commpage 64-bit", 15), "signature \"commpage 64-bit\"");
	expect(ver >= 14, "commpage version >= 14");
	expect((caps & k64Bit) && (caps & kHasSSE2), "cpu_capabilities has k64Bit and kHasSSE2");
	expect(ncpus >= 1, "ncpus >= 1");
	return PASS;
}

/* ======================= runner ======================= */
int um_main(int argc, char **argv, char **envp)
{
	(void)envp;
	long fd = sys3(SYS_open, "/dev/console", O_RDWR | O_NOCTTY, 0);
	if (fd >= 0) {
		sys2(SYS_dup2, fd, 0);
		sys2(SYS_dup2, fd, 1);
		sys2(SYS_dup2, fd, 2);
		um_out_fd = 1;
	}
	um_printf("xnu-um-userland: Darwin x86_64 conformance suite (static Mach-O, raw syscalls) argc=%d argv[0]=%s console fd=%ld\n",
	          argc, argc ? argv[0] : "-", fd);
	load_skiplist();
	run("basic.write_getpid", t_basic);
	run("fs.open_read_stat", t_file_read);
	run("fs.create_write_unlink", t_file_write);
	run("fs.getdirentries64", t_getdirentries);
	run("fs.getattrlistbulk", t_getattrlistbulk);
	run("vm.mmap_anon_mprotect", t_mmap_anon);
	run("vm.mmap_file", t_mmap_file);
	run("vm.fault_storm", t_fault_storm);
	run("mach.ports", t_mach_ports);
	run("mach.port_table_grow", t_port_table_grow);
	run("mach.msg_self", t_mach_msg);
	run("mach.semaphores", t_semaphores);
	run("pthread.bsdthread", t_bsdthread);
	run("proc.fork_wait4", t_fork_wait);
	run("proc.execve", t_execve);
	run("proc.posix_spawn", t_posix_spawn);
	run("proc.fork_exec_stress100", t_fork_exec_stress);
	run("proc.exec_dynamic_dylinker", t_exec_dynamic);
	run("vm.shared_region", t_shared_region);
	run("signal.sigaction_sigreturn", t_signals);
	run("ipc.pipe", t_pipe);
	run("ipc.kqueue", t_kqueue);
	run("ipc.select", t_select);
	run("time.gettimeofday_commpage", t_time);
	run("commpage.cpu_capabilities", t_commpage);
	um_printf("xnu-um-userland: DONE pass=%d fail=%d skip=%d\n", g_pass, g_fail, g_skip);
	/* /xnu-um/hold: seconds (decimal) to stay up before halting, so host memory can be sampled at rest */
	long hfd = sys3(SYS_open, "/xnu-um/hold", O_RDONLY, 0);
	if (hfd >= 0) {
		char hb[16] = { 0 };
		long n = sys3(SYS_read, hfd, hb, sizeof(hb) - 1);
		sys1(SYS_close, hfd);
		long secs = 0;
		for (long i = 0; i < n && hb[i] >= '0' && hb[i] <= '9'; i++) secs = secs * 10 + (hb[i] - '0');
		if (secs > 600) secs = 600;
		um_printf("xnu-um-userland: holding %ld s before halt (/xnu-um/hold)\n", secs);
		for (long i = 0; i < secs * 10; i++) um_sleep_ms(100);
	}
	sys2(SYS_reboot, RB_HALT, 0);
	um_printf("xnu-um-userland: reboot(RB_HALT) returned, exiting\n");
	return g_fail ? 1 : 0;
}
