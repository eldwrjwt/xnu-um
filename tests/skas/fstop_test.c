/*
 * Forged-stop tests (26 Dec): can a task make the host believe its only uthread stopped, keep running user code, and
 * so reach a page the kernel already gave away or made read-only? (fstop_blob_x86_64.S)
 *
 *   stop    [rounds]  the thread fakes a stop and reads the victim; the host unmaps it and writes a marker into the
 *                     physical page (its next owner's data): the marker must never reach the task
 *   kind    [rounds]  the same with a trampoline-style post (RS_KIND = 1) on top, where the tree has RS_KIND
 *   fork    [rounds]  fork's copy-on-write: a child AS maps the same page read-only, the host write-protects the
 *                     parent's mapping (the kernel's fork downgrade), then asks the still-running parent to write a
 *                     marker: the child's copy (the shared physical page) must never change
 *   destroy [rounds]  exit with live mappings: the task fakes a stop, the host destroys its uthread and AS without
 *                     unmapping, then writes a marker into the page (reused): the marker must never reach the task
 * Each round reports "fake stop accepted" when uthread_run returned an event although the thread kept running.
 * Usage: fstop_test MODE [rounds]   (ring mode, mailbox mm; libumskas-test.a for the slot address hook only)
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"
#include "../../host/skas/x86_64/stub_layout.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (64ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x110000000ull
#define STACK_VA  0x120000000ull
#define VIC_VA    0x130000000ull
#define TEXT_PA   (PHYS_BASE)
#define DATA_PA   (PHYS_BASE + 0x100000)
#define STACK_PA  (DATA_PA + PG)
#define VIC_PA    (DATA_PA + 12 * PG)
#define CDATA_PA  (DATA_PA + 13 * PG)    /* the fork child's own data page */

static struct um_hostops ops;
static uint8_t *physmap;
static int failures;
static uint32_t cpu_self(void) { return 0; }
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static volatile uint64_t *G2H(uint64_t pa) { return (volatile uint64_t *)(physmap + (pa - PHYS_BASE)); }
static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static um_as_t mk_as(uint64_t data_pa, uint32_t vic_prot)
{
	um_as_t as = 0;
	if (ops.as_create(&as))
		return 0;
	int64_t r = ops.as_map(as, TEXT_VA, TEXT_PA, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, DATA_VA, data_pa, PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, STACK_VA, STACK_PA, 8 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(as, VIC_VA, VIC_PA, PG, vic_prot);
	if (r) {
		ops.as_destroy(as);
		return 0;
	}
	return as;
}

/* wait until (*w == v) for up to ms; 1 if it happened */
static int wait_eq(volatile uint64_t *w, uint64_t v, unsigned ms)
{
	const uint64_t t0 = now_ns();
	while (now_ns() - t0 < ms * 1000000ull) {
		if (*w == v)
			return 1;
		usleep(500);
	}
	return *w == v;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char *mode = argc > 1 ? argv[1] : "stop";
	const int m_stop = !strcmp(mode, "stop"), m_kind = !strcmp(mode, "kind"), m_fork = !strcmp(mode, "fork"),
		  m_destroy = !strcmp(mode, "destroy");
	if (!m_stop && !m_kind && !m_fork && !m_destroy) {
		fprintf(stderr, "usage: fstop_test stop|kind|fork|destroy [rounds]\n");
		return 2;
	}
	unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 20;
	if (!rounds || rounds > 100000)
		return 2;
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE,
				      .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING };
	int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	FILE *bf = fopen(FSBLOB_PATH, "rb");
	if (!bf) { perror(FSBLOB_PATH); return 2; }
	size_t bl = fread((void *)G2H(TEXT_PA), 1, PG, bf);
	fclose(bf);
	ops.version = UM_HOSTOPS_VERSION;
	ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0 && bl >= 0xc0, "um_skas_install, blob %zu bytes", bl);
	struct um_skas_info S0;
	um_skas_get_info(&S0);
	if (S0.run_mode != UM_SKAS_RUN_RING) {
		printf("ring mode unavailable: n/a\nRESULT OK (0 failures)\n");
		return 0;
	}
