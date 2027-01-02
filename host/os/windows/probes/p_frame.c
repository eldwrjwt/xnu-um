/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * What the kernel's faults and interrupts would rest on. A fault on a stack of our own is handled by changing
 * registers, or by going on in a trampoline on that stack which then returns to the instruction, as host/arch does on
 * Linux. How much of that stack Windows uses itself. Three ways to interrupt a thread that computes: stop it and
 * change its registers; a special user APC, which runs on the thread itself like a signal; a flag that it looks at.
 */
#include "probe.h"
#include <stdbool.h>

#define STACK 0x40000u
#define FILL 0x5a5a5a5a5a5a5a5aull
#define N 5000u

static uint64_t v[N];
static uint8_t *g_stack;                 /* of the faulting code; its top is g_stack + STACK */
static uint8_t *g_page;                  /* the page it uses */

/* ---------------- faults ---------------- */

/* in the order of the stores below */
struct seen { uint64_t rax, rbx, r12, r15, rsp, flags, xmm6[2]; };

/* rcx = top of the stack to use, rdx = address to read, r8 = struct seen, r9 = loads ymm registers first if not 0 */
void um_frame_fault(void *top, volatile void *at, struct seen *s, int ymm);
extern char um_frame_at[], um_frame_after[], um_frame_tramp[];
uint64_t um_frame_back;
__asm__(
    ".text\n"
    ".globl um_frame_fault\n"
    "um_frame_fault:\n\t"
    "push %rbx\n\tpush %rbp\n\tpush %rsi\n\tpush %rdi\n\tpush %r12\n\tpush %r13\n\tpush %r14\n\tpush %r15\n\t"
    "sub $24, %rsp\n\t"
    "movups %xmm6, (%rsp)\n\t"
    "mov %rsp, um_frame_back(%rip)\n\t"
    "mov %rcx, %rsp\n\t"
    "test %r9d, %r9d\n\t"
    "jz 1f\n\t"
    "vpcmpeqd %xmm0, %xmm0, %xmm0\n\t"
    "vinsertf128 $1, %xmm0, %ymm0, %ymm0\n"
    "1:\n\t"
    "pxor %xmm6, %xmm6\n\t"
    "mov $2, %ebx\n\tmov $12, %r12d\n\tmov $15, %r15d\n\t"
    "clc\n"
    ".globl um_frame_at\n"
    "um_frame_at:\n\t"
    "mov (%rdx), %rax\n"
    ".globl um_frame_after\n"
    "um_frame_after:\n\t"
    "mov %rsp, 32(%r8)\n\t"              /* before the flags are stored by way of the stack */
    "pushfq\n\t"
    "mov %rax, (%r8)\n\tmov %rbx, 8(%r8)\n\tmov %r12, 16(%r8)\n\tmov %r15, 24(%r8)\n\t"
    "pop %rax\n\tmov %rax, 40(%r8)\n\t"
    "movups %xmm6, 48(%r8)\n\t"
    "mov um_frame_back(%rip), %rsp\n\t"
    "movups (%rsp), %xmm6\n\t"
    "add $24, %rsp\n\t"
    "pop %r15\n\tpop %r14\n\tpop %r13\n\tpop %r12\n\tpop %rdi\n\tpop %rsi\n\tpop %rbp\n\tpop %rbx\n\t"
    "ret\n"
    /* as um_kfault_tramp: [rsp] is the faulting pc, 160 bytes below the faulting rsp */
    ".globl um_frame_tramp\n"
    "um_frame_tramp:\n\t"
    "pushfq\n\t"
    "push %rax\n\tpush %rcx\n\tpush %rdx\n\tpush %rbx\n\tpush %rbp\n\t"
    "push %r8\n\tpush %r9\n\tpush %r10\n\tpush %r11\n\t"
    "mov %rsp, %rbp\n\t"
    "sub $512, %rsp\n\t"
    "and $-64, %rsp\n\t"
    "fxsave64 (%rsp)\n\t"
    "sub $32, %rsp\n\t"
    "call um_frame_dispatch\n\t"
    "add $32, %rsp\n\t"
    "fxrstor64 (%rsp)\n\t"
    "mov %rbp, %rsp\n\t"
    "pop %r11\n\tpop %r10\n\tpop %r9\n\tpop %r8\n\tpop %rbp\n\tpop %rbx\n\tpop %rdx\n\tpop %rcx\n\tpop %rax\n\t"
    "popfq\n\t"
    "ret $152\n");

