/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * Faults and interrupts inside one process: what a vectored exception handler costs, whether it works on a stack that
 * Windows does not know and leaves the 128 bytes below the stack pointer alone; how fast another thread can redirect a
 * running one; how fast two threads wake each other.
 */
#include "probe.h"

#define N 20000u
#define RED 0x5a5a5a5a5a5a5a5aull

static uint64_t samples[N];

/* ---------------- faults ---------------- */

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
	DWORD code = e->ExceptionRecord->ExceptionCode;
	if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION)
		return EXCEPTION_CONTINUE_SEARCH;
	if (e->ContextRecord->R11 != RED)
		return EXCEPTION_CONTINUE_SEARCH;       /* not one of ours */
	e->ContextRecord->Rip = e->ContextRecord->R10;
	return EXCEPTION_CONTINUE_EXECUTION;
}

static inline void fault(void *bad)
{
	__asm__ volatile("lea 1f(%%rip), %%r10\n\tmov %1, %%r11\n\tmov (%0), %%eax\n1:"
	    :: "r"(bad), "r"(RED) : "rax", "r10", "r11", "memory");
}

static inline void undefined(void)
{
	__asm__ volatile("lea 1f(%%rip), %%r10\n\tmov %0, %%r11\n\tud2\n1:" :: "r"(RED) : "r10", "r11", "memory");
}

/* one fault on the stack whose top is `top`; returns how many of the 16 words below rsp kept their value */
static __attribute__((noinline)) unsigned fault_on(void *top, void *bad)
{
	uint64_t kept;
	__asm__ volatile(
	    "mov %%rsp, %%rbx\n\t"
	    "mov %[top], %%rsp\n\t"
	    "mov %[red], %%r11\n\t"
	    "mov $-16, %%rcx\n"
	    "1:\n\t"
	    "mov %%r11, (%%rsp,%%rcx,8)\n\t"
	    "inc %%rcx\n\t"
	    "jnz 1b\n\t"
	    "lea 2f(%%rip), %%r10\n\t"
	    "mov (%[bad]), %%eax\n"
	    "2:\n\t"
	    "xor %%edx, %%edx\n\t"
	    "mov $-16, %%rcx\n"
	    "3:\n\t"
	    "xor %%eax, %%eax\n\t"
	    "cmp %%r11, (%%rsp,%%rcx,8)\n\t"
	    "sete %%al\n\t"
	    "add %%rax, %%rdx\n\t"
	    "inc %%rcx\n\t"
	    "jnz 3b\n\t"
	    "mov %%rbx, %%rsp\n\t"
	    : "=&d"(kept) : [top] "r"(top), [bad] "r"(bad), [red] "r"(RED)
	    : "rax", "rbx", "rcx", "r10", "r11", "cc", "memory");
	return (unsigned)kept;
}

static void faults(void)
{
	void *bad = VirtualAlloc(NULL, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
	uint8_t *stack = VirtualAlloc(NULL, 0x20000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	unsigned i;
	if (!bad || !stack)
		return;
	AddVectoredExceptionHandler(1, on_fault);
	for (i = 0; i < N; i++) {
		uint64_t t = now_ns();
		fault(bad);
		samples[i] = now_ns() - t;
	}
	say_times("access fault and back", samples, N);
	for (i = 0; i < N; i++) {
		uint64_t t = now_ns();
		undefined();
		samples[i] = now_ns() - t;
	}
	say_times("undefined instruction and back", samples, N);
	say("a fault on a stack unknown to Windows", "about to try");
	i = fault_on(stack + 0x20000 - 256, bad);
	say("words kept of 16 below the stack pointer", "%u", i);
}

/* ---------------- redirecting a running thread ---------------- */

static volatile uint64_t hits;
static volatile LONG quit;

/* The running thread. Redirected to landed, it says so and goes on spinning. */
__asm__(
    ".text\n"
    ".globl um_probe_spin\n"
    "um_probe_spin:\n"                      /* rcx = &quit, rdx = &hits, both 32 bit or wider */
    "1:\n\t"
    "pause\n\t"
    "cmpl $0, (%rcx)\n\t"
    "je 1b\n\t"
    "ret\n"
    ".globl um_probe_landed\n"
    "um_probe_landed:\n\t"
    "lock incq (%rdx)\n\t"
    "jmp um_probe_spin\n");
void um_probe_spin(volatile LONG *q, volatile uint64_t *h);
extern char um_probe_landed[];

static DWORD WINAPI victim(void *arg)
{
	(void)arg;
	um_probe_spin(&quit, &hits);
	return 0;
}

static void redirect(void)
{
	unsigned i, n = 0, slow = 0;
	HANDLE h = CreateThread(NULL, 0, victim, NULL, 0, NULL);
	static CONTEXT c __attribute__((aligned(64)));
	if (!h)
		return;
	Sleep(20);
	for (i = 0; i < 5000; i++) {
		uint64_t before = hits, t = now_ns();
		if (SuspendThread(h) == (DWORD)-1)
			break;
		c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		BOOL ok = GetThreadContext(h, &c);           /* also waits until the thread really stands still */
		int inside = c.Rip >= (uintptr_t)um_probe_spin && c.Rip < (uintptr_t)um_probe_landed;
		if (ok && inside) {
			c.Rip = (uintptr_t)um_probe_landed;
			ok = SetThreadContext(h, &c);
		}
		ResumeThread(h);
		if (!ok || !inside)
			continue;
		while (hits == before && now_ns() - t < 100000000ull)
			YieldProcessor();
		if (hits == before) {
			slow++;
			continue;
		}
		samples[n++] = now_ns() - t;
	}
	say_times("suspend, redirect, resume until the new code runs", samples, n);
	say("redirections that did not arrive", "%u", slow);
	quit = 1;
	WaitForSingleObject(h, 5000);
	CloseHandle(h);
}

/* ---------------- waking ---------------- */

static volatile LONG ball;

static DWORD WINAPI partner(void *arg)
{
	(void)arg;
	for (;;) {
		LONG v = ball;
		if (v < 0)
			return 0;
		if (v & 1) {
			InterlockedCompareExchange(&ball, v + 1, v);
			WakeByAddressSingle((void *)&ball);
		} else {
			WaitOnAddress(&ball, &v, sizeof(v), INFINITE);
		}
	}
}

static void waking(void)
{
	unsigned i;
	HANDLE h = CreateThread(NULL, 0, partner, NULL, 0, NULL);
	if (!h)
		return;
	for (i = 0; i < N; i++) {
		uint64_t t = now_ns();
		LONG v = InterlockedIncrement(&ball);
		WakeByAddressSingle((void *)&ball);
		while (ball == v)
			WaitOnAddress(&ball, &v, sizeof(v), INFINITE);
		samples[i] = now_ns() - t;
	}
	say_times("wake a thread and be woken (WaitOnAddress)", samples, N);
	ball = -1;
	WakeByAddressAll((void *)&ball);
	WaitForSingleObject(h, 5000);

	HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 2 /* high resolution */, TIMER_ALL_ACCESS);
	say("high resolution timer", "%d", tm != NULL);
	for (i = 0; tm && i < 500; i++) {
		LARGE_INTEGER due = { .QuadPart = -5000 };    /* 500 us */
		uint64_t t = now_ns();
		SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
		WaitForSingleObject(tm, INFINITE);
		samples[i] = now_ns() - t;
	}
	if (tm)
		say_times("a 500 us timer takes", samples, 500);
}

int main(void)
{
	waking();
	redirect();
	faults();
	return 0;
}
