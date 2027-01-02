/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * os.h on Windows: faults and kicks. A fault comes to a vectored exception handler, a kick is a special user APC: both
 * run on the thread itself, and on the stack it has just then. Windows puts its records below rsp at once, without a
 * gap, so code that is interrupted must not keep anything there, and a stack needs room for some KiB more. */
#include "win.h"
#include "teb.h"
#include <errno.h>
#include <string.h>

void os_context_get(const os_context *p, struct os_regs *r)
{
	const CONTEXT *const c = (const CONTEXT *)(const void *)p;
	*r = (struct os_regs){ c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15, c->Rdi, c->Rsi, c->Rbp, c->Rbx,
	                       c->Rdx, c->Rax, c->Rcx, c->Rsp, c->Rip, c->EFlags };
}
void os_context_set(os_context *p, const struct os_regs *r)
{
	CONTEXT *const c = (CONTEXT *)(void *)p;
	c->R8 = r->r8; c->R9 = r->r9; c->R10 = r->r10; c->R11 = r->r11;
	c->R12 = r->r12; c->R13 = r->r13; c->R14 = r->r14; c->R15 = r->r15;
	c->Rdi = r->rdi; c->Rsi = r->rsi; c->Rbp = r->rbp; c->Rbx = r->rbx;
	c->Rdx = r->rdx; c->Rax = r->rax; c->Rcx = r->rcx; c->Rsp = r->rsp;
	c->Rip = r->rip; c->EFlags = (DWORD)r->rflags;
}

/* ---------------- faults ---------------- */
static bool (*g_fault)(os_context *, const struct os_fault *);

static LONG CALLBACK fault(EXCEPTION_POINTERS *e)
{
	const EXCEPTION_RECORD *const x = e->ExceptionRecord;
	CONTEXT *const c = e->ContextRecord;
	struct os_fault f = { .access = OS_READ, .addr = ~0ull };
	int behind = 0;
	switch (x->ExceptionCode) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_IN_PAGE_ERROR:
		f.kind = OS_FAULT_MEMORY;
		f.access = x->ExceptionInformation[0] == 8 ? OS_EXEC : x->ExceptionInformation[0] == 1 ? OS_WRITE : OS_READ;
		f.addr = x->ExceptionInformation[1];
		break;
	case EXCEPTION_PRIV_INSTRUCTION:           /* the same fault of the processor as an address that is none */
		f.kind = OS_FAULT_MEMORY;
		break;
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		f.kind = OS_FAULT_ILLEGAL;
		break;
	case EXCEPTION_BREAKPOINT:                 /* Windows puts rip back onto the int3 */
		f.kind = OS_FAULT_BREAK;
		behind = 1;
		break;
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_INVALID_OPERATION:
	case EXCEPTION_FLT_OVERFLOW:
	case EXCEPTION_FLT_UNDERFLOW:
	case EXCEPTION_FLT_INEXACT_RESULT:
	case EXCEPTION_FLT_DENORMAL_OPERAND:
		f.kind = OS_FAULT_DIVIDE;
		break;
	default:
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const DWORD last = GetLastError();
	const int err = errno;
	c->Rip += (DWORD64)behind;
	const bool on = g_fault((os_context *)(void *)c, &f);
	if (!on)
		c->Rip -= (DWORD64)behind;
	errno = err;
	SetLastError(last);
	return on ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

int os_on_fault(bool (*fn)(os_context *, const struct os_fault *))
{
	g_fault = fn;
	return AddVectoredExceptionHandler(1, fault) ? 0 : ENOMEM;
}

/* ---------------- kicks ---------------- */
typedef BOOL (WINAPI *queue_fn)(PAPCFUNC, HANDLE, ULONG_PTR, int);
static queue_fn g_queue;                   /* QueueUserAPC2: Windows 11, Windows Server 2022 */
static void (*g_kick)(os_context *);

struct apc { ULONG_PTR arg; CONTEXT *context; ULONG_PTR reserved[2]; };     /* APC_CALLBACK_DATA */
static void CALLBACK kick(ULONG_PTR p)
{
	const DWORD last = GetLastError();
	const int err = errno;
	g_kick((os_context *)(void *)((const struct apc *)p)->context);
	errno = err;
	SetLastError(last);
}

int os_on_kick(void (*fn)(os_context *))
{
	const HMODULE m = GetModuleHandleA("kernelbase.dll");
	g_kick = fn;
	g_queue = m ? (queue_fn)(void *)GetProcAddress(m, "QueueUserAPC2") : NULL;
	return g_queue ? 0 : ENOTSUP;
}

/* a handle, which the program keeps; handles fit in 32 bits */
os_thread_t os_thread_self(void)
{
	return (os_thread_t)(intptr_t)OpenThread(THREAD_SET_CONTEXT | THREAD_GET_CONTEXT, FALSE, GetCurrentThreadId());
}
int os_kick(os_thread_t t)
{
	return g_queue(kick, (HANDLE)(intptr_t)t, 0, 0x10001 /* special, with the registers */) ? 0 : win_error();
}

/* ---------------- threads ---------------- */
int os_fault_stack(void) { return 0; }             /* Windows uses the stack that is interrupted */
void os_take_kicks(bool yes) { (void)yes; }        /* nobody kicks the others */
uint32_t os_thread_id(void) { return GetCurrentThreadId(); }

/* The slots of teb.h. Windows hands out the lowest free one, and few are taken when a program starts. */
static void __attribute__((constructor)) slots(void)
{
	static const unsigned want[] = { SLOT_V0, SLOT_V1, SLOT_V2, SLOT_V3, SLOT_HST_TOP, SLOT_HST_DEPTH,
	                                 SLOT_THIS_CPU };
	const unsigned n = sizeof(want) / sizeof(*want);
	uint64_t got = 0, mine = 0;
	for (DWORD i; (i = TlsAlloc()) != TLS_OUT_OF_INDEXES;) {
		if (i >= 64) {
			TlsFree(i);
			break;
		}
		got |= 1ull << i;
	}
	for (unsigned k = 0; k < n; k++)
		mine |= 1ull << want[k];
	for (unsigned i = 0; i < 64; i++)
		if (got >> i & 1 & ~(mine >> i))
			TlsFree(i);
	if ((got & mine) != mine) {
		static const char m[] = "xnu-um: a library has taken a thread slot that the kernel needs\n";
		os_say(m, sizeof(m) - 1);
		ExitProcess(1);
	}
}
void os_thread_words(void *a, void *b)
{
	__writegsqword(TEB_SLOT(SLOT_HST_TOP), (uintptr_t)a);
	__writegsqword(TEB_SLOT(SLOT_HST_DEPTH), (uintptr_t)b);
}

static DWORD_PTR cpus(void)                        /* of the thread's group of at most 64 */
{
	DWORD_PTR mine = 0, all;
	return GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) ? mine : 0;
}
uint32_t os_cpus(void)
{
	const int n = __builtin_popcountll(cpus());
	return n ? (uint32_t)n : 1;
}
int os_thread_pin(uint32_t n)
{
	DWORD_PTR m = cpus();
	if (!m)
		return -1;
	for (n %= (uint32_t)__builtin_popcountll(m); n; n--)
		m &= m - 1;
	return SetThreadAffinityMask(GetCurrentThread(), m & -m) ? __builtin_ctzll(m) : -1;
}