static void page(DWORD prot)
{
	DWORD old;
	VirtualProtect(g_page, PAGE, prot, &old);
}
void um_frame_dispatch(void);
void um_frame_dispatch(void) { page(PAGE_READWRITE); }

static enum { RESOLVE, CHANGE, TRAMPOLINE, NOTE } g_mode;
static EXCEPTION_RECORD g_rec;
static uint64_t g_pc;

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
	CONTEXT *const c = e->ContextRecord;
	if (g_mode != NOTE && (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
	                       e->ExceptionRecord->ExceptionInformation[1] != (uintptr_t)g_page))
		return EXCEPTION_CONTINUE_SEARCH;
	switch (g_mode) {
	case RESOLVE:
		page(PAGE_READWRITE);
		break;
	case CHANGE:
		c->Rax = 101;
		c->Rbx = 102;
		c->R12 = 112;
		c->R15 = 115;
		c->Xmm6.Low = 106;
		c->Rsp -= 64;
		c->EFlags |= 1;
		c->Rip = (uintptr_t)um_frame_after;
		break;
	case TRAMPOLINE: {
		uint64_t *const sp = (uint64_t *)(uintptr_t)(c->Rsp - 128 - 32);
		sp[0] = c->Rip;
		c->Rsp = (uintptr_t)sp;
		c->Rip = (uintptr_t)um_frame_tramp;
		break;
	}
	case NOTE:
		g_rec = *e->ExceptionRecord;
		g_pc = c->Rip;
		c->Rip = c->R10;
		break;
	}
	return EXCEPTION_CONTINUE_EXECUTION;
}

static void fill(void)
{
	for (uint64_t *p = (uint64_t *)g_stack; p < (uint64_t *)(g_stack + STACK); p++)
		*p = FILL;
}
/* how far below `top` something was written */
static unsigned depth(const uint8_t *top)
{
	const uint64_t *p = (const uint64_t *)g_stack;
	while ((const uint8_t *)p < top && *p == FILL)
		p++;
	return (unsigned)(top - (const uint8_t *)p);
}

static void kinds(void)
{
	static const char *const names[] = { "read", "write", "jump", "address that is none", "ud2", "int3", "divide by 0" };
	g_mode = NOTE;
	page(PAGE_NOACCESS);
	for (int i = 0; i < 7; i++) {
		uint64_t at = 0;
		switch (i) {
		case 0: __asm__ volatile("lea 1f(%%rip), %%r10\n\tlea 2f(%%rip), %0\n2:\tmov (%1), %%eax\n1:"
			    : "=&r"(at) : "r"(g_page) : "rax", "r10", "memory"); break;
		case 1: __asm__ volatile("lea 1f(%%rip), %%r10\n\tlea 2f(%%rip), %0\n2:\tmov %%eax, (%1)\n1:"
			    : "=&r"(at) : "r"(g_page) : "r10", "memory"); break;
		case 2: at = (uintptr_t)g_page;
			__asm__ volatile("lea 1f(%%rip), %%r10\n\tjmp *%0\n1:" :: "r"(g_page) : "r10", "memory"); break;
		case 3: __asm__ volatile("lea 1f(%%rip), %%r10\n\tlea 2f(%%rip), %0\n2:\tmov (%1), %%eax\n1:"
			    : "=&r"(at) : "r"(0x1234567800000000ull) : "rax", "r10", "memory"); break;
		case 4: __asm__ volatile("lea 1f(%%rip), %%r10\n\tlea 2f(%%rip), %0\n2:\tud2\n1:" : "=&r"(at) :: "r10"); break;
		case 5: __asm__ volatile("lea 1f(%%rip), %%r10\n\tlea 2f(%%rip), %0\n2:\tint3\n1:" : "=&r"(at) :: "r10"); break;
		case 6: __asm__ volatile("lea 1f(%%rip), %%r10\n\tlea 2f(%%rip), %0\n\txor %%ecx, %%ecx\n2:\tdivl %%ecx\n1:"
			    : "=&r"(at) :: "rax", "rcx", "rdx", "r10"); break;
		}
		say(names[i], "code %08lx, pc %+lld from the instruction, access %lld, address %s", g_rec.ExceptionCode,
		    (long long)(g_pc - at), g_rec.NumberParameters > 1 ? (long long)g_rec.ExceptionInformation[0] : -1,
		    g_rec.NumberParameters < 2 ? "-" : g_rec.ExceptionInformation[1] == (uintptr_t)g_page ? "right" :
		    g_rec.ExceptionInformation[1] == ~0ull ? "all ones" : "other");
	}
}

