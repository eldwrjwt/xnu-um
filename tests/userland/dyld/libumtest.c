/*
 * xnu-um tests/userland: the one dylib (/usr/lib/libumtest.dylib) of the dynamic test executable.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
int umtest_value = 1234;
const char *umtest_name = "libumtest";       /* rebase inside the dylib */
int umtest_add(int a, int b) { return a + b + umtest_value; }
