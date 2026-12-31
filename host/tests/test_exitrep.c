/*
 * P-EX1 exit reports (runtime/exitrep.c): registered functions run once each, in order, however often (and from
 * however many threads) um_exit_reports_run is called; a full table refuses more.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "../runtime/runtime_int.h"
#include <pthread.h>
#include <stdio.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static int g_order[16], g_n;
static void rep_a(void) { g_order[__atomic_fetch_add(&g_n, 1, __ATOMIC_SEQ_CST)] = 1; }
static void rep_b(void) { g_order[__atomic_fetch_add(&g_n, 1, __ATOMIC_SEQ_CST)] = 2; }
static void rep_x(void) { __atomic_fetch_add(&g_n, 100, __ATOMIC_SEQ_CST); }

static void *runner(void *arg)
{
	(void)arg;
	um_exit_reports_run();
	return NULL;
}

int main(void)
{
	CHECK(um_exit_report_register(NULL) == -1, "NULL refused");
	CHECK(um_exit_report_register(rep_a) == 0 && um_exit_report_register(rep_b) == 0, "two registered");
	int full = 0;
	for (int i = 0; i < 6; i++)
		full |= um_exit_report_register(rep_x);
	CHECK(full == 0, "8 fit");
	CHECK(um_exit_report_register(rep_x) == -1, "the 9th is refused");
	pthread_t t[4];
	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, runner, NULL);
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	um_exit_reports_run();
	CHECK(g_n == 2 + 600, "each ran once (%d)", g_n);
	CHECK(g_order[0] == 1 && g_order[1] == 2, "in registration order (%d %d)", g_order[0], g_order[1]);
	printf("test-exitrep: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
