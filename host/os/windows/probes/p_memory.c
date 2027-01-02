/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 xnu-um contributors
 *
 * Memory: single 4 KiB pages of one shared section at chosen addresses (placeholders), their cost, page protection,
 * large sparse reservations, giving memory back.
 */
#include "probe.h"

#define KWIN_BASE 0x00ff80000000ull      /* the kernel window of include/um/hostops.h */
#define KWIN_END  0x018000000000ull
#define RESERVE_PLACEHOLDER  0x00040000u
#define REPLACE_PLACEHOLDER  0x00004000u
#define PRESERVE_PLACEHOLDER 0x00000002u
#define MANY 20000u

typedef PVOID (WINAPI *alloc2_fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID (WINAPI *map3_fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL (WINAPI *unmap2_fn)(HANDLE, PVOID, ULONG);
typedef DWORD (WINAPI *discard_fn)(PVOID, SIZE_T);

static alloc2_fn alloc2;
static map3_fn map3;
static unmap2_fn unmap2;

/* cut [at, at + size) out of the placeholder that holds it */
static BOOL split(uint64_t at, uint64_t size)
{
	return VirtualFree((void *)(uintptr_t)at, size, MEM_RELEASE | PRESERVE_PLACEHOLDER);
}

static void *map_at(HANDLE sec, uint64_t at, uint64_t off, uint64_t size, ULONG prot)
{
	return map3(sec, GetCurrentProcess(), (void *)(uintptr_t)at, off, size, REPLACE_PLACEHOLDER, prot, NULL, 0);
}

static void placeholders(void)
{
	static uint64_t cut[MANY], map[MANY], prot[MANY], unmap[MANY];
	const uint64_t size = 1ull << 30;
	void *w = alloc2(NULL, (void *)(uintptr_t)KWIN_BASE, KWIN_END - KWIN_BASE, MEM_RESERVE | RESERVE_PLACEHOLDER,
	    PAGE_NOACCESS, NULL, 0);
	say("kernel window reserved as a placeholder", "%d, error %lu", w != NULL, w ? 0 : GetLastError());
	if (!w)
		return;
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT, 0, (DWORD)size,
	    NULL);
	if (!sec) {
		say("1 GiB section", "error %lu", GetLastError());
		return;
	}

	/* page 5 of the section at two addresses, none of them a multiple of 64 KiB */
	uint64_t a = KWIN_BASE + 0x1000, b = KWIN_BASE + 0x7000;
	volatile uint32_t *pa = NULL, *pb = NULL;
	if (split(a, PAGE))
		pa = map_at(sec, a, 5 * PAGE, PAGE, PAGE_READWRITE);
	say("one page at a 4 KiB address and offset", "%d, error %lu", pa != NULL, pa ? 0 : GetLastError());
	if (split(b, PAGE))
		pb = map_at(sec, b, 5 * PAGE, PAGE, PAGE_EXECUTE_READ);
	say("the same page again, executable", "%d, error %lu", pb != NULL, pb ? 0 : GetLastError());
	if (pa && pb) {
		pa[0] = 0xc3;            /* ret */
		say("both show the same memory", "%d", pb[0] == 0xc3);
		((void (*)(void))(uintptr_t)b)();
		say("code written through one runs at the other", "1");
	}

	/* every page its own view, in an order that no neighbour can be merged */
	unsigned i, done = 0, broken = 0;
	uint64_t t0, t1, t2, t3, base = KWIN_BASE + (1ull << 30);
	for (i = 0; i < MANY; i++) {
		uint64_t at = base + i * 2 * PAGE;
		t0 = now_ns();
		if (!split(at, PAGE))
			break;
		t1 = now_ns();
		volatile uint32_t *p = map_at(sec, at, (uint64_t)(MANY - i) * PAGE, PAGE, PAGE_READWRITE);
		t2 = now_ns();
		if (!p)
			break;
		p[0] = i;
		cut[i] = t1 - t0;
		map[i] = t2 - t1;
		done++;
	}
	say("single-page views held at once", "%u of %u, error %lu", done, MANY, done == MANY ? 0 : GetLastError());
	for (i = 0; i < done; i++) {
		DWORD old;
		uint64_t at = base + i * 2 * PAGE;
		broken += *(volatile uint32_t *)(uintptr_t)at != i;
		t0 = now_ns();
		BOOL okp = VirtualProtect((void *)(uintptr_t)at, PAGE, PAGE_READONLY, &old);
		t1 = now_ns();
		BOOL oku = unmap2(GetCurrentProcess(), (void *)(uintptr_t)at, PRESERVE_PLACEHOLDER);
		t3 = now_ns();
		broken += !okp || !oku;
		prot[i] = t1 - t0;
		unmap[i] = t3 - t1;
	}
	say("wrong contents or failed calls", "%u", broken);
	say_times("split a placeholder", cut, done);
	say_times("map a page", map, done);
	say_times("protect a page", prot, done);
	say_times("unmap a page", unmap, done);
	CloseHandle(sec);
}

static void give_back(void)
{
	const uint64_t size = 1ull << 20;
	MEMORYSTATUSEX m = { .dwLength = sizeof(m) };
	discard_fn discard = (discard_fn)api("kernelbase.dll", "DiscardVirtualMemory");
	DWORD r;

	volatile uint8_t *p = VirtualAlloc(NULL, 64ull << 30, MEM_RESERVE, PAGE_NOACCESS);
	say("64 GiB reserved, nothing committed", "%d", p != NULL);
	if (p && VirtualAlloc((void *)(p + PAGE), size, MEM_COMMIT, PAGE_READWRITE)) {
		p[PAGE] = 1;
		BOOL ok = VirtualFree((void *)(p + PAGE), size, MEM_DECOMMIT) &&
		    VirtualAlloc((void *)(p + PAGE), size, MEM_COMMIT, PAGE_READWRITE) != NULL;
		say("private memory given back and taken again reads zero", "%d", ok && p[PAGE] == 0);
	}

	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, 16, 0, NULL);
	say("64 GiB section, nothing committed", "%d, error %lu", sec != NULL, sec ? 0 : GetLastError());
	volatile uint8_t *v = sec ? MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
	if (v && VirtualAlloc((void *)(v + PAGE), size, MEM_COMMIT, PAGE_READWRITE)) {
		v[PAGE] = 1;
		BOOL ok = VirtualFree((void *)(v + PAGE), size, MEM_DECOMMIT);
		say("decommit in a section view", "%d, error %lu", ok, ok ? 0 : GetLastError());
		if (discard) {
			r = discard((void *)(v + PAGE), size);
			say("discard in a section view", "error %lu, first byte after it %u", r, v[PAGE]);
		}
	}
	if (GlobalMemoryStatusEx(&m))
		say("memory", "%llu MiB, commit limit %llu MiB", m.ullTotalPhys >> 20, m.ullTotalPageFile >> 20);
}

static void copy_on_write(void)
{
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 0x10000, NULL);
	volatile uint8_t *s = sec ? MapViewOfFile(sec, FILE_MAP_WRITE, 0, 0, 0) : NULL;
	volatile uint8_t *c = sec ? MapViewOfFile(sec, FILE_MAP_COPY, 0, 0, 0) : NULL;
	if (!s || !c)
		return;
	s[0] = 1;
	s[PAGE] = 1;
	c[0] = 2;
	s[PAGE] = 3;
	say("copy on write is per page", "%d", s[0] == 1 && c[0] == 2 && c[PAGE] == 3);
}

int main(void)
{
	alloc2 = (alloc2_fn)api("kernelbase.dll", "VirtualAlloc2");
	map3 = (map3_fn)api("kernelbase.dll", "MapViewOfFile3");
	unmap2 = (unmap2_fn)api("kernelbase.dll", "UnmapViewOfFile2");
	say("placeholder functions", "%d", alloc2 && map3 && unmap2);
	if (alloc2 && map3 && unmap2)
		placeholders();
	give_back();
	copy_on_write();
	return 0;
}
