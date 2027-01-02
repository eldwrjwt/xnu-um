/*
 * Unit test for helper spawn (core/helper.c) and the helper-side sandbox (core/sandbox.c):
 * spawns test-helper-probe (next to this binary) with a small "guest RAM" memfd as fd 4, sends it {irq, doorbell}
 * eventfds over the control socket (a CONFIG message) and collects its in-sandbox checks.
 * Needs user namespaces (docker: --security-opt seccomp=unconfined); XNU_UM_TEST_REQUIRE_NS=0 tolerates their absence.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "um_helper.h"
#include "../dev/pci/umpci_host.h"
#include "../dev/pci/umpci_wsl.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int um_verbose = 1;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static int fails, checks;
#define CHECK(c, ...)                                         \
	do {                                                      \
		checks++;                                             \
		if (!(c)) {                                           \
			fails++;                                          \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);       \
			printf(__VA_ARGS__);                              \
			printf("\n");                                     \
		}                                                     \
	} while (0)

struct st {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	struct um_helper *h;
	int done, exited, wstatus, events, probe_fails, probe_oks, kick_wanted, got_fd_ok;
};

static void on_event(void *ctx, uint64_t count)
{
	struct st *s = ctx;
	(void)count;
	pthread_mutex_lock(&s->mu);
	s->events++;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
}

static void on_msg(void *ctx, const void *buf, size_t len, const int *fds, int nfds)
{
	struct st *s = ctx;
	char m[600];
	snprintf(m, sizeof(m), "%.*s", (int)len, (const char *)buf);
	pthread_mutex_lock(&s->mu);
	if (!strncmp(m, "FAIL", 4)) {
		s->probe_fails++;
		printf("  probe: %s\n", m);
	} else if (!strncmp(m, "ok", 2)) {
		s->probe_oks++;
		if (um_verbose > 1)
			printf("  probe: %s\n", m);
	} else if (!strncmp(m, "info", 4)) {
		printf("  probe: %s\n", m);
	} else if (!strcmp(m, "kick-me")) {
		s->kick_wanted = 1;
	} else if (!strncmp(m, "fd ", 3)) {
		char b[32] = "";
		if (nfds == 1 && pread(fds[0], b, 17, 0) == 17 && !memcmp(b, "MEMFD-FROM-HELPER", 17))
			s->got_fd_ok = 1;
	} else if (!strncmp(m, "done ", 5)) {
		s->done = 1;
		printf("  probe: %s\n", m);
	}
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
}

static void on_exit_cb(void *ctx, int ws)
{
	struct st *s = ctx;
	pthread_mutex_lock(&s->mu);
	s->exited = 1;
	s->wstatus = ws;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
}

/* wait until *flag != 0 or 10 s */
static int wait_for(struct st *s, int *flag)
{
	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += 10;
	pthread_mutex_lock(&s->mu);
	int r = 0;
	while (!*flag && r != ETIMEDOUT)
		r = pthread_cond_timedwait(&s->cv, &s->mu, &dl);
	int v = *flag;
	pthread_mutex_unlock(&s->mu);
	return v;
}

static void st_init(struct st *s)
{
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->mu, NULL);
	pthread_cond_init(&s->cv, NULL);
}

static ino_t ns_ino(const char *path)
{
	struct stat st;
	return stat(path, &st) ? 0 : st.st_ino;
}

/* the libraries a dynamic probe needs, as the PCI slot's root lists them */
static const char *const g_libs[] = { "/usr/lib64", "/usr/lib/x86_64-linux-gnu", "/usr/lib/aarch64-linux-gnu", "/lib64",
	"/lib/x86_64-linux-gnu", "/lib/aarch64-linux-gnu", "/lib/ld-linux-aarch64.so.1", "/etc/ld.so.cache", NULL };
static const char *const g_links[] = { "/lib", NULL };

