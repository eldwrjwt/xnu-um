/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * For tests/test_os.c on Linux. */
#include <fcntl.h>
#include <unistd.h>

/* Can one byte there be read, or written? System calls are asked, so no fault has to be caught. */
static bool can_read(const void *p)
{
	int f[2];
	if (pipe(f))
		return false;
	const bool yes = write(f[1], p, 1) == 1;
	close(f[0]);
	close(f[1]);
	return yes;
}
static bool can_write(void *p)
{
	const int f = open("/dev/zero", O_RDONLY | O_CLOEXEC);
	const bool yes = f >= 0 && read(f, p, 1) == 1;
	if (f >= 0)
		close(f);
	return yes;
}
