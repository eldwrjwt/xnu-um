/*
 * write tracking of a guest-physical window (um_phys_track / um_phys_dirty_pages), and the stub's userfaultfd:
 *   - before any task maps the window: -ENOENT; a second um_phys_track: -EBUSY
 *   - the first call after a task maps the window reports all of it (the arm); then nothing until the task writes
 *   - task stores to two pages: exactly those two pages, then nothing again
 *   - unmapping and mapping back part of the window: those pages are reported again (the run is armed again)
 *   - the stub holds no userfaultfd of its own afterwards (the host keeps the only copy)
 *   - a task's own userfaultfd(2), with the very flags the mm filter allows, directly and by jumping to the stub's
 *     mm syscall instruction: never executed (a SYSCALL event, or an exception), and still no userfaultfd in the stub
 *
 *   track_test [mailbox|ptrace]        (XNU_UM_SKAS_RUN=ring|ptrace for the run mode)
 * Exit 0 = pass, 1 = failure, 77 = the rest skipped (this Linux does not have what tracking needs: wp_async.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "um_skas.h"
#include "wp_async.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define WIN_PA    (PHYS_BASE + (16ull << 20))
#define WIN_PG    32
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define GW_VA     0x180000000ull
#define STACK_TOP 0x700000100000ull

static struct um_hostops ops;
static int failures;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static uint32_t cpu_self(void) { return 0; }

static uint8_t seen[WIN_PG];
static int bad_runs;
static void collect(void *arg, uint64_t pa, uint64_t len)
{
	(void)arg;
	if (pa < WIN_PA || pa + len > WIN_PA + WIN_PG * PG || (pa | len) & (PG - 1)) {
		bad_runs++;
		return;
	}
	for (uint64_t p = (pa - WIN_PA) / PG; p < (pa + len - WIN_PA) / PG; p++)
		seen[p] = 1;
}

/* dirty pages since the last call as a string of '1'/'.' (rc in *rc) */
static const char *dirty(int *rc)
{
	static char s[WIN_PG + 1];
	memset(seen, 0, sizeof(seen));
	*rc = um_phys_dirty_pages(WIN_PA, WIN_PG * PG, collect, NULL);
	for (int i = 0; i < WIN_PG; i++)
		s[i] = seen[i] ? '1' : '.';
	s[WIN_PG] = 0;
	return s;
}

static int count_set(void)
{
	int n = 0;
	for (int i = 0; i < WIN_PG; i++)
		n += seen[i];
	return n;
}

/* userfaultfds in the stub's fd table */
static int stub_uffds(pid_t pid)
{
	char p[64], l[384], t[64];
	snprintf(p, sizeof(p), "/proc/%d/fd", (int)pid);
	DIR *d = opendir(p);
	if (!d)
		return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(l, sizeof(l), "%s/%s", p, e->d_name);
		ssize_t k = readlink(l, t, sizeof(t) - 1);
		if (k > 0) {
			t[k] = 0;
			n += strstr(t, "userfaultfd") != NULL;
		}
	}
	closedir(d);
	return n;
}