static void faults(void)
{
	uint8_t *const top = g_stack + STACK - 256;
	struct seen s;
	const int ymm = IsProcessorFeaturePresent(39) != 0;      /* AVX */
	void *const h = AddVectoredExceptionHandler(1, on_fault);
	unsigned i;

	kinds();
	g_mode = CHANGE;
	page(PAGE_NOACCESS);
	um_frame_fault(top, g_page, &s, 0);
	say("registers changed by the handler arrive", "rax %d rbx %d r12 %d r15 %d rsp %d carry %d xmm6 %d", s.rax == 101,
	    s.rbx == 102, s.r12 == 112, s.r15 == 115, s.rsp == (uintptr_t)top - 64, (int)(s.flags & 1), s.xmm6[0] == 106);
	for (int y = 0; y <= ymm; y++) {
		fill();
		page(PAGE_NOACCESS);
		g_mode = RESOLVE;
		um_frame_fault(top, g_page, &s, y);
		say(y ? "stack used by a fault, AVX in use" : "stack used by a fault", "%u bytes", depth(top));
	}
	for (i = 0; i < N; i++) {
		const uint64_t t = now_ns();
		page(i & 1 ? PAGE_READWRITE : PAGE_NOACCESS);
		v[i] = now_ns() - t;
	}
	say_times("VirtualProtect alone", v, N);
	for (int m = RESOLVE; m <= TRAMPOLINE; m++) {
		unsigned wrong = 0;
		g_mode = m;
		for (i = 0; i < N; i++) {
			page(PAGE_READWRITE);
			*(volatile uint64_t *)g_page = i;
			page(PAGE_NOACCESS);
			const uint64_t t = now_ns();
			um_frame_fault(top, g_page, &s, 0);
			v[i] = now_ns() - t;
			wrong += m != CHANGE && (s.rax != i || s.rbx != 2 || s.r15 != 15 || s.rsp != (uintptr_t)top);
		}
		say_times(m == RESOLVE ? "fault, page allowed in the handler, back" : m == CHANGE ? "fault, registers changed, back" :
		    "fault, page allowed in a trampoline, back", v, N);
		say("  wrong", "%u", wrong);
	}
	RemoveVectoredExceptionHandler(h);
}

/* A fault when the stack itself is not there: in a process of its own, as it may end it */
static void no_stack(const char *self)
{
	char line[1024];
	STARTUPINFOA si = { .cb = sizeof(si) };
	PROCESS_INFORMATION pi;
	DWORD code = 0;
	snprintf(line, sizeof(line), "\"%s\" no-stack", self);
	if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		say("a process of its own", "error %lu", GetLastError());
		return;
	}
	const DWORD w = WaitForSingleObject(pi.hProcess, 20000);
	if (w)
		TerminateProcess(pi.hProcess, 99);
	GetExitCodeProcess(pi.hProcess, &code);
	say("a fault when the stack is not there", "%s, the process ends with %08lx", w ? "hangs" : "ended", code);
}
static int no_stack_child(void)
{
	struct seen s;
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);    /* no window that waits for somebody */
	g_mode = RESOLVE;
	AddVectoredExceptionHandler(1, on_fault);
	page(PAGE_NOACCESS);
	um_frame_fault(g_stack - 4096, g_page, &s, 0);           /* reserved memory below the stack */
	return 7;                                                /* the handler ran all the same */
}

/* ---------------- interrupting a thread that computes ---------------- */

