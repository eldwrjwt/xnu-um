/*
 * P-CR2: guest kernel aborts from several vCPUs at once (runtime/abort.c). The kernel formats every panic string into
 * one shared buffer; the k122u repro (25 Dec) showed backtraces under the wrong vCPU's header and a final line that
 * quoted another vCPU's string. Each scenario runs in a child process (um_host_abort exits) with stderr on a pipe.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "../runtime/runtime_int.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- stubs for what abort.c calls ---- */
static __thread uint32_t t_cpu = UINT32_MAX;
static long g_bt_delay_ms;
uint32_t um_cpu_self(void) { return t_cpu; }
static void msleep(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}
void um_backtrace(uint64_t fp, uint64_t sp, int max)
{
	(void)fp; (void)sp; (void)max;
	char b[64];
	msleep(g_bt_delay_ms);      /* the other vCPUs abort while the reporter walks its frames */
	int n = snprintf(b, sizeof(b), "  frame BT-OF-vCPU-%u a\n", t_cpu);
	(void)!write(2, b, (size_t)n);
	msleep(g_bt_delay_ms);
	n = snprintf(b, sizeof(b), "  frame BT-OF-vCPU-%u b\n", t_cpu);
	(void)!write(2, b, (size_t)n);
}
void um_kernel_logs_dump(void)
{
	static const char m[] = "--- kernel msgbuf ---\nTEST-MSGBUF\n--- end ---\n";
	(void)!write(2, m, sizeof(m) - 1);
}
void um_host_exit(int32_t status) { _exit(status & 0xff); }

/* ---- scenario: NV vCPUs, vCPU FIRST aborts first, the rest while it reports, all through one buffer ---- */
#define NV 4
static char g_panicbuf[256];           /* the kernel's shared panic string buffer */
static pthread_mutex_t g_buf_lk = PTHREAD_MUTEX_INITIALIZER;
static const uint32_t FIRST = 3;

static void *vcpu(void *arg)
{
	t_cpu = (uint32_t)(uintptr_t)arg;
	if (t_cpu != FIRST) {
		msleep(20 + 5 * t_cpu);
		/* guest console output from this vCPU while vCPU FIRST reports: held, printed after the report */
		char c[32];
		int n = snprintf(c, sizeof(c), "HELD-CONSOLE-%u\n", t_cpu);
		if (!um_crash_hold_console(c, (uint64_t)n))
			(void)!write(1, "NOT-HELD\n", 9);
	}
	pthread_mutex_lock(&g_buf_lk);
	snprintf(g_panicbuf, sizeof(g_panicbuf), "panic(cpu %u caller 0x1000): reason-%u @test.c:%u\nsecond line %u",
	         t_cpu, t_cpu, t_cpu, t_cpu);
	pthread_mutex_unlock(&g_buf_lk);
	um_host_abort(g_panicbuf);
	return NULL;
}

static void child_concurrent(void)
{
	g_bt_delay_ms = 40;
	um_abort_gather_ms = 100;
	pthread_t th[NV];
	for (uintptr_t i = 0; i < NV; i++)
		pthread_create(&th[i], NULL, vcpu, (void *)i);
	for (;;)
		pause();
}

static void child_simple(const char *msg)
{
	t_cpu = 1;
	um_abort_gather_ms = 0;
	um_host_abort(msg);
}

