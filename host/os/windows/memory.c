/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * os.h on Windows: memory. An area is a placeholder. What is shown in it is a view of a section (RAM, a file) or
 * private memory (zeros), each in a placeholder of exactly its size.
 *
 * Windows takes such a piece away only as a whole. When a part of one is replaced, the piece goes and its rests are
 * made anew: for that moment they are not there, and another thread that uses them faults. So a caller that changes
 * single pages while others are in use asks for single pages from the start (os_ram_show_pages).
 *
 * The record says what each piece is, by its first page: Windows knows where a piece begins, but not what of which
 * section it shows. */
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define PG 4096ull

enum kind { NOTHING, RAM, FILE_OWN, FILE_SHARED, ZEROS };
struct piece {
	uint64_t at, size;                 /* at 0: a free place of the record */
	uint64_t off;
	HANDLE section;                    /* of a file: the piece's own handle */
	enum kind kind;
};

static SRWLOCK g_lock = SRWLOCK_INIT;      /* the record, and every change of an area from its first call to its last */

/* ---------------- the record: open addressing, a fixed number of places ---------------- */
#define PLACES (1u << 20)
#define MOST (PLACES / 4 * 3)
static struct piece *g_rec;
static uint32_t g_n;

static uint32_t place(uint64_t at) { return (uint32_t)((at / PG) * 0x9e3779b97f4a7c15ull >> 44); }

static struct piece *find(uint64_t at)
{
	if (!g_rec)
		return NULL;
	for (uint32_t i = place(at);; i = (i + 1) % PLACES) {
		if (g_rec[i].at == at)
			return &g_rec[i];
		if (!g_rec[i].at)
			return NULL;
	}
}

/* A new piece needs the record below `most`. Emptying may go beyond MOST, as it must work when nothing new does: it
 * adds one piece at most, when it cuts the middle out of one. */
