/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * Windows Hypervisor Platform: is it there, and what do the steps cost that an engine on top of it would take: leaving
 * the virtual CPU, a system call that stays inside it, cancelling a running CPU, mapping single pages of a file.
 *
 * The guest is a few instructions in 64-bit mode with one 2 MiB page mapped 1:1, usable from ring 3.
 */
#include "probe.h"
#include <WinHvPlatform.h>

#define RAM      0x200000ull
#define G_PML4   0x10000ull
#define G_PDPT   0x11000ull
#define G_PD     0x12000ull
#define G_OUT    0x1000ull               /* ring 0: leaves through a port, for ever */
#define G_HLT    0x1100ull               /* ring 0: counts and halts, for ever */
#define G_SPIN   0x1200ull               /* ring 0: spins */
#define G_READ   0x1300ull               /* ring 0: reads byte [rbx], leaves through a port */
#define G_ENTER  0x1400ull               /* ring 0: to ring 3 */
#define G_SYSC   0x2000ull               /* system call entry */
#define G_USER   0x3000ull               /* ring 3: makes system calls */
#define G_FPAGE  0x100000ull
#define G_DPAGE  0x101000ull
#define CALLS    1000000u
#define N        5000u

static uint64_t samples[N];
static WHV_PARTITION_HANDLE part;

#define FN(name) static __typeof__(&name) p_##name
FN(WHvGetCapability); FN(WHvCreatePartition); FN(WHvSetPartitionProperty); FN(WHvSetupPartition);
FN(WHvDeletePartition); FN(WHvMapGpaRange); FN(WHvUnmapGpaRange); FN(WHvCreateVirtualProcessor);
FN(WHvDeleteVirtualProcessor); FN(WHvRunVirtualProcessor); FN(WHvCancelRunVirtualProcessor);
FN(WHvSetVirtualProcessorRegisters); FN(WHvGetVirtualProcessorRegisters);

static int load(void)
{
#define GET(name) if (!(p_##name = (__typeof__(&name))api("WinHvPlatform.dll", #name))) return 0
	GET(WHvGetCapability); GET(WHvCreatePartition); GET(WHvSetPartitionProperty); GET(WHvSetupPartition);
	GET(WHvDeletePartition); GET(WHvMapGpaRange); GET(WHvUnmapGpaRange); GET(WHvCreateVirtualProcessor);
	GET(WHvDeleteVirtualProcessor); GET(WHvRunVirtualProcessor); GET(WHvCancelRunVirtualProcessor);
	GET(WHvSetVirtualProcessorRegisters); GET(WHvGetVirtualProcessorRegisters);
	return 1;
}

static int ok(const char *what, HRESULT h)
{
	if (SUCCEEDED(h))
		return 1;
	say(what, "fails, %#lx", (unsigned long)h);
	return 0;
}

static HRESULT set1(WHV_REGISTER_NAME name, uint64_t v)
{
	WHV_REGISTER_VALUE r;
	memset(&r, 0, sizeof(r));
	r.Reg64 = v;
	return p_WHvSetVirtualProcessorRegisters(part, 0, &name, 1, &r);
}

static WHV_X64_SEGMENT_REGISTER segment(uint16_t selector, uint16_t attributes)
{
	WHV_X64_SEGMENT_REGISTER s;
	memset(&s, 0, sizeof(s));
	s.Limit = 0xffffffffu;
	s.Selector = selector;
	s.Attributes = attributes;
	return s;
}

static int start_state(void)
{
	static const WHV_REGISTER_NAME name[] = {
		WHvX64RegisterCr0, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer, WHvX64RegisterStar,
		WHvX64RegisterLstar, WHvX64RegisterSfmask, WHvX64RegisterRflags, WHvX64RegisterRsp,
		WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterEs,
	};
	WHV_REGISTER_VALUE v[sizeof(name) / sizeof(name[0])];
	memset(v, 0, sizeof(v));
	v[0].Reg64 = 0x80050033;                 /* paging, write protect, protected mode, x87 error, monitor */
	v[1].Reg64 = G_PML4;
	v[2].Reg64 = 0x620;                      /* PAE, SSE */
	v[3].Reg64 = 0x501;                      /* long mode, syscall */
	v[4].Reg64 = 0x0013000800000000ull;      /* syscall: cs 0x08, ss 0x10; sysret: cs 0x23, ss 0x1b */
	v[5].Reg64 = G_SYSC;
	v[6].Reg64 = 0x200;
	v[7].Reg64 = 2;
	v[8].Reg64 = 0x80000;
	v[9].Segment = segment(0x08, 0xa09b);
	v[10].Segment = segment(0x10, 0xc093);
	v[11].Segment = segment(0x10, 0xc093);
	v[12].Segment = segment(0x10, 0xc093);
	return ok("set the registers", p_WHvSetVirtualProcessorRegisters(part, 0, name, sizeof(name) / sizeof(name[0]), v));
}