static int64_t run(um_uthread_t t, uint64_t rip, uint64_t rdi, uint64_t rsi, uint64_t rbx, struct um_uevent *ev)
{
	struct um_uregs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = rip; regs.rsp = STACK_TOP - 64; regs.rflags = 0x202;
	regs.rdi = rdi; regs.rsi = rsi; regs.rbx = rbx; regs.rax = 0x5a5a5a5a5a5a5a5aull;
	memset(ev, 0, sizeof(*ev));
	return ops.uthread_run(t, &regs, ev);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int ptr = argc > 1 && !strcmp(argv[1], "ptrace");
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self,
	                              .mm_mode = ptr ? UM_SKAS_MM_PTRACE : UM_SKAS_MM_MAILBOX };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	uint8_t *physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install (%s mm ops)", ptr ? "ptrace" : "mailbox");
	struct um_skas_info si;
	um_skas_get_info(&si);
	printf("run mode %s\n", si.run_mode == UM_SKAS_RUN_RING ? "ring" : "ptrace");

	CHECK(um_phys_track(WIN_PA, WIN_PG * PG) == 0, "um_phys_track of a %d-page window", WIN_PG);
	CHECK(um_phys_track(WIN_PA, PG) == -EBUSY, "a second um_phys_track: -EBUSY");
	int rc;
	dirty(&rc);
	CHECK(rc == -ENOENT && !count_set(), "no task maps the window: -ENOENT (rc %d)", rc);

	/* mov %rax,(%rdi); mov %rax,(%rsi); syscall  |  @0x40: mov $323,%eax; mov $UFFD_STUB flags,%edi; syscall
	   @0x80: mov $323,%eax; mov $flags,%edi; jmp *%rbx */
	static const uint8_t st[] = { 0x48, 0x89, 0x07, 0x48, 0x89, 0x06, 0x0f, 0x05 };
	static const uint8_t uf[] = { 0xb8, 0x43, 0x01, 0x00, 0x00, 0xbf, 0x01, 0x08, 0x08, 0x00, 0x0f, 0x05 };
	static const uint8_t uj[] = { 0xb8, 0x43, 0x01, 0x00, 0x00, 0xbf, 0x01, 0x08, 0x08, 0x00, 0xff, 0xe3 };
	memcpy(physmap, st, sizeof(st));
	memcpy(physmap + 0x40, uf, sizeof(uf));
	memcpy(physmap + 0x80, uj, sizeof(uj));
	um_as_t as;
	um_uthread_t t;
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, STACK_TOP - 4 * PG, PHYS_BASE + PG, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, GW_VA, WIN_PA, WIN_PG * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.uthread_create(as, &t);
	pid_t spid = um_skas_as_pid(as);
	CHECK(r == 0, "task with the whole window mapped read/write");
	struct um_uevent ev;
	run(t, TEXT_VA, GW_VA + 1 * PG, GW_VA + 2 * PG, 0, &ev);   /* written before the arm: part of the full report */

	const char *s = dirty(&rc);
	if (!have_wp_async()) {
		CHECK(rc == -EOPNOTSUPP && stub_uffds(spid) == 0, "without it: not exact (rc %d), the stub holds no userfaultfd", rc);
		return failures ? 1 : 77;
	}
	CHECK(rc == 0 && count_set() == WIN_PG && !bad_runs, "first call after the map: the whole window (rc %d) %s", rc, s);
	s = dirty(&rc);
	CHECK(rc == 0 && count_set() == 0, "no writes: nothing (rc %d) %s", rc, s);
	int64_t rr = run(t, TEXT_VA, GW_VA + 3 * PG + 8, GW_VA + 17 * PG + 4000, 0, &ev);
	s = dirty(&rc);
	CHECK(rr == 0 && ev.kind == UM_UEV_SYSCALL && rc == 0 && count_set() == 2 && seen[3] && seen[17] && !bad_runs,
	      "task stores to pages 3 and 17: exactly those (rc %d) %s", rc, s);
	s = dirty(&rc);
	CHECK(rc == 0 && count_set() == 0, "then nothing again (rc %d) %s", rc, s);

	r = ops.as_unmap(as, GW_VA + 8 * PG, 2 * PG);
	r |= ops.as_map(as, GW_VA + 8 * PG, WIN_PA + 8 * PG, 2 * PG, UM_PROT_READ | UM_PROT_WRITE);
	s = dirty(&rc);
	CHECK(r == 0 && rc == 0 && seen[8] && seen[9], "pages 8-9 unmapped and mapped back: reported again (rc %d) %s", rc, s);
	s = dirty(&rc);
	CHECK(rc == 0 && count_set() == 0, "and armed again: nothing (rc %d) %s", rc, s);
	run(t, TEXT_VA, GW_VA + 9 * PG, GW_VA + 30 * PG, 0, &ev);
	s = dirty(&rc);
	CHECK(rc == 0 && count_set() == 2 && seen[9] && seen[30], "stores to pages 9 and 30 after the re-arm (rc %d) %s", rc, s);

	uint64_t tk[8];
	um_phys_track_stats(tk);
	printf("stats: calls %llu scans %llu pages %llu arms %llu rearms %llu errors %llu overflows %llu\n",
	       (unsigned long long)tk[0], (unsigned long long)tk[1], (unsigned long long)tk[3], (unsigned long long)tk[4],
	       (unsigned long long)tk[5], (unsigned long long)tk[6], (unsigned long long)tk[7]);
	CHECK(tk[6] == 0, "no scan errors");
	CHECK(stub_uffds(spid) == 0, "the stub holds no userfaultfd (the host keeps the only copy)");

	rr = run(t, TEXT_VA + 0x40, 0, 0, 0, &ev);
	CHECK(rr == 0 && ev.kind == UM_UEV_SYSCALL && stub_uffds(spid) == 0,
	      "task's own userfaultfd(UFFD_USER_MODE_ONLY|O_CLOEXEC|O_NONBLOCK): a syscall event, not executed (kind %u)", ev.kind);
	rr = run(t, TEXT_VA + 0x80, 0, 0, si.gadget_mm_syscall, &ev);
	CHECK(rr == 0 && ev.kind != UM_UEV_DEAD && stub_uffds(spid) == 0,
	      "task jumps to the mm syscall instruction with userfaultfd: not executed (kind %u)", ev.kind);
	s = dirty(&rc);
	CHECK(rc == 0 && count_set() == 0, "tracking unaffected (rc %d) %s", rc, s);

	ops.uthread_destroy(t);
	ops.as_destroy(as);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