static volatile LONG g_quit, g_flag;
static volatile uint64_t g_hits;
/* rcx = &g_quit, rdx = &g_hits, r8 = top of the stack to use */
void um_kick_spin(volatile LONG *quit, volatile uint64_t *hits, void *top);
extern char um_kick_loop[], um_kick_landed[];
__asm__(
    ".globl um_kick_spin\n"
    "um_kick_spin:\n\t"
    "mov %rsp, %r9\n\t"
    "mov %r8, %rsp\n"
    ".globl um_kick_loop\n"
    "um_kick_loop:\n\t"
    "cmpl $0, (%rcx)\n\t"
    "je um_kick_loop\n\t"
    "mov %r9, %rsp\n\t"
    "ret\n"
    ".globl um_kick_landed\n"
    "um_kick_landed:\n\t"
    "lock incq (%rdx)\n\t"
    "jmp um_kick_loop\n");

static DWORD WINAPI computes(void *arg)
{
	(void)arg;
	um_kick_spin(&g_quit, &g_hits, g_stack + STACK - 256);
	return 0;
}
static DWORD WINAPI looks(void *arg)
{
	(void)arg;
	while (!g_quit)
		if (g_flag) {
			g_flag = 0;
			g_hits++;
		}
	return 0;
}
static DWORD WINAPI waits(void *arg)
{
	LONG zero = 0;
	(void)arg;
	while (!g_quit)
		WaitOnAddress(&g_quit, &zero, sizeof(zero), INFINITE);
	return 0;
}
static DWORD WINAPI burns(void *arg)
{
	while (!*(volatile LONG *)arg)
		;
	return 0;
}

struct apc_data { ULONG_PTR arg; CONTEXT *c; ULONG_PTR r0, r1; };   /* APC_CALLBACK_DATA */
typedef BOOL (WINAPI *apc2_fn)(PAPCFUNC, HANDLE, ULONG_PTR, int);
static apc2_fn g_apc2;
static volatile LONG g_outside, g_apcs;
static void CALLBACK on_apc(ULONG_PTR p)
{
	CONTEXT *const c = ((struct apc_data *)p)->c;
	InterlockedIncrement(&g_apcs);
	if (c && c->Rip >= (uintptr_t)um_kick_loop && c->Rip < (uintptr_t)um_kick_landed)
		c->Rip = (uintptr_t)um_kick_landed;
	else
		InterlockedIncrement(&g_outside);
}

static uint64_t g_stop[N], g_get[N], g_set[N], g_busy[N];
static bool stop_and_set(HANDLE h, unsigned k)
{
	static CONTEXT c __attribute__((aligned(64)));
	const uint64_t t0 = now_ns();
	if (SuspendThread(h) == (DWORD)-1)
		return false;
	const uint64_t t1 = now_ns();
	c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	bool ok = GetThreadContext(h, &c);
	const uint64_t t2 = now_ns();
	ok = ok && c.Rip >= (uintptr_t)um_kick_loop && c.Rip < (uintptr_t)um_kick_landed;
	if (ok) {
		c.Rip = (uintptr_t)um_kick_landed;
		ok = SetThreadContext(h, &c);
	}
	ResumeThread(h);
	g_stop[k] = t1 - t0;
	g_get[k] = t2 - t1;
	g_set[k] = now_ns() - t2;
	return ok;
}