/* one probe in a minimal root; 0 and the probe's result, or the spawn's -errno */
static int root_spawn(const struct um_helper_root *rt, const char *const *argv, struct st *s)
{
	const char *why = NULL;
	st_init(s);
	struct um_helper_cfg c = { .name = "test-helper-probe", .argv = argv, .watch_fd = -1, .require_ns = 1, .root = rt,
	                           .on_msg = on_msg, .on_exit = on_exit_cb, .ctx = s };
	int r = um_helper_spawn(&c, &s->h, &why);
	if (r) {
		printf("  root spawn refused: %d (%s)\n", r, why ? why : "?");
		return r;
	}
	CHECK(wait_for(s, &s->done), "root probe did not finish");
	CHECK(wait_for(s, &s->exited), "root probe: no on_exit");
	um_helper_stop(s->h);
	return 0;
}

static int copy_file(const char *from, const char *to, mode_t mode)
{
	char b[65536];
	int i = open(from, O_RDONLY | O_CLOEXEC), o = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode), r = 0;
	ssize_t n;
	while (i >= 0 && o >= 0 && (n = read(i, b, sizeof(b))) > 0)
		if (write(o, b, (size_t)n) != n)
			r = -1;
	r = i < 0 || o < 0 ? -1 : r;
	if (i >= 0)
		close(i);
	if (o >= 0)
		close(o);
	return r;
}

/* 7: the PCI slot's wsl= key and what it adds to the device's root (dev/pci/umpci_wsl.h; pure, no spawn) */
static int g_dxg_calls;
static int dxg_yes(const char *p)
{
	g_dxg_calls++;
	return strcmp(p, UMPCI_WSL_DXG) == 0;
}
static int dxg_no(const char *p)
{
	(void)p;
	g_dxg_calls++;
	return 0;
}

static void wsl_cases(void)
{
	int on = 7;
	CHECK(umpci_wsl_key("1", &on) == 0 && on == 1, "wsl=1 not taken");
	CHECK(umpci_wsl_key("0", &on) == 0 && on == 0, "wsl=0 not taken");
	static const char *const bad[] = { "", "2", "01", "10", "true", "yes", " 1", "1 " };
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		on = 7;
		CHECK(umpci_wsl_key(bad[i], &on) == -EINVAL && on == 7, "wsl=\"%s\" not refused", bad[i]);
	}
	CHECK(umpci_wsl_key(NULL, &on) == -EINVAL, "wsl without a value not refused");
	const struct umpci_open_opts dflt = { 0 };
	CHECK(dflt.wsl == 0, "wsl not off by default");

	/* off: nothing added and nothing looked at, whatever the host has */
	const char *ro[8] = { "/usr/lib64", NULL }, *dev[4] = { "/dev/dri/renderD128", NULL };
	int nr = 1, nd = 1;
	g_dxg_calls = 0;
	CHECK(umpci_wsl_root(0, dxg_yes, ro, &nr, 8, dev, &nd, 3) == 0 && nr == 1 && nd == 1 && ro[1] == NULL &&
	      dev[1] == NULL && g_dxg_calls == 0, "wsl=0 changed the root (%d ro, %d dev, %d calls)", nr, nd, g_dxg_calls);
	/* on, no /dev/dxg: refused, nothing added */
	CHECK(umpci_wsl_root(1, dxg_no, ro, &nr, 8, dev, &nd, 3) == -ENODEV && nr == 1 && nd == 1 && ro[1] == NULL &&
	      dev[1] == NULL, "wsl=1 without /dev/dxg not refused");
	CHECK(umpci_wsl_root(1, NULL, ro, &nr, 8, dev, &nd, 3) == -ENODEV && nr == 1 && nd == 1,
	    "wsl=1 without a check not refused");
	/* on, no room: refused, nothing added */
	CHECK(umpci_wsl_root(1, dxg_yes, ro, &nr, 2, dev, &nd, 3) == -E2BIG && nr == 1 && nd == 1,
	    "wsl=1 without room for the folders not refused");
	CHECK(umpci_wsl_root(1, dxg_yes, ro, &nr, 8, dev, &nd, 1) == -E2BIG && nr == 1 && nd == 1,
	    "wsl=1 without room for the device not refused");
	/* on: /dev/dxg and the two folders, after what was there */
	CHECK(umpci_wsl_root(1, dxg_yes, ro, &nr, 8, dev, &nd, 3) == 0 && nr == 3 && nd == 2 &&
	      !strcmp(dev[1], "/dev/dxg") && !strcmp(ro[1], "/usr/lib/wsl/lib") && !strcmp(ro[2], "/usr/lib/wsl/drivers") &&
	      !strcmp(ro[0], "/usr/lib64") && !strcmp(dev[0], "/dev/dri/renderD128"), "wsl=1 root additions wrong");
	CHECK(!strcmp(UMPCI_WSL_LDPATH, "LD_LIBRARY_PATH=/usr/lib/wsl/lib"), "wsl=1 library path wrong");
	CHECK(UM_HELPER_ROOT_MAX_DEV >= 3, "no room for a render node, udmabuf and /dev/dxg");
}

