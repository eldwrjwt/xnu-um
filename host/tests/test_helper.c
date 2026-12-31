/*
 * Unit test for P-MTL2 helper spawn (runtime/helper.c) and the helper-side sandbox (runtime/sandbox.c):
 * spawns test-helper-probe (next to this binary) with a small "guest RAM" memfd as fd 4, sends it {irq, doorbell}
 * eventfds over the control socket (the metald CONFIG pattern) and collects its in-sandbox checks.
 * Needs user namespaces (docker: --security-opt seccomp=unconfined); XNU_UM_TEST_REQUIRE_NS=0 tolerates their absence.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "um_helper.h"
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
out:
	close(leak);
	printf("test-helper: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
