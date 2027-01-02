/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * Which addresses does a Windows process leave free? macOS programs for x86_64 need fixed ones, and so does the kernel
 * window (include/um/hostops.h).
 */
#include "probe.h"

typedef LONG (WINAPI *rtl_get_version_fn)(OSVERSIONINFOW *);

/* what lies in [lo, hi) */
static void range(const char *name, uint64_t lo, uint64_t hi)
{
	uint64_t at = lo, used = 0, first = 0;
	unsigned regions = 0;
	MEMORY_BASIC_INFORMATION m;
	while (at < hi) {
		if (!VirtualQuery((void *)(uintptr_t)at, &m, sizeof(m))) {
			say(name, "VirtualQuery fails at %#llx, error %lu", (unsigned long long)at, GetLastError());
			break;
		}
		uint64_t end = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize;
		if (end > hi)
			end = hi;
		if (m.State != MEM_FREE) {
			if (!regions++)
				first = at;
			used += end - at;
		}
		at = end;
	}
	say(name, "%#llx-%#llx: %u used regions, %llu KiB, first at %#llx", (unsigned long long)lo,
	    (unsigned long long)hi, regions, (unsigned long long)(used >> 10), (unsigned long long)first);
}

int main(void)
{
	SYSTEM_INFO si;
	OSVERSIONINFOW v = { .dwOSVersionInfoSize = sizeof(v) };
	rtl_get_version_fn get_version = (rtl_get_version_fn)api("ntdll.dll", "RtlGetVersion");
	int local;

	if (get_version && !get_version(&v))
		say("windows", "%lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
	GetSystemInfo(&si);
	say("page size", "%lu", si.dwPageSize);
	say("allocation granularity", "%lu", si.dwAllocationGranularity);
	say("CPUs", "%lu", si.dwNumberOfProcessors);
	say("application addresses", "%p-%p", si.lpMinimumApplicationAddress, si.lpMaximumApplicationAddress);
	say("rdgsbase/wrgsbase allowed", "%d", (int)IsProcessorFeaturePresent(22));
	say("virtualization enabled in firmware", "%d", (int)IsProcessorFeaturePresent(21));

	say("ntdll", "%p", (void *)GetModuleHandleA("ntdll.dll"));
	say("kernel32", "%p", (void *)GetModuleHandleA("kernel32.dll"));
	say("program", "%p", (void *)GetModuleHandleA(NULL));
	say("TEB", "%p", (void *)NtCurrentTeb());
	say("stack", "%p", (void *)&local);

	range("macOS program", 0x100000000ull, 0x200000000ull);
	range("macOS shared region", 0x7ff800000000ull, 0x7ffffe000000ull);
	range("macOS commpage", 0x7fffffe00000ull, 0x7fffffe01000ull);
	range("kernel window", 0x00ff80000000ull, 0x018000000000ull);

	PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY cfg;
	PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY cet;
	PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dyn;
	memset(&cfg, 0, sizeof(cfg));
	memset(&cet, 0, sizeof(cet));
	memset(&dyn, 0, sizeof(dyn));
	if (GetProcessMitigationPolicy(GetCurrentProcess(), ProcessControlFlowGuardPolicy, &cfg, sizeof(cfg)))
		say("control flow guard policy", "%#lx", cfg.Flags);
	if (GetProcessMitigationPolicy(GetCurrentProcess(), ProcessUserShadowStackPolicy, &cet, sizeof(cet)))
		say("user shadow stack policy", "%#lx", cet.Flags);
	if (GetProcessMitigationPolicy(GetCurrentProcess(), ProcessDynamicCodePolicy, &dyn, sizeof(dyn)))
		say("dynamic code policy", "%#lx", dyn.Flags);
	return 0;
}
