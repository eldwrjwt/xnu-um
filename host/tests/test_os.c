/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What host/os/os.h promises of memory, on the system this is built for. */
#define _GNU_SOURCE
#include "os.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); g_fail = 1; } } while (0)

/* Can one byte there be read, or written? The system's own calls are asked, so no fault has to be caught. */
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

int main(void)
{
	const uint64_t pg = os_page_size(), n = 64 * pg, big = 2ull << 20;
	const int rw = OS_READ | OS_WRITE;
	void *v, *w, *x;
	uint64_t used0 = 0, used = 0;
	uint8_t here[4] = { 0 };
	os_ram_t ram = -1;

	CHECK(pg && !(pg & (pg - 1)));
	CHECK(!os_area_take(NULL, n, 0, false, &v));
	CHECK(!can_read(v) && !can_read((uint8_t *)v + n - 1));
	CHECK(!os_area_take(NULL, n, big, false, &w) && !((uintptr_t)w & (big - 1)));
	CHECK(os_area_take(w, n, 0, true, &x) && !x);               /* taken already */
	CHECK(!os_area_take(w, n, 0, false, &x) && x != w);         /* then elsewhere */
	os_area_drop(x, n);
	os_area_drop(w, n);
	CHECK(!os_area_take(w, n, 0, true, &x) && x == w);          /* and after the drop exactly there */

	uint8_t *a = v, *b = w;
	CHECK(!os_ram_make("test-os", n, &ram) && ram >= 0);
	CHECK(!os_ram_used(ram, &used0) && !used0);
	CHECK(!os_ram_show(a, 8 * pg, rw, ram, 0) && !os_ram_show(b + 4 * pg, 2 * pg, OS_READ, ram, 2 * pg));
	CHECK(!can_read(a + 8 * pg) && !can_read(b + 3 * pg) && !can_read(b + 6 * pg));
	CHECK(a[2 * pg] == 0 && !can_write(b + 4 * pg));
	a[2 * pg] = 1;
	a[3 * pg + 5] = 2;
	CHECK(b[4 * pg] == 1 && b[5 * pg + 5] == 2);
	CHECK(!os_ram_used(ram, &used) && used >= 2 * pg);
	CHECK(!os_resident(a + 2 * pg, 2, here) && (here[0] & 1) && (here[1] & 1));

	/* rights of a part; what the pages hold stays */
	CHECK(!os_protect(a + 2 * pg, pg, 0) && !can_read(a + 2 * pg) && can_write(a + 3 * pg + 9));
	CHECK(!os_protect(a + 2 * pg, pg, OS_READ) && a[2 * pg] == 1 && !can_write(a + 2 * pg));
	CHECK(!os_protect(a + 2 * pg, pg, rw) && can_write(a + 2 * pg + 1));

	/* a piece out of the middle of a shown range, other RAM in its place, and empty again */
	CHECK(!os_empty(a + 3 * pg, pg) && !can_read(a + 3 * pg) && a[2 * pg] == 1 && b[5 * pg + 5] == 2);
	CHECK(!os_ram_show(a + 3 * pg, pg, rw, ram, 20 * pg) && a[3 * pg + 5] == 0);
	CHECK(!os_ram_show(a + 3 * pg, pg, rw, ram, 3 * pg) && a[3 * pg + 5] == 2);
	CHECK(!os_zeros(b + 5 * pg, pg, rw) && b[5 * pg + 5] == 0);
	b[5 * pg + 5] = 7;
	CHECK(a[3 * pg + 5] == 2 && b[4 * pg] == 1);

	/* given back: zero at every address */
	CHECK(!os_undumped(a, 8 * pg));
	CHECK(!os_ram_give_back(ram, 2 * pg, 2 * pg) && a[2 * pg] == 0 && b[4 * pg] == 0 && a[3 * pg + 5] == 0);
	a[2 * pg] = 9;
	CHECK(b[4 * pg] == 9);

	CHECK(!os_empty(a, n) && !os_empty(b, n) && !can_read(a) && !can_read(b + 4 * pg));
	os_area_drop(a, n);
	os_area_drop(b, n);
	os_ram_drop(ram);
	printf("test-os: %s\n", g_fail ? "FAIL" : "PASS");
	return g_fail;
}
