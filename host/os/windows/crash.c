/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Faults on Windows, in place of core/crash.c: those of kernel code go to the kernel, every other ends the program with
 * a short report. */
#include "win.h"
#include "loader.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdio.h>

struct um_image *um_kernel_image;

/* Code outside the kernel window is the host's: this program, or a library of Windows */
void um_host_text_init(void) { }
int um_addr_is_host_text(uint64_t pc) { return !um_kva_is_kernel(pc); }

static int safe_read(uint64_t addr, void *buf, size_t n)
{
	SIZE_T got;
	return ReadProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)addr, buf, n, &got) && got == n ? 0 : -1;
}
int um_safe_write(uint64_t addr, const void *buf, size_t n)
{
	SIZE_T put;
	return WriteProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)addr, buf, n, &put) && put == n ? 0 : -1;
}

static void say(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(b) - 1)
		n = (int)sizeof(b) - 1;
	if (n > 0)
		os_say(b, (uint64_t)n);
}

static void describe(uint64_t a)
{
	struct um_image *const im = um_image_for_addr(a);
	uint64_t off = 0;
	const char *const s = im ? um_image_addr_to_sym(im, a, &off) : NULL;
	if (im)
		say("  frame %#llx = %s+%#llx (%s, vm %#llx)\n", (unsigned long long)a, s ? s : "?", (unsigned long long)off,
		    im->path, (unsigned long long)(a - im->slide));
	else {
		/* in which image; asking for its name would take a lock that this thread may hold */
		MEMORY_BASIC_INFORMATION m;
		const uint64_t me = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);
		if (!VirtualQuery((void *)(uintptr_t)a, &m, sizeof(m)) || m.Type != MEM_IMAGE)
			m.AllocationBase = NULL;
		off = a - (uint64_t)(uintptr_t)m.AllocationBase;
		say("  frame %#llx = %s+%#llx\n", (unsigned long long)a, !m.AllocationBase ? "no image " :
		    a - off == me ? "xnu-um.exe" : "a library", (unsigned long long)off);
	}
}

/* as in core/crash.c: along the frame pointers, over at most two changes of the stack */
void um_backtrace(uint64_t fp, uint64_t sp, int max)
{
	int changes = 0;
	for (int i = 0; i < max && fp && !(fp & 7); i++) {
		uint64_t f[2];
		if ((fp < sp || fp > sp + (64u << 20)) && (!i || ++changes > 2))
			return;
		if (safe_read(fp, f, sizeof(f)) || !f[1])
			return;
		describe(f[1]);
		sp = fp;
		fp = f[0];
	}
}

/* ExitProcess would run code of libraries, on whatever stack this is */
static void __attribute__((noreturn)) end(int code)
{
	TerminateProcess(GetCurrentProcess(), (UINT)code);
	for (;;)
		;
}

static bool fault(os_context *c, const struct os_fault *f)
{
	static __thread int depth;
	static const struct { const char *name; int code; } kinds[] = {    /* the codes are those of Linux */
		[OS_FAULT_MEMORY] = { "memory", 139 }, [OS_FAULT_ILLEGAL] = { "no instruction", 132 },
		[OS_FAULT_BREAK] = { "breakpoint", 133 }, [OS_FAULT_DIVIDE] = { "arithmetic", 136 },
	};
	const int code = kinds[f->kind].code;
	if (++depth > 3)
		end(code);
	if (um_kernel_fault(c, f)) {
		depth--;
		return true;
	}
	struct os_regs r;
	os_context_get(c, &r);
	if (um_crash_claim() != 1)
		um_crash_wait(code);
	say("\nxnu-um: fatal signal %d (%s): address %#llx, access %d, rip %#llx, vCPU %d\n", code - 128, kinds[f->kind].name,
	    (unsigned long long)f->addr, f->access, (unsigned long long)r.rip, (int)um_cpu_self());
	um_arch_dump(c);
	describe(r.rip);
	um_backtrace(r.rbp, r.rsp, 24);
	um_kernel_logs_dump();
	um_crash_flush_console();
	end(code);
}

void um_crash_handlers_init(void)
{
	if (os_on_fault(fault))
		um_host_abort("cannot handle faults");
}
void um_kernel_logs_dump(void) { }         /* not there */
