/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * os.h on Windows: errors, files, the console, parking and time. */
#include "win.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

int win_error(void)
{
	switch (GetLastError()) {
	case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_NAME: return ENOENT;
	case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
	case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: return EACCES;
	case ERROR_INVALID_HANDLE: return EBADF;
	case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: case ERROR_COMMITMENT_LIMIT: return ENOMEM;
	case ERROR_INVALID_ADDRESS: return EEXIST;             /* of a request for an address: somebody has it */
	case ERROR_INVALID_PARAMETER: case ERROR_MAPPED_ALIGNMENT: return EINVAL;
	case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: return EPIPE;
	case ERROR_DIRECTORY: return ENOTDIR;
	default: return EIO;
	}
}

/* ---------------- plain files ---------------- */
#define FILES 64
static HANDLE g_file[FILES];

HANDLE win_file(os_file_t f) { return f >= 0 && f < FILES ? g_file[f] : NULL; }

/* names are UTF-8 in the host program */
static bool wide(const char *path, wchar_t *w, int n)
{
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w, n) > 0;
}

int os_file_open(const char *path, os_file_t *f)
{
	wchar_t w[4096];
	*f = -1;
	if (!wide(path, w, 4096))
		return ENOENT;
	HANDLE h = CreateFileW(w, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return win_error();
	for (int i = 0; i < FILES; i++)
		if (!InterlockedCompareExchangePointer(&g_file[i], h, NULL)) {
			*f = i;
			return 0;
		}
	CloseHandle(h);
	return EMFILE;
}
void os_file_close(os_file_t f)
{
	if (win_file(f))
		CloseHandle(InterlockedExchangePointer(&g_file[f], NULL));
}
int os_file_size(os_file_t f, uint64_t *size)
{
	LARGE_INTEGER n;
	*size = 0;
	if (!GetFileSizeEx(win_file(f), &n))
		return win_error();
	*size = (uint64_t)n.QuadPart;
	return 0;
}

enum os_kind os_kind_of(const char *path)
{
	wchar_t w[4096];
	const DWORD a = wide(path, w, 4096) ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
	if (a == INVALID_FILE_ATTRIBUTES)
		return OS_NOT_THERE;
	return a & FILE_ATTRIBUTE_DIRECTORY ? OS_FOLDER : a & FILE_ATTRIBUTE_DEVICE ? OS_OTHER : OS_FILE;
}

int os_folder_each(const char *path, void (*fn)(void *arg, const char *name), void *arg)
{
	wchar_t w[4096 + 2];
	char name[4 * MAX_PATH];
	WIN32_FIND_DATAW d;
	if (!wide(path, w, 4096))
		return ENOENT;
	wcscat(w, L"\\*");
	HANDLE h = FindFirstFileW(w, &d);
	if (h == INVALID_HANDLE_VALUE)
		return win_error();
	do {
		if (WideCharToMultiByte(CP_UTF8, 0, d.cFileName, -1, name, sizeof(name), NULL, NULL) > 0)
			fn(arg, name);
	} while (FindNextFileW(h, &d));
	FindClose(h);
	return 0;
}

/* ---------------- console ---------------- */
void os_say(const void *b, uint64_t n)
{
	DWORD w;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), b, (DWORD)n, &w, NULL);
}
int64_t os_console_write(const void *b, uint64_t n)
{
	DWORD w = 0;
	if (WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, n > 1u << 20 ? 1u << 20 : (DWORD)n, &w, NULL))
		return w;
	return -win_error();
}
bool os_console_ready(void)
{
	HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
	DWORD n = 0;
	INPUT_RECORD r;
	if (GetFileType(h) == FILE_TYPE_PIPE)
		return PeekNamedPipe(h, NULL, 0, NULL, &n, NULL) && n;
	if (!GetConsoleMode(h, &n))
		return true;                       /* a file never makes a reader wait */
	/* only a pressed key gives a byte: everything before one is thrown away */
	while (PeekConsoleInputW(h, &r, 1, &n) && n) {
		if (r.EventType == KEY_EVENT && r.Event.KeyEvent.bKeyDown && r.Event.KeyEvent.uChar.UnicodeChar)
			return true;
		ReadConsoleInputW(h, &r, 1, &n);
	}
	return false;
}
int64_t os_console_read(void *b, uint64_t n)
{
	DWORD r = 0;
	if (ReadFile(GetStdHandle(STD_INPUT_HANDLE), b, n > 1u << 20 ? 1u << 20 : (DWORD)n, &r, NULL))
		return r;
	return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -win_error();
}
bool os_console_size(uint32_t *columns, uint32_t *rows)
{
	CONSOLE_SCREEN_BUFFER_INFO i;
	if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &i))
		return false;
	*columns = (uint32_t)(i.srWindow.Right - i.srWindow.Left + 1);
	*rows = (uint32_t)(i.srWindow.Bottom - i.srWindow.Top + 1);
	return true;
}

/* ---------------- time ---------------- */
uint64_t os_now_ns(void)
{
	LARGE_INTEGER f, t;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t);
	const uint64_t hz = (uint64_t)f.QuadPart, n = (uint64_t)t.QuadPart;
	return n / hz * 1000000000ull + n % hz * 1000000000ull / hz;
}
static uint64_t ticks(FILETIME t) { return (uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime; }   /* of 100 ns */
uint64_t os_wall_ns(void)
{
	FILETIME t;
	GetSystemTimePreciseAsFileTime(&t);
	return (ticks(t) - 116444736000000000ull) * 100;       /* it counts from 1601 */
}
uint64_t os_thread_cpu_ns(void)
{
	FILETIME made, ended, kernel, user;
	return GetThreadTimes(GetCurrentThread(), &made, &ended, &kernel, &user) ? (ticks(kernel) + ticks(user)) * 100 : 0;
}
void os_park_exact(uint64_t ns) { (void)ns; }          /* WaitOnAddress counts in ms */
void os_yield(void) { SwitchToThread(); }
static DWORD ms_until(uint64_t until, uint64_t now)
{
	const uint64_t ms = (until - now + 999999) / 1000000;
	return ms < 1000000 ? (DWORD)ms : 1000000;
}
void os_sleep_ns(uint64_t ns)
{
	const uint64_t until = os_now_ns() + ns;
	for (uint64_t now; (now = os_now_ns()) < until;)
		Sleep(ms_until(until, now));
}

/* ---------------- parking ---------------- */
enum os_parked os_park(volatile uint32_t *word, uint32_t value, uint64_t until)
{
	DWORD ms = INFINITE;
	if (until != UINT64_MAX) {
		const uint64_t now = os_now_ns();
		if (until <= now)
			return OS_LATE;
		ms = ms_until(until, now);
	}
	if (*word != value)
		return OS_DIFFERED;
	if (WaitOnAddress(word, &value, sizeof(value), ms))
		return OS_WOKEN;
	return until != UINT64_MAX && os_now_ns() >= until ? OS_LATE : OS_WOKEN;
}
int os_wake(volatile uint32_t *word, uint32_t n)
{
	if (n == OS_ALL)
		WakeByAddressAll((void *)(uintptr_t)word);
	else
		for (; n; n--)
			WakeByAddressSingle((void *)(uintptr_t)word);
	return 1;
}