static void code(uint8_t *ram)
{
	static const uint8_t c_out[] = { 0xe6, 0x10, 0xeb, 0xfc };                       /* out %al, $0x10; jmp */
	static const uint8_t c_hlt[] = { 0x48, 0xff, 0xc1, 0xf4, 0xeb, 0xfa };           /* inc %rcx; hlt; jmp */
	static const uint8_t c_spin[] = { 0xf3, 0x90, 0xeb, 0xfc };                      /* pause; jmp */
	static const uint8_t c_read[] = { 0x0f, 0xb6, 0x03, 0xe6, 0x12 };                /* movzbl (%rbx), %eax; out */
	static const uint8_t c_enter[] = { 0x48, 0x0f, 0x07 };                           /* sysretq */
	static const uint8_t c_sysc[] = { 0x48, 0x85, 0xc0, 0x75, 0x03, 0x48, 0x0f, 0x07, 0xe6, 0x11, 0xf4 };
	                                                     /* test %rax, %rax; jnz 1f; sysretq; 1: out %al, $0x11; hlt */
	uint8_t c_user[] = { 0x31, 0xc0, 0xbb, 0, 0, 0, 0, 0x0f, 0x05, 0xff, 0xcb, 0x75, 0xfa, 0xb8, 1, 0, 0, 0, 0x0f, 0x05 };
	                       /* xor %eax, %eax; mov $CALLS, %ebx; 1: syscall; dec %ebx; jnz 1b; mov $1, %eax; syscall */
	const uint32_t n = CALLS;
	memcpy(c_user + 3, &n, 4);
	memcpy(ram + G_OUT, c_out, sizeof(c_out));
	memcpy(ram + G_HLT, c_hlt, sizeof(c_hlt));
	memcpy(ram + G_SPIN, c_spin, sizeof(c_spin));
	memcpy(ram + G_READ, c_read, sizeof(c_read));
	memcpy(ram + G_ENTER, c_enter, sizeof(c_enter));
	memcpy(ram + G_SYSC, c_sysc, sizeof(c_sysc));
	memcpy(ram + G_USER, c_user, sizeof(c_user));
	*(uint64_t *)(ram + G_PML4) = G_PDPT | 7;
	*(uint64_t *)(ram + G_PDPT) = G_PD | 7;
	*(uint64_t *)(ram + G_PD) = 0x87;
}

static HRESULT run(WHV_RUN_VP_EXIT_CONTEXT *x)
{
	memset(x, 0, sizeof(*x));
	return p_WHvRunVirtualProcessor(part, 0, x, sizeof(*x));
}

static void exits(void)
{
	WHV_RUN_VP_EXIT_CONTEXT x;
	unsigned i;

	set1(WHvX64RegisterRip, G_OUT);
	for (i = 0; i < N; i++) {
		uint64_t t = now_ns();
		if (!ok("run", run(&x)))
			return;
		if (x.ExitReason != WHvRunVpExitReasonX64IoPortAccess) {
			say("port exit", "got exit reason %#x instead", (unsigned)x.ExitReason);
			return;
		}
		set1(WHvX64RegisterRip, x.VpContext.Rip + x.VpContext.InstructionLength);
		samples[i] = now_ns() - t;
	}
	say_times("leave by a port, set rip, enter", samples, N);

	set1(WHvX64RegisterRip, G_HLT);
	set1(WHvX64RegisterRcx, 0);
	for (i = 0; i < N; i++) {
		uint64_t t = now_ns();
		if (!ok("run", run(&x)) || x.ExitReason != WHvRunVpExitReasonX64Halt) {
			say("halt exit", "got exit reason %#x instead", (unsigned)x.ExitReason);
			break;
		}
		samples[i] = now_ns() - t;
	}
	WHV_REGISTER_NAME rcx = WHvX64RegisterRcx;
	WHV_REGISTER_VALUE v;
	memset(&v, 0, sizeof(v));
	p_WHvGetVirtualProcessorRegisters(part, 0, &rcx, 1, &v);
	say_times("leave by halt, enter", samples, i);
	say("halts made by the guest", "%llu of %u", (unsigned long long)v.Reg64, i);
}

static void system_calls(void)
{
	WHV_RUN_VP_EXIT_CONTEXT x;
	if (!start_state())
		return;
	set1(WHvX64RegisterRcx, G_USER);
	set1(WHvX64RegisterR11, 2);
	set1(WHvX64RegisterRip, G_ENTER);
	uint64_t t = now_ns();
	if (!ok("run", run(&x)))
		return;
	t = now_ns() - t;
	if (x.ExitReason != WHvRunVpExitReasonX64IoPortAccess || x.IoPortAccess.PortNumber != 0x11)
		say("system calls inside the guest", "ended with exit reason %#x at %#llx", (unsigned)x.ExitReason,
		    (unsigned long long)x.VpContext.Rip);
	else
		say("ring 3 to ring 0 and back inside the guest", "%.1f ns, %u times", (double)t / CALLS, CALLS);
	start_state();
}

static volatile uint64_t cancel_at;

