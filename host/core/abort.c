/*
 * xnu-um host runtime: guest kernel aborts (hostops host_abort) and the one-crash-report-per-process rule.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Several vCPUs often abort together: a spinlock timeout and the mp_kdp_enter timeout of the vCPU that waits for it
 * expire within microseconds. The kernel formats every panic string into one
 * shared buffer, so the string must be copied at entry, before another vCPU's panic overwrites it. The first thread
 * to claim writes the whole report (header, backtrace, kernel log dumps); every other vCPU stores its own string in
 * its slot and waits, and the reporter lists them after its own report, so frames never sit under another vCPU's
 * header. The last line quotes the reporter's own string.
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* ---------------- one crash report per process ---------------- */

static _Atomic int g_crash_tid;

int um_crash_claim(void)
{
	int me = (int)syscall(SYS_gettid), exp = 0;
	if (atomic_compare_exchange_strong(&g_crash_tid, &exp, me))
		return 1;
	return exp == me ? 2 : 0;
}

/* Guest console output from other vCPUs while a report is written ("mp_kdp_enter() NMI pending on
   cpus: 0 3" split around the reporter's frames) is held here and written after the report. Lock-free: a writer
   reserves its range with one fetch_add; text beyond the buffer is dropped (the msgbuf dump has the kernel's copy). */
static char g_held[8192];
static _Atomic size_t g_held_n;

int um_crash_hold_console(const char *buf, uint64_t len)
{
	if (!atomic_load(&g_crash_tid))
		return 0;
	size_t off = atomic_fetch_add(&g_held_n, (size_t)len);
	if (off < sizeof(g_held))
		memcpy(g_held + off, buf, (size_t)len < sizeof(g_held) - off ? (size_t)len : sizeof(g_held) - off);
	return 1;
}

#if defined(__aarch64__)
extern void um_ip_last_line(void) __attribute__((weak));   /* the guest process layer, if it is built in */
#endif
void um_crash_flush_console(void)
{
#if defined(__aarch64__)
	if (um_ip_last_line)
		um_ip_last_line();
#endif
	static _Atomic int flushed;
	if (atomic_exchange(&flushed, 1))
		return;
	size_t n = atomic_exchange(&g_held_n, SIZE_MAX / 2);   /* later writers land past the end: dropped */
	if (!n)
		return;
	if (n > sizeof(g_held))
		n = sizeof(g_held);
	static const char h[] = "\n--- guest console held during the crash report ---\n", e[] = "\n--- end ---\n";
	(void)!write(1, h, sizeof(h) - 1);
	(void)!write(1, g_held, n);
	(void)!write(1, e, sizeof(e) - 1);
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts))
		;
}

void um_crash_wait(int code)
{
	for (int i = 0; i < 300; i++)   /* the reporter exits within a few seconds; never hang the VM on it */
		sleep_ms(100);
	_exit(code);
}

/* ---------------- guest kernel abort ---------------- */

#define AB_SLOTS 64u
#define AB_LEN   480
static char g_ab_msg[AB_SLOTS][AB_LEN];
static _Atomic int g_ab_state[AB_SLOTS];   /* 0 empty, 1 stored by a waiting vCPU, 2 printed */

/* how long the reporter waits for vCPUs that abort with it before it lists them (tests shorten it) */
long um_abort_gather_ms = 200;

static void ab_copy(char *dst, const char *msg)
{
	if (!msg)
		msg = "(null)";
	size_t i = 0;
	while (msg[i] && i < AB_LEN - 1) {
		dst[i] = msg[i];
		i++;
	}
	dst[i] = 0;
}

static int first_line_len(const char *m)
{
	int n = 0;
	while (m[n] && m[n] != '\n')
		n++;
	return n;
}

static void ab_line(const char *fmt_tag, int cpu, const char *m)
{
	char buf[AB_LEN + 160];
	int n = snprintf(buf, sizeof(buf), fmt_tag, cpu, first_line_len(m), m);
	if (n > (int)sizeof(buf) - 1)
		n = (int)sizeof(buf) - 1;
	if (n > 0)
		(void)!write(2, buf, (size_t)n);
}

static void ab_print_slot(unsigned s)
{
	int st = 1;
	if (atomic_compare_exchange_strong(&g_ab_state[s], &st, 2))
		ab_line("xnu-um: kernel abort on vCPU %d too (it waited; no backtrace): %.*s\n", (int)s, g_ab_msg[s]);
}

void um_host_abort(const char *msg)
{
	/* "um-exit:<code>": clean-exit marker kept for v2-era kernels (v3 has host_exit) */
	if (msg && !strncmp(msg, "um-exit:", 8))
		um_host_exit(atoi(msg + 8));
	char own[AB_LEN];
	ab_copy(own, msg);                 /* first: the kernel's panic buffer is shared by all vCPUs */
	uint32_t cpu = um_cpu_self();
	int claim = um_crash_claim();
	if (claim == 0) {
		if (cpu < AB_SLOTS) {
			memcpy(g_ab_msg[cpu], own, sizeof(own));
			atomic_store(&g_ab_state[cpu], 1);
			for (int i = 0; i < 300; i++)
				sleep_ms(100);
			ab_print_slot(cpu);        /* the reporter is stuck: say it ourselves */
		} else {
			ab_line("xnu-um: kernel abort on thread %d (not a vCPU; another thread reports): %.*s\n",
			        (int)syscall(SYS_gettid), own);
			um_crash_wait(134);
		}
		_exit(134);
	}
	char buf[AB_LEN + 96];
	int n = snprintf(buf, sizeof(buf), "\nxnu-um: kernel abort on vCPU %d: %s\n", (int)cpu, own);
	if (n > (int)sizeof(buf) - 1)
		n = (int)sizeof(buf) - 1;
	(void)!write(2, buf, (size_t)n);
	/* symbolized backtrace through op_host_abort into the kernel frames */
	uint64_t fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
	um_backtrace(fp, fp, 24);
	um_kernel_logs_dump();
	if (um_abort_gather_ms > 0)
		sleep_ms(um_abort_gather_ms);
	for (unsigned s = 0; s < AB_SLOTS; s++)
		if (s != cpu)
			ab_print_slot(s);
	um_crash_flush_console();
	/* the abort string again as the last line: the dumps above end with the msgbuf replay, so the tail of a log
	   showed guest console lines only and the EXIT=134 read as a silent host abort (it is
	   a guest panic). A host SIGABRT says "HOST ABORT" instead (crash.c) */
	ab_line(!strncmp(own, "panic(", 6) ? "xnu-um: GUEST PANIC on vCPU %d (exit 134): %.*s\n"
	                                   : "xnu-um: GUEST KERNEL ABORT on vCPU %d (exit 134): %.*s\n",
	        (int)cpu, own);
	_exit(134);
}
