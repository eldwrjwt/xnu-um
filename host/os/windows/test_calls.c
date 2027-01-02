/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What the calls cost that memory.c makes for a page of its own: each alone, over 50,000 pages. */
#include "win.h"
#include <stdio.h>

#define PG 4096ull
#define N 50000u
typedef PVOID (WINAPI *map3_fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef BOOL (WINAPI *unmap2_fn)(HANDLE, PVOID, ULONG);

static unsigned g_bad;
#define EACH(what, call) do { \
	const uint64_t t = os_now_ns(); \
	for (unsigned i = 0; i < N; i++) { \
		uint8_t *const p = va + i * PG; \
		g_bad += !(call); \
	} \
	printf("%-44s %6.2f us\n", what, (double)(os_now_ns() - t) / 1e3 / N); \
} while (0)

int main(void)
{
	const HMODULE k = GetModuleHandleW(L"kernelbase.dll");
	const map3_fn map3 = (map3_fn)(void *)GetProcAddress(k, "MapViewOfFile3");
	const unmap2_fn unmap2 = (unmap2_fn)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	const HANDLE me = GetCurrentProcess();
	const HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT, 0, 1u << 29, NULL);
	MEMORY_BASIC_INFORMATION m;
	DWORD old;
	void *v;
	if (!map3 || !unmap2 || !h || os_area_take(NULL, (N + 1) * PG, 0, false, &v))
		return 1;
	uint8_t *const va = v;
	for (int round = 1; round <= 2; round++) {
		printf("round %d\n", round);
		EACH("VirtualQuery, placeholder", VirtualQuery(p, &m, sizeof(m)));
		EACH("VirtualFree, cut a page off a placeholder", VirtualFree(p, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
		EACH("MapViewOfFile3", map3(h, me, p, i * 7919u % 131072u * PG, PG, MEM_REPLACE_PLACEHOLDER,
		                            PAGE_EXECUTE_READWRITE, NULL, 0));
		EACH("VirtualProtect, before the first use", VirtualProtect(p, PG, PAGE_READWRITE, &old));
		EACH("first write", (*(volatile uint8_t *)p = 1));
		EACH("VirtualProtect, page in use", VirtualProtect(p, PG, PAGE_READONLY, &old));
		EACH("VirtualQuery, page in use", VirtualQuery(p, &m, sizeof(m)));
		EACH("UnmapViewOfFile2", unmap2(me, p, MEM_PRESERVE_PLACEHOLDER));
		const uint64_t t = os_now_ns();
		g_bad += !VirtualFree(va, (N + 1) * PG, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
		printf("%-44s %6.2f us a page\n", "VirtualFree, join them all", (double)(os_now_ns() - t) / 1e3 / N);
	}
	printf("test-calls: %u calls failed\n", g_bad);
	return g_bad != 0;
}