static DWORD WINAPI canceller(void *arg)
{
	(void)arg;
	Sleep(2);
	cancel_at = now_ns();
	p_WHvCancelRunVirtualProcessor(part, 0, 0);
	return 0;
}

static void cancels(void)
{
	WHV_RUN_VP_EXIT_CONTEXT x;
	unsigned i;
	set1(WHvX64RegisterRip, G_SPIN);
	for (i = 0; i < 200; i++) {
		HANDLE h = CreateThread(NULL, 0, canceller, NULL, 0, NULL);
		if (!h || !ok("run", run(&x)))
			break;
		uint64_t t = now_ns();
		WaitForSingleObject(h, 5000);
		CloseHandle(h);
		if (x.ExitReason != WHvRunVpExitReasonCanceled) {
			say("cancel", "got exit reason %#x instead", (unsigned)x.ExitReason);
			break;
		}
		samples[i] = t - cancel_at;
	}
	say_times("cancel a running CPU", samples, i);
}

/* what the guest reads at gpa */
static void guest_reads(const char *name, uint64_t gpa)
{
	WHV_RUN_VP_EXIT_CONTEXT x;
	set1(WHvX64RegisterRbx, gpa);
	set1(WHvX64RegisterRip, G_READ);
	if (!ok("run", run(&x)))
		return;
	if (x.ExitReason == WHvRunVpExitReasonX64IoPortAccess)
		say(name, "%#llx", (unsigned long long)x.IoPortAccess.Rax);
	else
		say(name, "exit reason %#x", (unsigned)x.ExitReason);
}

static void mappings(void)
{
	char self[MAX_PATH];
	WHV_MAP_GPA_RANGE_FLAGS ro = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute;
	WHV_MAP_GPA_RANGE_FLAGS rw = ro | WHvMapGpaRangeFlagWrite;
	unsigned i;

	/* page 1 of this program's own file, read-only */
	GetModuleFileNameA(NULL, self, sizeof(self));
	HANDLE f = CreateFileA(self, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	HANDLE m = f == INVALID_HANDLE_VALUE ? NULL : CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
	uint8_t *v = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
	if (v) {
		say("file page, here", "%#x", v[PAGE]);
		if (ok("map a file page", p_WHvMapGpaRange(part, v + PAGE, G_FPAGE, PAGE, WHvMapGpaRangeFlagRead)))
			guest_reads("file page, in the guest", G_FPAGE);
	}

	/* memory that is given back while it is mapped */
	uint8_t *d = VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!d)
		return;
	d[PAGE] = 7;
	if (!ok("map a private page", p_WHvMapGpaRange(part, d + PAGE, G_DPAGE, PAGE, rw)))
		return;
	guest_reads("private page", G_DPAGE);
	VirtualFree(d + PAGE, PAGE, MEM_DECOMMIT);
	guest_reads("after decommit", G_DPAGE);
	if (VirtualAlloc(d + PAGE, PAGE, MEM_COMMIT, PAGE_READWRITE)) {
		guest_reads("after commit again", G_DPAGE);
		d[PAGE] = 9;
		guest_reads("after a write here", G_DPAGE);
	}
	for (i = 0; i < N; i++) {
		uint64_t t = now_ns();
		if (FAILED(p_WHvUnmapGpaRange(part, G_DPAGE, PAGE)) ||
		    FAILED(p_WHvMapGpaRange(part, d + PAGE, G_DPAGE, PAGE, rw)))
			break;
		samples[i] = now_ns() - t;
	}
	say_times("unmap and map one guest page", samples, i);
}

int main(void)
{
	WHV_CAPABILITY c;
	WHV_PARTITION_PROPERTY p;
	UINT32 got = 0;

	if (!load()) {
		say("hypervisor platform", "WinHvPlatform.dll is not installed or too old");
		return 0;
	}
	memset(&c, 0, sizeof(c));
	if (!ok("WHvGetCapability", p_WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &c, sizeof(c), &got)))
		return 0;
	say("hypervisor platform usable", "%d", (int)c.HypervisorPresent);
	if (!c.HypervisorPresent)
		return 0;

	uint8_t *ram = VirtualAlloc(NULL, RAM, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!ram)
		return 1;
	code(ram);
	memset(&p, 0, sizeof(p));
	p.ProcessorCount = 1;
	if (!ok("create a partition", p_WHvCreatePartition(&part)))
		return 0;
	if (ok("set the CPU count", p_WHvSetPartitionProperty(part, WHvPartitionPropertyCodeProcessorCount, &p, sizeof(p))) &&
	    ok("set up the partition", p_WHvSetupPartition(part)) &&
	    ok("map guest memory", p_WHvMapGpaRange(part, ram, 0, RAM, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
	    WHvMapGpaRangeFlagExecute)) &&
	    ok("create a virtual CPU", p_WHvCreateVirtualProcessor(part, 0, 0))) {
		if (start_state()) {
			exits();
			system_calls();
			cancels();
			mappings();
		}
		p_WHvDeleteVirtualProcessor(part, 0);
	}
	p_WHvDeletePartition(part);
	return 0;
}