/* run fn(arg) in a child with stderr on a pipe; returns the exit status, output in out */
static int run_child(void (*fn)(const char *), const char *arg, char *out, size_t cap)
{
	int p[2];
	if (pipe(p))
		return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(p[1], 1);   /* guest console (held text) and the report share the stream, as in a run log */
		dup2(p[1], 2);
		close(p[0]);
		close(p[1]);
		fn(arg);
		_exit(99);
	}
	close(p[1]);
	size_t k = 0;
	ssize_t r;
	while (k + 1 < cap && (r = read(p[0], out + k, cap - 1 - k)) > 0)
		k += (size_t)r;
	out[k] = 0;
	close(p[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static void fn_concurrent(const char *a) { (void)a; child_concurrent(); }
static void fn_simple(const char *a) { child_simple(a); }

static int count(const char *hay, const char *needle)
{
	int n = 0;
	for (const char *p = hay; (p = strstr(p, needle)); p += strlen(needle))
		n++;
	return n;
}

int main(void)
{
	static char out[16384];
	CHECK(um_crash_hold_console("x", 1) == 0, "console held with no crash in progress");
	int st = run_child(fn_concurrent, NULL, out, sizeof(out));
	CHECK(st == 134, "concurrent: exit %d", st);
	char hdr[96], want[160];
	snprintf(hdr, sizeof(hdr), "\nxnu-um: kernel abort on vCPU %u: panic(cpu %u caller 0x1000): reason-%u", FIRST, FIRST, FIRST);
	const char *h = strstr(out, hdr);
	CHECK(h != NULL, "reporter header with its own string missing:\n%s", out);
	CHECK(count(out, "xnu-um: kernel abort on vCPU") == NV, "%d abort lines, want %d:\n%s",
	      count(out, "xnu-um: kernel abort on vCPU"), NV, out);
	/* the reporter's frames come right after its header, before anything from another vCPU */
	const char *fa = strstr(out, "  frame BT-OF-vCPU-3 a"), *fb = strstr(out, "  frame BT-OF-vCPU-3 b");
	const char *dump = strstr(out, "--- kernel msgbuf ---");
	CHECK(h && fa && fb && dump && h < fa && fa < fb && fb < dump, "reporter frames out of place:\n%s", out);
	CHECK(count(out, "BT-OF-vCPU-") == 2, "frames from waiters:\n%s", out);
	const char *firstwait = strstr(out, " too (it waited; no backtrace): ");
	CHECK(firstwait && dump && firstwait > dump, "a waiter line before the reporter's dumps:\n%s", out);
	for (uint32_t c = 0; c < NV; c++) {
		if (c == FIRST)
			continue;
		snprintf(want, sizeof(want), "xnu-um: kernel abort on vCPU %u too (it waited; no backtrace): "
		         "panic(cpu %u caller 0x1000): reason-%u @test.c:%u\n", c, c, c, c);
		CHECK(count(out, want) == 1, "vCPU %u line (own string, once) missing:\n%s", c, out);
	}
	const char *held = strstr(out, "--- guest console held during the crash report ---\n");
	const char *lastwait = NULL;
	for (const char *p = out; (p = strstr(p, " too (it waited; no backtrace): ")); p++)
		lastwait = p;
	CHECK(held && lastwait && held > lastwait && !strstr(out, "NOT-HELD"), "held console not after the report:\n%s", out);
	for (uint32_t c = 0; c < NV; c++) {
		snprintf(want, sizeof(want), "HELD-CONSOLE-%u\n", c);
		const char *w = strstr(out, want);
		CHECK(c == FIRST ? !w : (w && held && w > held && count(out, want) == 1), "held line of vCPU %u:\n%s", c, out);
	}
	snprintf(want, sizeof(want), "xnu-um: GUEST PANIC on vCPU %u (exit 134): panic(cpu %u caller 0x1000): reason-%u "
	         "@test.c:%u\n", FIRST, FIRST, FIRST, FIRST);
	size_t ol = strlen(out), wl = strlen(want);
	CHECK(ol >= wl && !strcmp(out + ol - wl, want), "last line must quote the reporter's own string:\n%s", out);

	st = run_child(fn_simple, "um-exit:7", out, sizeof(out));
	CHECK(st == 7, "um-exit:7 exit %d", st);
	st = run_child(fn_simple, "xnu-um: uthread_destroy(5): stale handle", out, sizeof(out));
	CHECK(st == 134 && strstr(out, "xnu-um: GUEST KERNEL ABORT on vCPU 1 (exit 134): xnu-um: uthread_destroy(5)"),
	      "non-panic abort: exit %d:\n%s", st, out);
	st = run_child(fn_simple, NULL, out, sizeof(out));
	CHECK(st == 134 && strstr(out, "kernel abort on vCPU 1: (null)"), "NULL msg: exit %d:\n%s", st, out);

	printf("test-abort: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
