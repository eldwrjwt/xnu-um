/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * Does Windows keep a gs or fs base that a program wrote with wrgsbase / wrfsbase? The kernel image uses %gs for its
 * CPU data and macOS programs use it for their thread data; Windows uses it for the TEB.
 *
 * While gs points elsewhere it points to a copy of the TEB's first pages, so that code of Windows that reads %gs by
 * surprise still finds sensible values. No C code runs in between except the exception handler.
 */
#include "probe.h"

#define TEB_COPY 0x2000u                 /* the TEB is two pages on x64 */
#define FS_MARK  0x12345000ull

static uint64_t seen_gs, seen_fs;        /* inside the exception handler */
static volatile LONG stop;

static inline uint64_t rdgs(void) { uint64_t v; __asm__ volatile("rdgsbase %0" : "=r"(v)); return v; }
static inline uint64_t rdfs(void) { uint64_t v; __asm__ volatile("rdfsbase %0" : "=r"(v)); return v; }
static inline void wrfs(uint64_t v) { __asm__ volatile("wrfsbase %0" :: "r"(v)); }

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *e)
{
	DWORD code = e->ExceptionRecord->ExceptionCode;
	if (code != EXCEPTION_BREAKPOINT && (code != EXCEPTION_ACCESS_VIOLATION || e->ContextRecord->R11 != FS_MARK))
		return EXCEPTION_CONTINUE_SEARCH;
	seen_gs = rdgs();
	seen_fs = rdfs();
	if (code == EXCEPTION_BREAKPOINT)
		e->ContextRecord->Rip++;         /* int3 is one byte and the context points at it */
	else
		e->ContextRecord->Rip = e->ContextRecord->R10;
	return EXCEPTION_CONTINUE_EXECUTION;
}

/* reads a byte at p with gs at `base`; returns the gs base found after it */
static uint64_t touch(const void *p, uint64_t base, uint64_t teb)
{
	uint64_t gs;
	__asm__ volatile("lea 1f(%%rip), %%r10\n\tmov %[mark], %%r11\n\twrgsbase %[base]\n\tmovb (%[p]), %%al\n"
	    "1:\n\trdgsbase %[gs]\n\twrgsbase %[teb]"
	    : [gs] "=&r"(gs) : [p] "r"(p), [base] "r"(base), [teb] "r"(teb), [mark] "r"(FS_MARK)
	    : "rax", "r10", "r11", "memory");
	return gs;
}

static uint64_t breakpoint(uint64_t base, uint64_t teb)
{
	uint64_t gs;
	__asm__ volatile("wrgsbase %1\n\tint3\n\trdgsbase %0\n\twrgsbase %2"
	    : "=&r"(gs) : "r"(base), "r"(teb) : "memory");
	return gs;
}

static DWORD WINAPI rival(void *arg)
{
	(void)arg;
	while (!stop)
		YieldProcessor();
	return 0;
}

static inline uint64_t tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return (uint64_t)hi << 32 | lo;
}

/* Runs for `ticks` or until a base changes. Returns the ticks passed; *gs, *fs: the bases found at the end. */
static __attribute__((noinline)) uint64_t spin(uint64_t teb, uint64_t copy, uint64_t ticks, uint64_t *gs, uint64_t *fs)
{
	uint64_t t0 = tsc(), t = t0, g = copy, f = FS_MARK, a, d;
	wrfs(FS_MARK);
	__asm__ volatile(
	    "wrgsbase %[copy]\n"
	    "1:\n\t"
	    "rdgsbase %[g]\n\t"
	    "rdfsbase %[f]\n\t"
	    "cmp %[copy], %[g]\n\t"
	    "jne 2f\n\t"
	    "cmp %[mark], %[f]\n\t"
	    "jne 2f\n\t"
	    "rdtsc\n\t"
	    "shl $32, %%rdx\n\t"
	    "or %%rdx, %%rax\n\t"
	    "mov %%rax, %[t]\n\t"
	    "sub %[t0], %%rax\n\t"
	    "cmp %[ticks], %%rax\n\t"
	    "jb 1b\n"
	    "2:\n\t"
	    "wrgsbase %[teb]\n\t"
	    : [g] "=&r"(g), [f] "=&r"(f), [t] "+&r"(t), "=&a"(a), "=&d"(d)
	    : [copy] "r"(copy), [teb] "r"(teb), [t0] "r"(t0), [ticks] "r"(ticks), [mark] "r"(FS_MARK)
	    : "cc", "memory");
	wrfs(0);
	*gs = g;
	*fs = f;
	return t - t0;
}

