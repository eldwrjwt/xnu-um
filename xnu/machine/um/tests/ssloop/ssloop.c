/*
 * ssloop: repro load for a lock race (um_uthr_lock vs mp_kdp_enter). Run as root in the guest.
 *   ssloop ss SECS        back-to-back stackshots of this process (each one halts every vCPU through mp_kdp_enter)
 *   ssloop thr SECS N     N threads, each creating and joining a trivial pthread in a loop (um_trap_setup inserts,
 *                         um_trap_thread_gone unlinks, which once ran with interrupts enabled)
 *   ssloop fork SECS      fork + child _exit + waitpid in a loop (new task, first thread, exit)
 * Prints "ssloop: MODE n=COUNT errs=E" at the end.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../msgstress/darwin.h"

typedef struct stackshot_config stackshot_config_t;
stackshot_config_t *stackshot_config_create(void);
int stackshot_config_set_pid(stackshot_config_t *, int);
int stackshot_config_set_flags(stackshot_config_t *, uint64_t);
int stackshot_capture_with_config(stackshot_config_t *);
int stackshot_config_dealloc(stackshot_config_t *);
#define STACKSHOT_KCDATA_FORMAT 0x10000ull

static uint64_t t_end, tb_num = 1, tb_den = 1;

static uint64_t
now_ns(void)
{
	return mach_absolute_time() * tb_num / tb_den;
}

static void
say(const char *mode, unsigned long n, unsigned long errs)
{
	char b[128];
	int l = snprintf(b, sizeof(b), "ssloop: %s n=%lu errs=%lu\n", mode, n, errs);
	if (l > 0) {
		(void)write(1, b, (size_t)l);
	}
}

static void *
nop(void *a)
{
	return a;
}

static unsigned long thr_n[64], thr_err[64];

static void *
churn(void *a)
{
	unsigned long i = (unsigned long)a;
	while (now_ns() < t_end) {
		pthread_t t;
		if (pthread_create(&t, NULL, nop, NULL) != 0) {
			thr_err[i]++;
			usleep(1000);
			continue;
		}
		(void)pthread_join(t, NULL);
		thr_n[i]++;
	}
	return NULL;
}

int
main(int argc, char **argv)
{
	struct mach_timebase_info tb;
	unsigned long n = 0, errs = 0;

	if (argc < 3) {
		say("usage", 0, 0);
		return 2;
	}
	if (mach_timebase_info(&tb) == 0 && tb.denom != 0) {
		tb_num = tb.numer;
		tb_den = tb.denom;
	}
	t_end = now_ns() + (uint64_t)strtol(argv[2], NULL, 10) * 1000000000ull;
	if (argv[1][0] == 's') {
		while (now_ns() < t_end) {
			stackshot_config_t *c = stackshot_config_create();
			if (c == NULL) {
				errs++;
				usleep(1000);
				continue;
			}
			(void)stackshot_config_set_pid(c, getpid());
			(void)stackshot_config_set_flags(c, STACKSHOT_KCDATA_FORMAT);
			if (stackshot_capture_with_config(c) != 0) {
				errs++;
			} else {
				n++;
			}
			(void)stackshot_config_dealloc(c);
		}
		say("ss", n, errs);
	} else if (argv[1][0] == 't') {
		long k = argc > 3 ? strtol(argv[3], NULL, 10) : 2;
		pthread_t t[64];
		if (k < 1) {
			k = 1;
		}
		if (k > 64) {
			k = 64;
		}
		for (long i = 0; i < k; i++) {
			if (pthread_create(&t[i], NULL, churn, (void *)i) != 0) {
				errs++;
			}
		}
		for (long i = 0; i < k; i++) {
			(void)pthread_join(t[i], NULL);
			n += thr_n[i];
			errs += thr_err[i];
		}
		say("thr", n, errs);
	} else {
		while (now_ns() < t_end) {
			pid_t p = fork();
			if (p == 0) {
				_exit(0);
			}
			if (p < 0) {
				errs++;
				usleep(1000);
				continue;
			}
			int st = 0;
			(void)waitpid(p, &st, 0);
			n++;
		}
		say("fork", n, errs);
	}
	return 0;
}
