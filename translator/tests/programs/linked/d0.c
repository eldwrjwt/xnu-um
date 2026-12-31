/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Smallest program that names a dynamic linker: calls nothing from a library. Run with a64run -d fd d0. */
#include "sv.h"
static int data = 40;
int main(int argc, char **argv)
{
	(void)argv;
	out("hello from main\n");
	data += 2;
	return argc > 0 ? data : 1;
}