/* 6: no optional directory (the root as before); cache and drv; the refusals */
static void root_cases(void)
{
	char exe[4096], base[4096], cache[4200], c755[4200], link[4200], drv[4200], d775[4200], f[4300], top[256];
	struct st s;
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	CHECK(n > 0, "readlink /proc/self/exe");
	if (n <= 0)
		return;
	exe[n] = 0;
	*strrchr(exe, '/') = 0;
	snprintf(top, sizeof(top), "%.*s", (int)strcspn(exe + 1, "/"), exe + 1);
	CHECK(strlen(exe) <= 2048, "test directory path too long");
	if (strlen(exe) > 2048)
		return;
	snprintf(base, sizeof(base), "%.2048s/rootdirs-XXXXXX", exe);
	CHECK(mkdtemp(base) != NULL, "mkdtemp %s", base);
	snprintf(cache, sizeof(cache), "%s/cache", base);
	snprintf(c755, sizeof(c755), "%s/cache755", base);
	snprintf(link, sizeof(link), "%s/link", base);
	snprintf(drv, sizeof(drv), "%s/drv", base);
	snprintf(d775, sizeof(d775), "%s/drv775", base);
	CHECK(mkdir(cache, 0700) == 0 && mkdir(c755, 0700) == 0 && chmod(c755, 0755) == 0 && symlink("cache", link) == 0 &&
	      mkdir(drv, 0700) == 0 && chmod(drv, 0755) == 0 && mkdir(d775, 0700) == 0 && chmod(d775, 0775) == 0,
	      "root case dirs under %s", base);
	snprintf(f, sizeof(f), "%s/f", drv);
	int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	CHECK(fd >= 0 && write(fd, "DRV", 3) == 3, "drv file");
	if (fd >= 0)
		close(fd);
	snprintf(f, sizeof(f), "%s/test-helper-probe", exe);
	char prog[4300];
	snprintf(prog, sizeof(prog), "%s/prog", cache);
	CHECK(copy_file(f, prog, 0700) == 0, "copy the probe into the cache dir");

	/* a: neither: only the executable's top directory, /dev and the library entries; no /cache */
	struct um_helper_root r0 = { .ro = g_libs, .links = g_links };
	const char *a0[] = { "root", "none", top, "dev", "usr", "lib", "lib64", "etc", NULL };
	CHECK(root_spawn(&r0, a0, &s) == 0 && s.probe_fails == 0 && WIFEXITED(s.wstatus) && WEXITSTATUS(s.wstatus) == 0,
	      "root without optional dirs: %d probe failures, status %#x", s.probe_fails, s.wstatus);

	/* b: cache at /cache, drv at its path */
	struct um_helper_root r1 = { .ro = g_libs, .links = g_links, .rw_dir = cache, .rw_at = "/cache", .ro_dir = drv };
	const char *a1[] = { "root", "dirs", drv, NULL };
	CHECK(root_spawn(&r1, a1, &s) == 0 && s.probe_fails == 0 && WIFEXITED(s.wstatus) && WEXITSTATUS(s.wstatus) == 0,
	      "root with cache and drv: %d probe failures, status %#x", s.probe_fails, s.wstatus);
	char t[16] = "";
	snprintf(f, sizeof(f), "%s/t", cache);
	fd = open(f, O_RDONLY | O_CLOEXEC);
	CHECK(fd >= 0 && read(fd, t, 8) == 8 && !memcmp(t, "cache-ok", 8), "the probe's /cache/t is not in the directory");
	if (fd >= 0)
		close(fd);

	/* c: refusals (each spawn fails, no process) */
	const char *ax[] = { "root", "none", NULL };
	struct um_helper_root rb = r1;
	rb.rw_dir = c755;
	CHECK(root_spawn(&rb, ax, &s) == -EPERM, "cache mode 0755 not refused");
	rb.rw_dir = link;
	CHECK(root_spawn(&rb, ax, &s) == -ELOOP, "cache as a symlink not refused with ELOOP");
	char slash[4300];
	snprintf(slash, sizeof(slash), "%s/", cache);
	rb.rw_dir = slash;
	CHECK(root_spawn(&rb, ax, &s) == -EINVAL, "cache with a slash at the end not refused");
	const char *const foreign[] = { "/root", "/var/cache/ldconfig", "/var/cache/apt/archives/partial",
		"/var/lib/apt/lists/partial", "/var/lib/private", NULL };
	const char *fo = NULL;
	struct stat st;
	for (int i = 0; foreign[i] && !fo; i++)
		if (lstat(foreign[i], &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700 && st.st_uid != getuid())
			fo = foreign[i];
	CHECK(fo != NULL, "no 0700 directory of another owner on this host to test the owner check with");
	if (fo) {
		rb.rw_dir = fo;
		CHECK(root_spawn(&rb, ax, &s) == -EPERM, "cache of another owner (%s) not refused", fo);
	}
	rb.rw_dir = cache;
	rb.rw_at = NULL;
	CHECK(root_spawn(&rb, ax, &s) == -EINVAL, "rw_dir without rw_at not refused");
	rb = r1;
	rb.ro_dir = "/";
	CHECK(root_spawn(&rb, ax, &s) == -EINVAL, "drv / not refused");
	rb.ro_dir = "/proc";
	CHECK(root_spawn(&rb, ax, &s) == -EPERM, "drv at a mount root (/proc) not refused");
	rb.ro_dir = d775;
	CHECK(root_spawn(&rb, ax, &s) == -EPERM, "drv writable by the group not refused");
	rb.ro_dir = "/usr/lib/x86_64-linux-gnu";
	CHECK(access(rb.ro_dir, F_OK) || root_spawn(&rb, ax, &s) == -EEXIST, "drv at a path the root already binds not refused");
	printf("minimal root: optional directories checked under %s\n", base);
}

int main(void)
{
	const char *rn = getenv("XNU_UM_TEST_REQUIRE_NS");
	int require_ns = !rn || strcmp(rn, "0");
	if (getenv("XNU_UM_TEST_VERBOSE"))
		um_verbose = 2;
	const uint64_t ram = 1 << 20;
	int ramfd = memfd_create("test-ram", 0); /* no CLOEXEC, like the runtime's guest RAM */
	CHECK(ramfd >= 0 && ftruncate(ramfd, (off_t)ram) == 0, "memfd");
	CHECK(pwrite(ramfd, "RUNTIME!", 8, 0) == 8, "pwrite");
	int leak = dup(ramfd); /* a stray inheritable fd: must not reach the helper */
	setenv("XNU_UM_PROBE_X", "1", 1); /* not passed: pass_host_env is 0 */
	setenv("HOME", "/root", 1);

	/* 1. full probe */
	struct st s;
	st_init(&s);
	char rambuf[32];
	snprintf(rambuf, sizeof(rambuf), "%llu", (unsigned long long)ram);
	const char *argv[] = { "full", rambuf, NULL };
	const char *env[] = { "PROBE_CFG=yes", NULL };
	int irq = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), door = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	CHECK(irq >= 0 && door >= 0, "eventfd");
	struct um_helper_cfg cfg = {
		.name = "test-helper-probe", .argv = argv, .env = env, .fds = &ramfd, .nfds = 1, .watch_fd = irq,
		.rlimit_data = 64ull << 20, .oom_score_adj = 500, .require_ns = require_ns,
		.on_event = on_event, .on_msg = on_msg, .on_exit = on_exit_cb, .ctx = &s,
	};
	const char *why = NULL;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int r = um_helper_spawn(&cfg, &s.h, &why);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK(r == 0, "spawn: %d (%s): %s", r, strerror(-r), why ? why : "?");
	if (r)
		goto out;
	printf("spawn: %.2f ms, pid %d, isolated %d\n",
	       (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6, (int)um_helper_pid(s.h),
	       um_helper_isolated(s.h));
	CHECK(um_helper_isolated(s.h) || !require_ns, "not isolated");
	const int isolated = um_helper_isolated(s.h);
	if (um_helper_isolated(s.h)) {
		char p[64];
		snprintf(p, sizeof(p), "/proc/%d/ns/net", (int)um_helper_pid(s.h));
		ino_t hn = ns_ino(p), mn = ns_ino("/proc/self/ns/net");
		CHECK(hn && mn && hn != mn, "net namespace not separate (%lu %lu)", (unsigned long)hn, (unsigned long)mn);
		snprintf(p, sizeof(p), "/proc/%d/ns/user", (int)um_helper_pid(s.h));
		hn = ns_ino(p);
		mn = ns_ino("/proc/self/ns/user");
		CHECK(hn && mn && hn != mn, "user namespace not separate");
	}
	{
		char p[64], b[16] = "";
		snprintf(p, sizeof(p), "/proc/%d/oom_score_adj", (int)um_helper_pid(s.h));
		int fd = open(p, O_RDONLY);
		if (fd >= 0) {
			(void)!read(fd, b, sizeof(b) - 1);
			close(fd);
		}
		CHECK(atoi(b) == 500, "oom_score_adj '%s'", b);
	}
	int cfd[2] = { irq, door };
	CHECK(um_helper_send(s.h, "config", 6, cfd, 2) == 0, "send config");
	CHECK(wait_for(&s, &s.kick_wanted), "probe never asked for a kick");
	uint64_t one = 1;
	CHECK(write(door, &one, 8) == 8, "doorbell write");
	CHECK(wait_for(&s, &s.events), "no event from the helper");
	CHECK(um_helper_send(s.h, "hello-helper", 12, NULL, 0) == 0, "send");
	CHECK(wait_for(&s, &s.done), "probe did not finish");
	CHECK(wait_for(&s, &s.exited), "no on_exit");
	CHECK(WIFEXITED(s.wstatus) && WEXITSTATUS(s.wstatus) == 0, "probe exit status %#x", s.wstatus);
	CHECK(s.probe_fails == 0, "%d probe checks failed", s.probe_fails);
	CHECK(s.probe_oks >= 40, "only %d probe checks passed", s.probe_oks);
	CHECK(s.got_fd_ok, "fd passing (SCM_RIGHTS) from the helper");
	char b[8] = "";
	CHECK(pread(ramfd, b, 8, 4096) == 8 && !memcmp(b, "HELPER!!", 8), "helper write not visible in RAM memfd");
	um_helper_stop(s.h);
	printf("full probe: %d in-sandbox checks ok, %d failed\n", s.probe_oks, s.probe_fails);

	/* 2. execve after the lock: killed by seccomp (SIGSYS) */
	struct st s2;
	st_init(&s2);
	const char *argv2[] = { "exec", NULL };
	cfg.argv = argv2;
	cfg.ctx = &s2;
	r = um_helper_spawn(&cfg, &s2.h, &why);
	CHECK(r == 0, "spawn exec probe: %d %s", r, why ? why : "?");
	if (!r) {
		CHECK(wait_for(&s2, &s2.exited), "exec probe did not exit");
		CHECK(WIFSIGNALED(s2.wstatus) && WTERMSIG(s2.wstatus) == SIGSYS, "exec probe status %#x (want SIGSYS)",
		      s2.wstatus);
		CHECK(s2.probe_fails == 0, "exec probe reported failures");
		um_helper_stop(s2.h);
	}

	/* 3. stop kills a live helper ("exec" probe locked waits nowhere; use a sleeping one: /bin/sleep via path) */
	struct st s3;
	st_init(&s3);
	const char *argv3[] = { "30", NULL };
	struct um_helper_cfg c3 = { .name = "sleep", .path = "/bin/sleep", .argv = argv3, .watch_fd = -1,
	                            .on_exit = on_exit_cb, .ctx = &s3 };
	r = um_helper_spawn(&c3, &s3.h, &why);
	CHECK(r == 0, "spawn sleep: %d %s", r, why ? why : "?");
	if (!r) {
		um_helper_stop(s3.h);
		CHECK(s3.exited && WIFSIGNALED(s3.wstatus) && WTERMSIG(s3.wstatus) == SIGKILL, "stop: status %#x", s3.wstatus);
	}

	/* 3b. keep_net (the NAT helper only): the host's network namespace, its own user namespace; the same cfg
	   without it (every other helper, the PCI slot's among them: it never sets keep_net) gets its own network */
	for (int keep = 1; keep >= 0; keep--) {
		struct st sk;
		st_init(&sk);
		struct um_helper_cfg ck = { .name = "sleep", .path = "/bin/sleep", .argv = argv3, .watch_fd = -1,
		                            .require_ns = require_ns, .keep_net = keep, .on_exit = on_exit_cb, .ctx = &sk };
		r = um_helper_spawn(&ck, &sk.h, &why);
		CHECK(r == 0, "spawn sleep keep_net=%d: %d %s", keep, r, why ? why : "?");
		if (r)
			continue;
		if (um_helper_isolated(sk.h)) {
			char p[64];
			snprintf(p, sizeof(p), "/proc/%d/ns/net", (int)um_helper_pid(sk.h));
			ino_t hn = ns_ino(p), mn = ns_ino("/proc/self/ns/net");
			CHECK(hn && mn && (keep ? hn == mn : hn != mn), "keep_net=%d: net namespace %lu, ours %lu", keep,
			      (unsigned long)hn, (unsigned long)mn);
			snprintf(p, sizeof(p), "/proc/%d/ns/user", (int)um_helper_pid(sk.h));
			hn = ns_ino(p);
			mn = ns_ino("/proc/self/ns/user");
			CHECK(hn && mn && hn != mn, "keep_net=%d: user namespace not separate", keep);
		}
		um_helper_stop(sk.h);
	}

	/* 4. missing executable and failing exec */
	struct st s4;
	st_init(&s4);
	struct um_helper_cfg c4 = { .name = "xnu-um-nonexistent", .watch_fd = -1, .ctx = &s4 };
	struct um_helper *h4 = NULL;
	r = um_helper_spawn(&c4, &h4, &why);
	CHECK(r == -ENOENT && !h4, "missing helper: %d", r);
	setenv("XNU_UM_NONEXISTENT_PATH", "/proc/self/status", 1); /* exists, not executable */
	r = um_helper_spawn(&c4, &h4, &why);
	CHECK(r < 0 && !h4, "non-executable helper accepted: %d", r);
	int many[5] = { 0, 0, 0, 0, 0 };
	struct um_helper_cfg c5 = { .name = "sleep", .path = "/bin/sleep", .fds = many, .nfds = 5, .watch_fd = -1 };
	r = um_helper_spawn(&c5, &h4, &why);
	CHECK(r == -EINVAL && !h4, "5 inherited fds accepted: %d", r);

	/* 6. the minimal root's optional directories (um_helper.h rw_dir, ro_dir): needs the namespaces */
	if (!isolated && !require_ns)
		printf("minimal root: skipped (no namespaces here; XNU_UM_TEST_REQUIRE_NS=1 runs it)\n");
	else
		root_cases();
	/* 7. the PCI slot's wsl= key (pure) */
	wsl_cases();
out:
	close(leak);
	printf("test-helper: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
