/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Is the kernel window free when the program starts? Takes it, and says what lies there when it can't. Where Windows
 * puts stacks and heaps changes from start to start, so one start proves nothing: build.sh starts it many times. */
#include "win.h"
#include <psapi.h>
#include <stdio.h>
#include <um/hostops.h>

static const char *what(const MEMORY_BASIC_INFORMATION *m, char *name, DWORD n)
{
	static HANDLE heap[64];
	const uint64_t lo = (uint64_t)(uintptr_t)m->AllocationBase;
	const DWORD heaps = GetProcessHeaps(64, heap);
	ULONG_PTR sl, sh;
	GetCurrentThreadStackLimits(&sl, &sh);
	if (m->Type != MEM_PRIVATE)
		return K32GetMappedFileNameA(GetCurrentProcess(), m->BaseAddress, name, n) ? name : "no file";
	if (lo == sl)
		return "stack of the first thread";
	for (DWORD i = 0; i < heaps && i < 64; i++)
		if ((uint64_t)(uintptr_t)heap[i] == lo)
			return "heap";
	return "";
}

int main(void)
{
	void *p;
	const int e = os_area_take((void *)(uintptr_t)UM_KWIN_BASE, UM_KWIN_END - UM_KWIN_BASE, 0, true, &p);
	if (!e)
		return 0;
	printf("taken (error %d):", e);
	for (uint64_t a = UM_KWIN_BASE; a < UM_KWIN_END;) {
		MEMORY_BASIC_INFORMATION m;
		char name[MAX_PATH];
		if (!VirtualQuery((void *)(uintptr_t)a, &m, sizeof(m)))
			break;
		if (m.State != MEM_FREE)
			printf(" %p+%#llx %s%s %s;", m.BaseAddress, (unsigned long long)m.RegionSize,
			       m.State == MEM_COMMIT ? "" : "reserved ",
			       m.Type == MEM_IMAGE ? "image" : m.Type == MEM_MAPPED ? "mapped" : "private",
			       what(&m, name, sizeof(name)));
		a = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize;
	}
	printf("\n");
	return 1;
}