static int room(uint32_t most)
{
	if (!g_rec)
		g_rec = VirtualAlloc(NULL, PLACES * sizeof(*g_rec), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	return !g_rec || g_n >= most ? ENOMEM : 0;
}

static void note(const struct piece *p)
{
	uint32_t i = place(p->at);
	while (g_rec[i].at)
		i = (i + 1) % PLACES;
	g_rec[i] = *p;
	g_n++;
}

static void forget(struct piece *p)
{
	uint32_t hole = (uint32_t)(p - g_rec);
	g_n--;
	for (uint32_t i = (hole + 1) % PLACES; g_rec[i].at; i = (i + 1) % PLACES)
		if ((i - place(g_rec[i].at)) % PLACES >= (i - hole) % PLACES) {  /* it may stand in the hole */
			g_rec[hole] = g_rec[i];
			hole = i;
		}
	g_rec[hole].at = 0;
}

/* ---------------- pieces ---------------- */
typedef PVOID (WINAPI *alloc2_fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef PVOID (WINAPI *map3_fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef BOOL (WINAPI *unmap2_fn)(HANDLE, PVOID, ULONG);
static alloc2_fn g_alloc2;
static map3_fn g_map3;
static unmap2_fn g_unmap2;

/* not in every import library, so asked for by name */
static int calls(void)
{
	HMODULE k = GetModuleHandleW(L"kernelbase.dll");
	if (!g_alloc2 && k) {
		g_map3 = (map3_fn)(void *)GetProcAddress(k, "MapViewOfFile3");
		g_unmap2 = (unmap2_fn)(void *)GetProcAddress(k, "UnmapViewOfFile2");
		g_alloc2 = (alloc2_fn)(void *)GetProcAddress(k, "VirtualAlloc2");
	}
	return g_alloc2 && g_map3 && g_unmap2 ? 0 : ENOSYS;
}

static DWORD right(int prot, enum kind k)
{
	const bool own = k == FILE_OWN;
	if (prot & OS_EXEC)
		return !(prot & OS_WRITE) ? PAGE_EXECUTE_READ : own ? PAGE_EXECUTE_WRITECOPY : PAGE_EXECUTE_READWRITE;
	return prot & OS_WRITE ? own ? PAGE_WRITECOPY : PAGE_READWRITE : prot & OS_READ ? PAGE_READONLY : PAGE_NOACCESS;
}

/* The most a piece of this kind can ever allow: what it is made with. */
static DWORD most(enum kind k)
{
	return k == FILE_SHARED ? PAGE_EXECUTE_READ : k == FILE_OWN ? PAGE_EXECUTE_WRITECOPY : PAGE_EXECUTE_READWRITE;
}

/* [p->at, p->at + p->size) is one placeholder: the piece gets into it, with all rights its kind can have */
static int make(const struct piece *p)
{
	void *const at = (void *)(uintptr_t)p->at;
	void *m = p->kind == ZEROS ?
		g_alloc2(NULL, at, p->size, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, most(ZEROS), NULL, 0) :
		g_map3(p->section, GetCurrentProcess(), at, p->off, p->size, MEM_REPLACE_PLACEHOLDER, most(p->kind), NULL, 0);
	if (!m)
		return win_error();
	note(p);
	return 0;
}

static int allow(uint64_t at, uint64_t size, DWORD r)
{
	DWORD old;
	return VirtualProtect((void *)(uintptr_t)at, size, r, &old) ? 0 : win_error();
}

/* Makes [at, end), which lies in one placeholder, a placeholder of its own. in: what Windows says of `at`; RegionSize
 * counts from there, AllocationBase is where the placeholder begins */
static int cut(uint64_t at, uint64_t end, const MEMORY_BASIC_INFORMATION *in)
{
	if (at == (uint64_t)(uintptr_t)in->AllocationBase && end - at == in->RegionSize)
		return 0;
	return VirtualFree((void *)(uintptr_t)at, end - at, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ? 0 : win_error();
}

/* What a rest [at, end) of a piece needs to come back: the rights of each page, and of an own piece its contents */
struct rest { uint64_t at, size; uint8_t *bytes; DWORD *rights; };

static void drop_rest(struct rest *r)
{
	if (r->bytes)
		VirtualFree(r->bytes, 0, MEM_RELEASE);
	if (r->rights)
		VirtualFree(r->rights, 0, MEM_RELEASE);
}

static int keep(struct rest *r, const struct piece *p, uint64_t at, uint64_t end)
{
	*r = (struct rest){ .at = at, .size = at < end ? end - at : 0 };
	if (!r->size)
		return 0;
	const uint64_t n = r->size / PG;
	r->rights = VirtualAlloc(NULL, n * sizeof(DWORD), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!r->rights)
		return win_error();
	for (uint64_t a = at; a < end;) {
		MEMORY_BASIC_INFORMATION m;
		if (!VirtualQuery((void *)(uintptr_t)a, &m, sizeof(m)))
			return win_error();
		const uint64_t to = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize;
		for (; a < end && a < to; a += PG)
			r->rights[(a - at) / PG] = m.Protect;
	}
	if (p->kind != ZEROS && p->kind != FILE_OWN)
		return 0;
	r->bytes = VirtualAlloc(NULL, r->size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!r->bytes)
		return win_error();
	const int e = allow(at, r->size, most(p->kind));
	if (!e)
		memcpy(r->bytes, (void *)(uintptr_t)at, r->size);
	return e;
}

static int restore(const struct rest *r, const struct piece *from)
{
	if (!r->size)
		return 0;
	MEMORY_BASIC_INFORMATION m;
	struct piece p = { r->at, r->size, from->off + (r->at - from->at), from->section, from->kind };
	if (!VirtualQuery((void *)(uintptr_t)r->at, &m, sizeof(m)))
		return win_error();
	int e = cut(r->at, r->at + r->size, &m);
	const HANDLE me = GetCurrentProcess();
	if (!e && p.section && p.kind != RAM &&
	    !DuplicateHandle(me, from->section, me, &p.section, 0, FALSE, DUPLICATE_SAME_ACCESS))
		e = win_error();
	if (!e)
		e = make(&p);
	if (e)
		return e;
	uint8_t *const at = (uint8_t *)(uintptr_t)r->at;
	for (uint64_t o = 0; r->bytes && o < r->size; o += PG)
		if (memcmp(at + o, r->bytes + o, PG))          /* a page nobody has written stays the file's */
			memcpy(at + o, r->bytes + o, PG);
	for (uint64_t i = 0, n = r->size / PG, j; i < n && !e; i = j) {
		for (j = i + 1; j < n && r->rights[j] == r->rights[i]; j++)
			;
		DWORD want = r->rights[i];
		if (p.kind == FILE_OWN && want == PAGE_READWRITE)      /* as Windows names a page that was written */
			want = PAGE_WRITECOPY;
		if (p.kind == FILE_OWN && want == PAGE_EXECUTE_READWRITE)
			want = PAGE_EXECUTE_WRITECOPY;
		e = allow(r->at + i * PG, (j - i) * PG, want);
	}
	return e;
}

/* Whatever lies in [at, end) goes, and the range becomes one placeholder. The lock is held. An error: parts of it are
 * empty */
static int clear(uint64_t at, uint64_t end)
{
	unsigned parts = 0;
	for (uint64_t a = at; a < end;) {
		MEMORY_BASIC_INFORMATION m;
		if (!VirtualQuery((void *)(uintptr_t)a, &m, sizeof(m)))
			return win_error();
		struct piece *const r = m.State == MEM_FREE ? NULL : find((uint64_t)(uintptr_t)m.AllocationBase);
		if (!r && m.State != MEM_RESERVE)
			return EINVAL;                         /* not in an area */
		if (r) {
			const struct piece p = *r;
			const uint64_t to = p.at + p.size;
			struct rest left, right;
			int e = keep(&left, &p, p.at, a);
			const int e2 = keep(&right, &p, end, to);
			if (!e)
				e = e2;
			void *const all = (void *)(uintptr_t)p.at;
			if (!e && !(p.kind == ZEROS ? VirtualFree(all, p.size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) :
			            g_unmap2(GetCurrentProcess(), all, MEM_PRESERVE_PLACEHOLDER)))
				e = win_error();
			if (!e) {
				forget(r);
				e = restore(&left, &p);
				const int e3 = restore(&right, &p);
				if (!e)
					e = e3;
				if (p.section && p.kind != RAM)
					CloseHandle(p.section);
			}
			drop_rest(&left);
			drop_rest(&right);
			if (e)
				return e;
			continue;                              /* the same address again: a placeholder now */
		}
		uint64_t to = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize;
		if (to > end)
			to = end;
		const int e = cut(a, to, &m);
		if (e)
			return e;
		parts++;
		a = to;
	}
	if (parts > 1 && !VirtualFree((void *)(uintptr_t)at, end - at, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
		return win_error();
	return 0;
}

static int put(void *at, uint64_t size, int prot, struct piece p)
{
	p.at = (uint64_t)(uintptr_t)at;
	p.size = size;
	if (!size || (p.at | size | p.off) & (PG - 1))
		return EINVAL;
	int e = room(MOST);
	if (!e)
		e = clear(p.at, p.at + size);
	if (!e)
		e = make(&p);
	if (!e && right(prot, p.kind) != most(p.kind))
		e = allow(p.at, size, right(prot, p.kind));
	return e;
}

/* ---------------- os.h ---------------- */
uint64_t os_page_size(void) { return PG; }

int os_area_take(void *at, uint64_t size, uint64_t align, bool exact, void **area)
{
	*area = NULL;
	const int e = calls();
	if (e)
		return e;
	size = (size + PG - 1) & ~(PG - 1);
	const uint64_t unit = 65536;               /* areas begin at its multiples */
	if (align < unit)
		align = unit;
	if (exact || (at && !((uintptr_t)at & (align - 1)))) {
		*area = g_alloc2(NULL, at, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		if (*area || exact)
			return *area ? 0 : win_error();
	}
	/* Above every stack of a thread, which lie below the kernel window (README.md). An area may become a stack too, and a
	 * function of Windows with a large frame touches every page from the end of the thread's own stack down to rsp: none
	 * when rsp is above, but everything in between when it is below. */
	MEM_ADDRESS_REQUIREMENTS r = { .Alignment = align, .LowestStartingAddress = (void *)(uintptr_t)(2ull << 40) };
	MEM_EXTENDED_PARAMETER x = { .Type = MemExtendedParameterAddressRequirements, .Pointer = &r };
	*area = g_alloc2(NULL, NULL, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &x, 1);
	return *area ? 0 : win_error();
}

void os_area_drop(void *area, uint64_t size)
{
	const uint64_t at = (uint64_t)(uintptr_t)area;
	AcquireSRWLockExclusive(&g_lock);
	int e = clear(at, at + ((size + PG - 1) & ~(PG - 1)));
	if (!e && !VirtualFree(area, 0, MEM_RELEASE))
		e = win_error();
	ReleaseSRWLockExclusive(&g_lock);
	if (e) {
		char b[128];
		const int n = snprintf(b, sizeof(b), "xnu-um: an area at %p could not be given back (error %d)\n", area, e);
		os_say(b, (uint64_t)n);
	}
}

#define RAMS 16
static HANDLE g_ram[RAMS];

/* SEC_COMMIT: the whole size counts as promised memory, but a page takes memory only when it is touched. */
int os_ram_make(const char *name, uint64_t size, os_ram_t *ram)
{
	(void)name;
	*ram = -1;
	HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT, (DWORD)(size >> 32),
	                              (DWORD)size, NULL);
	if (!h)
		return win_error();
	for (int i = 0; i < RAMS; i++)
		if (!InterlockedCompareExchangePointer(&g_ram[i], h, NULL)) {
			*ram = i;
			return 0;
		}
	CloseHandle(h);
	return EMFILE;
}
void os_ram_drop(os_ram_t ram)
{
	if (ram >= 0 && ram < RAMS && g_ram[ram])
		CloseHandle(InterlockedExchangePointer(&g_ram[ram], NULL));
}

int os_ram_show(void *at, uint64_t size, int prot, os_ram_t ram, uint64_t off)
{
	if (ram < 0 || ram >= RAMS || !g_ram[ram])
		return EBADF;
	AcquireSRWLockExclusive(&g_lock);
	const int e = put(at, size, prot, (struct piece){ .off = off, .section = g_ram[ram], .kind = RAM });
	ReleaseSRWLockExclusive(&g_lock);
	return e;
}
int os_ram_show_pages(void *at, uint64_t size, int prot, os_ram_t ram, uint64_t off)
{
	int e = 0;
	for (uint64_t o = 0; o < size && !e; o += PG)
		e = os_ram_show((uint8_t *)at + o, PG, prot, ram, off + o);
	return e;
}

/* A view's pages can not be given back (VirtualFree refuses, DiscardVirtualMemory promises no zeros). */
int os_ram_give_back(os_ram_t ram, uint64_t off, uint64_t size) { (void)ram; (void)off; (void)size; return ENOTSUP; }
int os_ram_used(os_ram_t ram, uint64_t *bytes) { (void)ram; *bytes = 0; return ENOTSUP; }

int os_zeros(void *at, uint64_t size, int prot)
{
	AcquireSRWLockExclusive(&g_lock);
	const int e = put(at, size, prot, (struct piece){ .kind = ZEROS });
	ReleaseSRWLockExclusive(&g_lock);
	return e;
}

int os_empty(void *at, uint64_t size)
{
	const uint64_t a = (uint64_t)(uintptr_t)at;
	if ((a | size) & (PG - 1))
		return EINVAL;
	AcquireSRWLockExclusive(&g_lock);
	int e = room(PLACES - 2);
	if (!e)
		e = clear(a, a + size);
	ReleaseSRWLockExclusive(&g_lock);
	return e;
}

int os_protect(void *at, uint64_t size, int prot)
{
	const uint64_t end = (uint64_t)(uintptr_t)at + size;
	int e = 0;
	AcquireSRWLockExclusive(&g_lock);
	for (uint64_t a = (uint64_t)(uintptr_t)at, to; a < end && !e; a = to) {
		MEMORY_BASIC_INFORMATION m;
		const struct piece *p = NULL;
		if (VirtualQuery((void *)(uintptr_t)a, &m, sizeof(m)))
			p = find((uint64_t)(uintptr_t)m.AllocationBase);
		if (!p) {
			e = ENOMEM;                        /* as for an empty piece elsewhere */
			break;
		}
		to = p->at + p->size < end ? p->at + p->size : end;
		e = allow(a, to - a, right(prot, p->kind));
	}
	ReleaseSRWLockExclusive(&g_lock);
	return e;
}

int os_resident(const void *at, uint64_t pages, uint8_t *yes) { (void)at; memset(yes, 1, pages); return 0; }
int os_undumped(void *at, uint64_t size) { (void)at; (void)size; return 0; }
uint64_t os_memory_limit(void) { return 0; }
void os_malloc_trim(void) { }

/* ---------------- files in memory ---------------- */
int os_file_show(void *at, uint64_t size, int prot, os_file_t f, uint64_t off, bool own)
{
	struct piece p = { .off = off, .kind = own ? FILE_OWN : FILE_SHARED };
	if (!own && prot & OS_WRITE)
		return EINVAL;
	p.section = CreateFileMappingW(win_file(f), NULL, most(p.kind), 0, 0, NULL);
	if (!p.section)
		return win_error();
	AcquireSRWLockExclusive(&g_lock);
	const int e = put(at, size, prot, p);
	const struct piece *const now = find((uint64_t)(uintptr_t)at);
	const bool there = now && now->section == p.section;
	ReleaseSRWLockExclusive(&g_lock);
	if (!there)
		CloseHandle(p.section);
	return e;
}

int os_file_view(os_file_t f, uint64_t size, const void **p)
{
	HANDLE s = CreateFileMappingW(win_file(f), NULL, PAGE_READONLY, 0, 0, NULL);
	*p = s ? MapViewOfFile(s, FILE_MAP_READ, 0, 0, size) : NULL;
	const int e = *p ? 0 : win_error();
	if (s)
		CloseHandle(s);                    /* the view keeps it */
	return e;
}
void os_file_view_end(const void *p, uint64_t size) { (void)size; UnmapViewOfFile(p); }
void os_file_view_idle(const void *p, uint64_t size) { (void)p; (void)size; }