enum way { STOP, APC, FLAG };
static void kicks(enum way w, bool busy)
{
	static const char *const names[] = { "stop the thread", "special APC", "flag" };
	static volatile LONG done;
	HANDLE other[64];
	SYSTEM_INFO si;
	char name[96];
	unsigned k = 0, lost = 0, others = 0;
	const unsigned n = busy ? 100 : N;
	GetSystemInfo(&si);
	done = 0;
	for (; busy && others < si.dwNumberOfProcessors && others < 64; others++)
		other[others] = CreateThread(NULL, 0, burns, (void *)(uintptr_t)&done, 0, NULL);
	g_quit = 0;
	g_flag = 0;
	HANDLE h = CreateThread(NULL, 0, w == FLAG ? looks : computes, NULL, 0, NULL);
	Sleep(50);
	for (unsigned i = 0; i < n && lost < 20; i++) {
		const uint64_t before = g_hits, t = now_ns();
		bool ok = true;
		if (w == STOP)
			ok = stop_and_set(h, k);
		else if (w == APC)
			ok = g_apc2(on_apc, h, 0, 0x10001);      /* special, with the thread's registers */
		else
			g_flag = 1;
		const uint64_t sent = now_ns();
		while (ok && g_hits == before && now_ns() - t < 1000000000ull)
			YieldProcessor();
		if (!ok || g_hits == before) {
			lost++;
			continue;
		}
		g_busy[k] = sent - t;
		v[k++] = now_ns() - t;
	}
	g_quit = 1;
	WaitForSingleObject(h, 5000);
	done = 1;
	for (unsigned i = 0; i < others; i++) {
		WaitForSingleObject(other[i], 5000);
		CloseHandle(other[i]);
	}
	CloseHandle(h);
	snprintf(name, sizeof(name), "%s%s: until its new code runs", names[w], busy ? ", all processors busy" : "");
	say_times(name, v, k);
	say_times("  the caller is held up", g_busy, k);
	if (w == STOP) {
		say_times("  SuspendThread", g_stop, k);
		say_times("  GetThreadContext", g_get, k);
		say_times("  SetThreadContext and ResumeThread", g_set, k);
	}
	if (lost)
		say("  did not arrive", "%u", lost);
}

static void waiting_thread(void)
{
	g_quit = 0;
	g_apcs = 0;
	HANDLE h = CreateThread(NULL, 0, waits, NULL, 0, NULL);
	Sleep(50);
	const uint64_t t = now_ns();
	g_apc2(on_apc, h, 0, 0x10001);
	while (!g_apcs && now_ns() - t < 1000000000ull)
		YieldProcessor();
	say("special APC to a thread in WaitOnAddress", "%s, %llu ns", g_apcs ? "runs" : "waits",
	    (unsigned long long)(now_ns() - t));
	g_quit = 1;
	WakeByAddressAll((void *)&g_quit);
	WaitForSingleObject(h, 5000);
	CloseHandle(h);
}

/* what looking at a flag costs a loop that does nothing else */
static void looking(void)
{
	static volatile LONG flag;
	const uint64_t n = 400000000;
	uint64_t i = n, t0 = now_ns();
	__asm__ volatile("1:\n\tdec %0\n\tjnz 1b" : "+r"(i) :: "cc");
	const uint64_t t1 = now_ns();
	i = n;
	__asm__ volatile("1:\n\tcmpl $0, %1\n\tjne 2f\n\tdec %0\n\tjnz 1b\n2:" : "+r"(i) : "m"(flag) : "cc");
	const uint64_t t2 = now_ns();
	say("a loop of two instructions", "%llu ps a turn, with a look at a flag %llu ps",
	    (unsigned long long)((t1 - t0) * 1000 / n), (unsigned long long)((t2 - t1) * 1000 / n));
}

int main(int argc, char **argv)
{
	uint8_t *const all = VirtualAlloc(NULL, STACK + 0x10000, MEM_RESERVE, PAGE_NOACCESS);
	g_stack = all ? VirtualAlloc(all + 0x10000, STACK, MEM_COMMIT, PAGE_READWRITE) : NULL;
	g_page = VirtualAlloc(NULL, PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!g_stack || !g_page)
		return 1;
	if (argc > 1 && !strcmp(argv[1], "no-stack"))
		return no_stack_child();

	looking();
	kicks(FLAG, false);
	kicks(FLAG, true);
	fill();
	kicks(STOP, false);
	say("  stack used", "%u bytes", depth(g_stack + STACK - 256));
	kicks(STOP, true);
	faults();
	no_stack(argv[0]);
	g_apc2 = (apc2_fn)api("kernelbase.dll", "QueueUserAPC2");
	say("QueueUserAPC2", "%d", g_apc2 != NULL);
	if (g_apc2) {
		waiting_thread();
		fill();
		g_outside = 0;
		kicks(APC, false);
		say("  came outside of the loop", "%ld", g_outside);
		say("  stack used", "%u bytes", depth(g_stack + STACK - 256));
		kicks(APC, true);
	}
	return 0;
}
