/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "os.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void os_puts(const char *s)
{
	if (write(1, s, strlen(s)) < 0)
		_exit(3);
}

struct arg { void (*fn)(int); int id; };
static void *tramp(void *p)
{
	struct arg *a = p;
	a->fn(a->id);
	return NULL;
}

void os_threads(int n, void (*fn)(int))
{
	pthread_t t[MAX_THREADS];
	struct arg a[MAX_THREADS];
	for (int i = 0; i < n; i++) {
		a[i] = (struct arg){ fn, i };
		if (pthread_create(&t[i], NULL, tramp, &a[i]))
			abort();
	}
	for (int i = 0; i < n; i++)
		pthread_join(t[i], NULL);
}

int main(int argc, char **argv)
{
	if (argc > 1)
		edge_only = argv[1];
	return selfcheck();
}
