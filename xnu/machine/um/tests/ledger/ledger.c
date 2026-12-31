/*
 * ledgertest [MB]: the per-task footprint ledgers the um pmap keeps (P-PERF20 2c). task_info(TASK_VM_INFO) before and
 * after: touching MB of fresh anonymous memory (phys_footprint and internal grow by MB), madvise MADV_FREE_REUSABLE
 * (footprint back down, reusable up), MADV_FREE_REUSE (footprint up again), munmap (back to the start), and a forked
 * child that touches MB and exits (the parent unchanged). Each step prints "ledgertest: ok|FAIL <step> ..." with the
 * deltas in KiB; the last line is "ledgertest: PASS" or "ledgertest: FAIL n".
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
#define MADV_FREE_REUSABLE 7
#define MADV_FREE_REUSE    8
#define TASK_VM_INFO 22

ssize_t write(int, const void *, size_t);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int madvise(void *, size_t, int);
pid_t fork(void);
pid_t waitpid(pid_t, int *, int);
void _exit(int) __attribute__((noreturn));
long strtol(const char *, char **, int);
int snprintf(char *, size_t, const char *, ...);
extern unsigned int mach_task_self_;
int task_info(unsigned int, int, int *, unsigned int *);

/* struct task_vm_info (osfmk/mach/task_info.h), the fields up to phys_footprint (REV1) */
struct vm_info {
	uint64_t virtual_size;
	int region_count, page_size;
	uint64_t resident_size, resident_size_peak, device, device_peak, internal, internal_peak, external, external_peak,
	    reusable, reusable_peak, purgeable_volatile_pmap, purgeable_volatile_resident, purgeable_volatile_virtual,
	    compressed, compressed_peak, compressed_lifetime, phys_footprint;
};
_Static_assert(sizeof(struct vm_info) == 152, "task_vm_info REV1 prefix");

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
		say("ledgertest: FAIL task_info\n");
		_exit(2);
	}
}

/* d in KiB within 10% (and 256 KiB) of want */
static int
near(int64_t d, int64_t want)
{
	int64_t tol = (want < 0 ? -want : want) / 10 + 256;
	return d >= want - tol && d <= want + tol;
}

static void
step(const char *name, const struct vm_info *a, const struct vm_info *b, int64_t want_fp, int64_t want_int,
    int64_t want_reu)
{
	char buf[256];
	int64_t fp = ((int64_t)b->phys_footprint - (int64_t)a->phys_footprint) / 1024;
	int64_t in = ((int64_t)b->internal - (int64_t)a->internal) / 1024;
	int64_t re = ((int64_t)b->reusable - (int64_t)a->reusable) / 1024;
	int ok = near(fp, want_fp) && near(in, want_int) && near(re, want_reu);
	fails += !ok;
	snprintf(buf, sizeof(buf), "ledgertest: %s %s footprint %+ld KiB (want %+ld) internal %+ld (want %+ld) reusable %+ld "
	    "(want %+ld) compressed %ld KiB\n", ok ? "ok" : "FAIL", name, fp, want_fp, in, want_int, re, want_reu,
	    (long)(b->compressed / 1024));
	say(buf);
}

static void
touch(volatile char *p, size_t sz)
{
	for (size_t o = 0; o < sz; o += 4096) {
		p[o] = 1;
	}
}

int
main(int argc, char **argv)
{
	long mb = argc > 1 ? strtol(argv[1], NULL, 10) : 64;
	size_t sz = (size_t)mb << 20;
	int64_t k = mb * 1024;
	struct vm_info v0, v1, v2, v3, v4, v5;
	char buf[128];

	get(&v0);
	snprintf(buf, sizeof(buf), "ledgertest: start footprint %lu KiB internal %lu KiB, %ld MiB\n",
	    v0.phys_footprint / 1024, v0.internal / 1024, mb);
	say(buf);
	volatile char *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if ((void *)p == MAP_FAILED) {
		say("ledgertest: FAIL mmap\n");
		return 1;
	}
	touch(p, sz);
	get(&v1);
	step("touch", &v0, &v1, k, k, 0);
	(void)madvise((void *)p, sz, MADV_FREE_REUSABLE);
	get(&v2);
	step("reusable", &v1, &v2, -k, -k, k);
	(void)madvise((void *)p, sz, MADV_FREE_REUSE);
	touch(p, sz);
	get(&v3);
	step("reuse", &v2, &v3, k, k, -k);
	(void)munmap((void *)p, sz);
	get(&v4);
	step("munmap", &v0, &v4, 0, 0, 0);
	pid_t c = fork();
	if (c == 0) {
		volatile char *q = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if ((void *)q != MAP_FAILED) {
			touch(q, sz);
		}
		_exit(0);
	}
	int st = 0;
	(void)waitpid(c, &st, 0);
	get(&v5);
	step("fork-child", &v4, &v5, 0, 0, 0);
	snprintf(buf, sizeof(buf), fails ? "ledgertest: FAIL %d\n" : "ledgertest: PASS\n", fails);
	say(buf);
	return fails != 0;
}
