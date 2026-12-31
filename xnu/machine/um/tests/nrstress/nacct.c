/*
 * nacct [N]: per-task charging of native anonymous pages (P-NACCT), read with task_info(TASK_VM_INFO).
 * N regions of 512 KiB (untagged below 1 MiB: native under um_native_anon=1; default 48 = 24 MiB):
 *   touch    every page of the N regions, sleep 3 s: phys_footprint and internal grow by N * 512 KiB
 *            (the line "lag" is the same read right after the touch, before a sample: it shows the one-pass error)
 *   untouched N more regions mapped, never touched, sleep 3 s: no change
 *   fork     a child writes one word in every page of the first N/2 regions and exits, then the parent reads every
 *            page of them, sleep 3 s: the parent's charge is unchanged (no double charge; demoted pages move
 *            from the native charge to the stock one)
 *   munmap   everything, sleep 3 s: back to the start
 * Prints "nacct: ok|FAIL <step> ..." per step and "nacct: PASS" or "nacct: FAIL n".
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long uint64_t;
typedef long int64_t;
typedef int pid_t;
typedef long off_t;
#define NULL ((void *)0)
#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define MAP_PRIVATE 0x0002
#define MAP_ANON    0x1000
#define MAP_FAILED  ((void *)-1)
#define TASK_VM_INFO 22

ssize_t write(int, const void *, size_t);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
pid_t fork(void);
pid_t waitpid(pid_t, int *, int);
void _exit(int) __attribute__((noreturn));
long strtol(const char *, char **, int);
int snprintf(char *, size_t, const char *, ...);
unsigned int sleep(unsigned int);
extern unsigned int mach_task_self_;
int task_info(unsigned int, int, int *, unsigned int *);

struct vm_info {
	uint64_t virtual_size;
	int region_count, page_size;
	uint64_t resident_size, resident_size_peak, device, device_peak, internal, internal_peak, external, external_peak,
	    reusable, reusable_peak, purgeable_volatile_pmap, purgeable_volatile_resident, purgeable_volatile_virtual,
	    compressed, compressed_peak, compressed_lifetime, phys_footprint;
};
_Static_assert(sizeof(struct vm_info) == 152, "task_vm_info REV1 prefix");

#define RSZ     (512ul << 10)
#define MAXN    120
static volatile char *reg[2 * MAXN];
static int fails;

static void
say(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	(void)write(1, s, n);
}

static void
get(struct vm_info *v)
{
	unsigned int cnt = sizeof(*v) / sizeof(int);
	if (task_info(mach_task_self_, TASK_VM_INFO, (int *)v, &cnt) != 0) {
		say("nacct: FAIL task_info\n");
		_exit(2);
	}
}

/* d within 10% (and 512 KiB) of want, all KiB */
static int
near(int64_t d, int64_t want)
{
	int64_t tol = (want < 0 ? -want : want) / 10 + 512;
	return d >= want - tol && d <= want + tol;
}

static void
step(const char *name, const struct vm_info *a, const struct vm_info *b, int64_t want, int check)
{
	char buf[256];
	int64_t fp = ((int64_t)b->phys_footprint - (int64_t)a->phys_footprint) / 1024;
	int64_t in = ((int64_t)b->internal - (int64_t)a->internal) / 1024;
	int64_t rs = ((int64_t)b->resident_size - (int64_t)a->resident_size) / 1024;
	int ok = !check || (near(fp, want) && near(in, want));
	fails += !ok;
	snprintf(buf, sizeof(buf), "nacct: %s %s footprint %+ld KiB internal %+ld resident %+ld (want %+ld%s)\n",
	    ok ? "ok" : "FAIL", name, fp, in, rs, want, check ? "" : ", not checked");
	say(buf);
}

int
main(int argc, char **argv)
{
	long n = argc > 1 ? strtol(argv[1], NULL, 10) : 48;
	struct vm_info v0, vl, v1, v2, v3, v4;
	char buf[160];

	if (n < 2 || n > MAXN) {
		n = 48;
	}
	int64_t k = n * (int64_t)(RSZ >> 10);
	get(&v0);
	snprintf(buf, sizeof(buf), "nacct: start footprint %lu KiB internal %lu KiB, %ld x 512 KiB\n",
	    v0.phys_footprint / 1024, v0.internal / 1024, n);
	say(buf);
	for (long i = 0; i < 2 * n; i++) {
		reg[i] = mmap(NULL, RSZ, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if ((void *)reg[i] == MAP_FAILED) {
			say("nacct: FAIL mmap\n");
			return 1;
		}
		if (i == n - 1) {
			for (long j = 0; j < n; j++) {
				for (size_t o = 0; o < RSZ; o += 4096) {
					reg[j][o] = 1;
				}
			}
			get(&vl);
			step("lag", &v0, &vl, k, 0);
			sleep(3);
			get(&v1);
			step("touch", &v0, &v1, k, 1);
		}
	}
	sleep(3);
	get(&v2);
	step("untouched", &v1, &v2, 0, 1);
	pid_t c = fork();
	if (c == 0) {
		for (long j = 0; j < n / 2; j++) {
			for (size_t o = 0; o < RSZ; o += 4096) {
				reg[j][o + 8] = 2;
			}
		}
		_exit(0);
	}
	int st = 0;
	if (c < 0 || waitpid(c, &st, 0) != c || st != 0) {
		say("nacct: FAIL fork\n");
		fails++;
	}
	volatile uint64_t s = 0;
	for (long j = 0; j < n / 2; j++) {
		for (size_t o = 0; o < RSZ; o += 4096) {
			s += (uint64_t)reg[j][o];
		}
	}
	sleep(3);
	get(&v3);
	step("fork", &v2, &v3, 0, 1);
	for (long i = 0; i < 2 * n; i++) {
		(void)munmap((void *)reg[i], RSZ);
	}
	sleep(3);
	get(&v4);
	step("munmap", &v0, &v4, 0, 1);
	snprintf(buf, sizeof(buf), "nacct: %s %d\n", fails ? "FAIL" : "PASS", fails);
	say(buf);
	return fails ? 1 : 0;
}
