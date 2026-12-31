/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * All but single make a second thread first, which waits for ever: hints of a running program begin with that (XNU has calls that only a program with one thread may use).
 * stays child: forks at its start; the child makes the second thread, runs for 4 seconds and is killed by itself.
 * stays fork: for 3 seconds fork, each child runs code and is killed by itself (so it leaves no hint), then it waits for ever.
 * stays [ends|short]: some code, then it waits in the kernel for ever, like a service. ends: works for 5 seconds, runs code that is new then, and ends by exit. short: ends at once. Started by gonel. */
#include "sv.h"
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
static uint32_t word_, there;
struct thr { uint64_t self, tsd[16]; };
static struct thr thr_;
static _Alignas(16) char stack_[0x20000];
static struct regdata { uint64_t version, dq, qos; uint32_t tsd, rk, self; uint64_t hint; uint32_t pol, join, wq; } __attribute__((packed)) rd;
__attribute__((noreturn, used)) static void thread_start(void)
{
	__atomic_store_n(&there, 1, __ATOMIC_RELEASE);
	for (;;)
		SYS(515, 1, &word_, 0, 0, 0, 0);
}
static void second_thread(void)
{
	rd = (struct regdata){ .version = sizeof rd, .tsd = offsetof(struct thr, tsd), .self = 0x18 };
	thr_.self = (uint64_t)&thr_;
	if (SYS(366, thread_start, 0, sizeof(struct thr), &rd, sizeof rd, 0).err || SYS(360, thread_start, 0, stack_ + sizeof stack_, &thr_, 0x01000000, 0).err)
		out("STAYS BAD\n");
	while (!__atomic_load_n(&there, __ATOMIC_ACQUIRE))
		;
}
static uint64_t ticks(void) { uint64_t t; __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)); return t; }
static uint64_t second(void) { uint64_t t; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(t)); return t; }
__attribute__((noinline)) static uint64_t more(uint64_t n)	/* only run at the end */
{
	volatile uint64_t s = 0;
	for (uint64_t i = 0; i < n; i++) {
		if (i & 1) s += i; else s ^= i;
		if (i & 2) s += 3; else s ^= 5;
		if (i & 4) s += 7; else s ^= 9;
		if (i & 8) s += 11; else s ^= 13;
	}
	return s;
}
void start(uint64_t at, uint64_t size, const uint64_t *sp) __asm__("_main");
void start(uint64_t at, uint64_t size, const uint64_t *sp)
{
	(void)at, (void)size;
	const char *const word = sp[1] > 1 ? (const char *)sp[3] : "";
	if (!starts(word, "single") && !starts(word, "child"))
		second_thread();
	out("STAYS here\n");
	if (starts(word, "child")) {
		const uint64_t me = SYS(20, 0, 0, 0, 0, 0, 0).v;
		struct ret f = SYS(2, 0, 0, 0, 0, 0, 0), w;
		const uint64_t own = SYS(20, 0, 0, 0, 0, 0, 0).v;
		int32_t status = -1;
		if (own != me) {
			second_thread();
			for (const uint64_t end = ticks() + 4 * second(); ticks() < end;)
				;
			SYS(37, own, 9, 1, 0, 0, 0);
			SYS(1, 1, 0, 0, 0, 0, 0);
		}
		do w = SYS(7, f.v, &status, 0, 0, 0, 0); while (w.err && w.v == 4);
		out(!f.err && !w.err && status == 9 ? "STAYS child\n" : "STAYS BAD\n");
	}
	if (starts(word, "ends")) {
		for (const uint64_t end = ticks() + 5 * second(); ticks() < end;)
			;
		out(more(64) ? "STAYS ends\n" : "STAYS BAD\n");
	} else if (!starts(word, "short")) {
		if (starts(word, "fork")) {
			const uint64_t me = SYS(20, 0, 0, 0, 0, 0, 0).v, right = more(64), end = ticks() + 3 * second();
			unsigned n = 0, good = 0;
			for (; ticks() < end; n++) {
				int32_t status = -1;
				struct ret f = SYS(2, 0, 0, 0, 0, 0, 0), w;
				const uint64_t own = SYS(20, 0, 0, 0, 0, 0, 0).v;
				if (own != me) {
					if (more(64) == right)
						SYS(37, own, 9, 1, 0, 0, 0);
					SYS(1, 1, 0, 0, 0, 0, 0);
				}
				if (f.err)
					break;
				do w = SYS(7, f.v, &status, 0, 0, 0, 0); while (w.err && w.v == 4);
				good += !w.err && w.v == f.v && status == 9;
			}
			out(n >= 20 && good == n ? "STAYS forked\n" : "STAYS BAD\n");
		}
		for (;;)
			SYS(515, 1, &word_, 0, 0, 0, 0);
	}
	SYS(1, 0, 0, 0, 0, 0, 0);
}