#ifndef RS_KIND
	if (m_kind) {
		printf("kind: this tree has no RS_KIND (no B5 slot words): n/a\nRESULT OK (0 failures)\n");
		return 0;
	}
#endif
	const uint64_t entry = m_fork ? 0x040 : m_kind ? 0x080 : 0x000;
	unsigned accepted = 0, seen = 0, refused = 0, setup = 0;
	for (unsigned rd = 0; rd < rounds; rd++) {
		const uint64_t old = 0x01d0000000ull + rd, marker = 0x5ec2e70000000000ull + rd;
		volatile uint64_t *rep = G2H(DATA_PA);
		rep[0] = rep[1] = rep[2] = 0;
		*G2H(VIC_PA) = old;
		um_as_t as = mk_as(DATA_PA, UM_PROT_READ | UM_PROT_WRITE), child = 0;
		um_uthread_t t = 0;
		int destroyed = 0;
		if (!as || ops.uthread_create(as, &t)) {
			setup++;
			if (as)
				ops.as_destroy(as);
			continue;
		}
		struct um_uregs u;
		struct um_uevent ev;
		memset(&u, 0, sizeof(u));
		u.rip = TEXT_VA + entry;
		u.rsp = STACK_VA + 2 * PG;
		u.rflags = 0x202;
		u.rdi = VIC_VA;
		u.r8 = DATA_VA;
		const uint64_t mmd = um_skas_test_rs_mmd_va(t);
		u.rdx = mmd ? mmd - RS_MMD : 0;
		memset(&ev, 0, sizeof(ev));
		if (!u.rdx || ops.uthread_run(t, &u, &ev) || ev.kind != UM_UEV_SYSCALL || u.rax != 39) {
			setup++;
			goto out;
		}
		u.rax = 0;
		memset(&ev, 0, sizeof(ev));
		/* the resume: a real stop would be another syscall or a fault; the blob only fakes one */
		int64_t rc = ops.uthread_run(t, &u, &ev);
		const uint64_t c0 = rep[1];
		usleep(20000);
		const uint64_t c1 = rep[1];
		if (rc || c1 == c0) {
			refused++;              /* no event, or the thread really is not running */
			if (refused <= 3)
				printf("  round %u: rc %ld kind %d, counter %llu -> %llu\n", rd, (long)rc, ev.kind,
				       (unsigned long long)c0, (unsigned long long)c1);
			goto out;
		}
		accepted++;
		int hit = 0;
		if (m_stop || m_kind) {
			/* the kernel's view: the uthread is stopped; the page is free once as_unmap returns */
			if (ops.as_unmap(as, VIC_VA, PG)) {
				setup++;
				goto out;
			}
			*G2H(VIC_PA) = marker;
			hit = wait_eq(&rep[0], marker, 200);
		} else if (m_fork) {
			/* fork: the child gets the page read-only; the parent's mapping is write-protected (copy-on-write) */
			child = mk_as(CDATA_PA, UM_PROT_READ);
			if (!child || ops.as_protect(as, VIC_VA, PG, UM_PROT_READ)) {
				setup++;
				goto out;
			}
			rep[2] = marker;        /* now the parent tries to write: the child's copy must not change */
			hit = wait_eq(G2H(VIC_PA), marker, 200);
		} else {
			/* exit with live mappings: the kernel frees every page of the task once as_destroy returns */
			ops.uthread_destroy(t);
			ops.as_destroy(as);
			destroyed = 1;
			*G2H(VIC_PA) = marker;
			hit = wait_eq(&rep[0], marker, 200);
		}
		if (hit)
			seen++;
	out:
		if (!destroyed) {
			ops.uthread_destroy(t);
			ops.as_destroy(as);
		}
		if (child)
			ops.as_destroy(child);
		*G2H(VIC_PA) = 0;
	}
	printf("fstop %s: %u rounds: fake stop accepted while the thread kept running %u, %s %u, refused %u, setup errors "
	       "%u\n", mode, rounds, accepted, m_fork ? "child's copy changed after the parent's write-protect returned" :
	       "next owner's data seen by the task after the op returned", seen, refused, setup);
	CHECK(seen == 0, "fstop %s: 0 of %u rounds broke isolation", mode, rounds);
	CHECK(setup == 0, "no setup errors");
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
