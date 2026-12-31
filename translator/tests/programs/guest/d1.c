/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Dynamic program with our own library, for Apple's arm64 dyld. Both name libSystem, which only the shared cache has. */
#include "sv.h"
int own_add(int);
int main(void)
{
	int ok = own_add(2) == 42;
	out(ok ? "D1 PASS\n" : "D1 FAIL\n");
	return !ok;
}
