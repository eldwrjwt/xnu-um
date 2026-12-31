/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Our own library for d1. */
#include "sv.h"
static int base = 40;
int *const where = &base;	/* a pointer the linker must correct */
int own_add(int n)
{
	out("hello from our own library\n");
	return *where + n;
}
