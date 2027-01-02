/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * For tests/test_os.c on Windows. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <unistd.h>

/* Can one byte there be read, or written? System calls are asked, so no fault has to be caught. */
static bool can_read(const void *p)
{
	char b;
	SIZE_T n;
	return ReadProcessMemory(GetCurrentProcess(), p, &b, 1, &n) && n == 1;
}
/* not WriteProcessMemory: it may write where the page's right says no */
static bool can_write(void *p)
{
	HANDLE r, w;
	DWORD n = 0;
	if (!CreatePipe(&r, &w, NULL, 0))
		return false;
	const bool yes = WriteFile(w, "", 1, &n, NULL) && ReadFile(r, p, 1, &n, NULL) && n == 1;
	CloseHandle(r);
	CloseHandle(w);
	return yes;
}
static inline int pipe(int f[2]) { return _pipe(f, 4096, _O_BINARY); }