static void report(const char *name, uint64_t copy, uint64_t teb, uint64_t gs, uint64_t fs)
{
	say(name, "gs base %s, fs base %s (%#llx)", gs == copy ? "kept" : gs == teb ? "set back to the TEB" : "lost",
	    fs == FS_MARK ? "kept" : "lost", (unsigned long long)fs);
}

int main(void)
{
	if (!IsProcessorFeaturePresent(22)) {
		say("segment bases", "user code may not write them here");
		return 0;
	}
	uint64_t teb = rdgs(), gs, fs, ticks, t0;
	uint64_t copy = (uint64_t)(uintptr_t)VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!copy)
		return 1;
	memcpy((void *)(uintptr_t)copy, (void *)(uintptr_t)teb, TEB_COPY);
	say("TEB is the gs base", "%d", teb == (uint64_t)(uintptr_t)NtCurrentTeb());
	say("fs base at start", "%#llx", (unsigned long long)rdfs());

	uint64_t n0 = now_ns();
	t0 = tsc();
	Sleep(50);
	uint64_t per_ms = (tsc() - t0) * 1000000ull / (now_ns() - n0);

	/* alone on the CPU: clock interrupts, few thread switches */
	ticks = spin(teb, copy, 300 * per_ms, &gs, &fs);
	report("spinning alone", copy, teb, gs, fs);
	say("spinning alone, time", "%llu us", (unsigned long long)(ticks * 1000 / per_ms));

	/* with a second thread on the same CPU: many thread switches */
	SetThreadAffinityMask(GetCurrentThread(), 1);
	HANDLE h = CreateThread(NULL, 0, rival, NULL, CREATE_SUSPENDED, NULL);
	if (h) {
		SetThreadAffinityMask(h, 1);
		ResumeThread(h);
		ticks = spin(teb, copy, 1000 * per_ms, &gs, &fs);
		report("with a rival thread", copy, teb, gs, fs);
		say("with a rival thread, time", "%llu us", (unsigned long long)(ticks * 1000 / per_ms));
		stop = 1;
		WaitForSingleObject(h, 5000);
	}

	/* across a system call: the library's own stub, which does not use gs itself */
	uintptr_t yield = (uintptr_t)api("ntdll.dll", "NtYieldExecution");
	if (yield) {
		register uint64_t keep __asm__("r12") = teb;
		wrfs(FS_MARK);
		__asm__ volatile(
		    "mov %%rsp, %%rbx\n\t"
		    "and $-16, %%rsp\n\t"
		    "sub $32, %%rsp\n\t"
		    "wrgsbase %%rsi\n\t"
		    "call *%%rdi\n\t"
		    "rdgsbase %%rsi\n\t"
		    "wrgsbase %%r12\n\t"
		    "mov %%rbx, %%rsp\n\t"
		    : "=S"(gs) : "S"(copy), "D"(yield), "r"(keep)
		    : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
		    "cc", "memory");
		fs = rdfs();
		wrfs(0);
		report("across a system call", copy, teb, gs, fs);
	}

	/* across a page fault that Windows resolves by itself */
	void *fresh = VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	void *none = VirtualAlloc(NULL, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
	if (!fresh || !none)
		return 1;
	wrfs(FS_MARK);
	gs = touch(fresh, copy, teb);
	fs = rdfs();
	wrfs(0);
	report("across a first touch of memory", copy, teb, gs, fs);

	/* across exceptions that a vectored handler resolves */
	AddVectoredExceptionHandler(1, on_exception);
	wrfs(FS_MARK);
	gs = touch(none, copy, teb);
	fs = rdfs();
	wrfs(0);
	report("inside the handler of an access fault", copy, teb, seen_gs, seen_fs);
	report("after the access fault", copy, teb, gs, fs);
	wrfs(FS_MARK);
	gs = breakpoint(copy, teb);
	fs = rdfs();
	wrfs(0);
	report("inside the handler of a breakpoint", copy, teb, seen_gs, seen_fs);
	report("after the breakpoint", copy, teb, gs, fs);

	/* does the way to the handler need gs? Here it points at zeros; the process may end */
	uint64_t zero = (uint64_t)(uintptr_t)VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!zero)
		return 1;
	say("a breakpoint while gs points at zeros", "about to try");
	gs = breakpoint(zero, teb);
	say("a breakpoint while gs points at zeros", "handled; gs base in the handler %s, after it %s",
	    seen_gs == teb ? "the TEB" : seen_gs == zero ? "ours" : "another", gs == zero ? "kept" : "lost");
	return 0;
}
