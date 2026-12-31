/*
 * P-BF1: a queued as op batch (sent with a resume, ring mode) that fails in the stub must not let any thread of the
 * task run user code again: the stub keeps the mapping XNU believes gone (or its old permissions), and XNU may hand
 * the frame to another task at once. Each case runs user code that writes a marker through the page the batch was to
 * unmap or write-protect; the marker must never appear in the frame (read through the host's physmap), and the
 * task must end UM_UEV_DEAD with its stub gone and one more stub op kill.
 *   A. sole uthread, munmap fails          B. sole uthread, mprotect downgrade (RW -> R) fails
 *   C. two stopped uthreads (P-AS1), munmap fails; the one resumed second (a sibling, after the batch) dies too
 *   D. as C with both uthreads resumed at the same time (either may carry the batch)
 *   E. as A with the result words cleared (a forging task): the host decides from the completion byte
 *   F. control: the same munmap succeeds: the write faults at the page (no marker), the task lives
 * TEST ONLY hooks (libumskas-test.a): um_skas_test_fail_chain, um_skas_test_forge_results.
 * Needs ring + mailbox mode with queueing (77 otherwise): XNU_UM_SKAS_RUN=ring bf_test
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"
#include "../../host/skas/x86_64/stubgone.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (16ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define DATA_VA   0x180000000ull
#define STACK_TOP 0x700000100000ull
#define TEXT_PA   (PHYS_BASE)
#define STACK_PA  (PHYS_BASE + PG)          /* 4 pages */
#define DATA_PA0  (PHYS_BASE + 16 * PG)     /* case i uses DATA_PA0 + i * PG */

static struct um_hostops ops;
static int failures;
static uint8_t *physmap;
#define CHECK(c, ...) do { if (c) printf("PASS "); else { printf("FAIL "); failures++; } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static _Thread_local uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }

/* TEXT_VA: ud2 (the first run stops here); TEXT_VA + 2: movabs $DATA_VA, %rax; movl $0x42, (%rax); ud2 */
static void put_code(void)
{
	uint8_t c[32], *p = c;
	*p++ = 0x0f; *p++ = 0x0b;
	*p++ = 0x48; *p++ = 0xb8;
	const uint64_t va = DATA_VA;
	memcpy(p, &va, 8); p += 8;
	*p++ = 0xc7; *p++ = 0x00; *p++ = 0x42; *p++ = 0; *p++ = 0; *p++ = 0;
	*p++ = 0x0f; *p++ = 0x0b;
	memcpy(physmap + (TEXT_PA - PHYS_BASE), c, (size_t)(p - c));
}

struct task { um_as_t as; um_uthread_t t[2]; struct um_uregs r[2]; pid_t pid; int nt; uint64_t dpa; };

static int task_new(struct task *k, int nt, uint64_t dpa)
{
	memset(k, 0, sizeof(*k));
	k->nt = nt;
	k->dpa = dpa;
	memset(physmap + (dpa - PHYS_BASE), 0, PG);
	int64_t r = ops.as_create(&k->as);
	if (r)
		return -1;
	k->pid = um_skas_as_pid(k->as);
	r |= ops.as_map(k->as, TEXT_VA, TEXT_PA, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(k->as, STACK_TOP - 4 * PG, STACK_PA, 4 * PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(k->as, DATA_VA, dpa, PG, UM_PROT_READ | UM_PROT_WRITE);
	for (int i = 0; i < nt && !r; i++) {
		r |= ops.uthread_create(k->as, &k->t[i]);
		/* a first run to the ud2 at TEXT_VA: the uthread is then stopped in the kernel, as after any event */
		memset(&k->r[i], 0, sizeof(k->r[i]));
		k->r[i].rip = TEXT_VA; k->r[i].rsp = STACK_TOP - 64 - 256 * (uint64_t)i; k->r[i].rflags = 0x202;
		struct um_uevent ev;
		memset(&ev, 0, sizeof(ev));
		if (!r && (ops.uthread_run(k->t[i], &k->r[i], &ev) != 0 || ev.kind != UM_UEV_EXCEPTION || ev.host_signo != SIGILL))
			r = -1;
		k->r[i].rip = TEXT_VA + 2;
	}
	return r ? -1 : 0;
}

static void task_end(struct task *k)
{
	for (int i = 0; i < k->nt; i++)
		ops.uthread_destroy(k->t[i]);
	ops.as_destroy(k->as);
}

static uint32_t marker(const struct task *k)
{
	uint32_t v;
	memcpy(&v, physmap + (k->dpa - PHYS_BASE), sizeof(v));
	return v;
}

/* run uthread i until it reports something other than an interrupt (at most 4 runs); its last event kind, and in
   *saw the OR of (1 << kind) over every run */
static uint32_t run_until(struct task *k, int i, uint32_t *saw)
{
	struct um_uevent ev;
	uint32_t kind = 0;
	for (int n = 0; n < 4; n++) {
		memset(&ev, 0, sizeof(ev));
		if (ops.uthread_run(k->t[i], &k->r[i], &ev) != 0)
			return 0;
		kind = ev.kind;
		*saw |= 1u << kind;
		if (kind != UM_UEV_INTERRUPT)
			break;
	}
	return kind;
}

struct par { struct task *k; int i; uint32_t kind, saw; _Atomic int go; };
static void *par_run(void *a)
{
	struct par *p = a;
	my_cpu = 1;
	while (!atomic_load(&p->go))
		;
	p->kind = run_until(p->k, p->i, &p->saw);
	return NULL;
}

/* one case: queue op (unmap, or protect to READ) on a task of nt stopped uthreads, fail it (unless control), resume */
static void one_case(const char *name, int nt, int protect, int forge, int control, int parallel, uint64_t dpa)
{
	struct task k;
	if (task_new(&k, nt, dpa)) {
		CHECK(0, "%s: task setup", name);
		return;
	}
	struct um_skas_info s0, s1;
	um_skas_get_info(&s0);
	const int64_t qr = protect ? ops.as_protect(k.as, DATA_VA, PG, UM_PROT_READ) : ops.as_unmap(k.as, DATA_VA, PG);
	struct um_skas_info sq;
	um_skas_get_info(&sq);
	const uint64_t queued = sq.defer_ops - s0.defer_ops;
	if (!control)
		um_skas_test_fail_chain(1);
	if (forge)
		um_skas_test_forge_results(k.as);
	uint32_t saw0 = 0, saw1 = 0, k0 = 0, k1 = 0;
	if (parallel) {
		struct par p = { .k = &k, .i = 1 };
		pthread_t th;
		const int ok = pthread_create(&th, NULL, par_run, &p) == 0;
		atomic_store(&p.go, 1);
		k0 = run_until(&k, 0, &saw0);
		if (ok)
			pthread_join(th, NULL);
		k1 = p.kind;
		saw1 = p.saw;
	} else {
		k0 = run_until(&k, 0, &saw0);
		if (nt > 1)
			k1 = run_until(&k, 1, &saw1);
	}
	const uint32_t mk = marker(&k);
	um_skas_get_info(&s1);
	um_skas_test_fail_chain(0);
	const uint64_t kills = s1.stub_op_kills - s0.stub_op_kills, chains = s1.defer_chains - s0.defer_chains;
	const uint64_t fbo = s1.mb_fbyte_only - s0.mb_fbyte_only;
	if (control) {
		CHECK(qr == 0 && queued == 1 && chains >= 1 && mk == 0 && k0 == UM_UEV_FAULT && kills == 0,
		      "%s: queued %lu, chains %lu, marker %#x, run kind %u (want FAULT), kills %lu", name,
		      (unsigned long)queued, (unsigned long)chains, mk, k0, (unsigned long)kills);
	} else {
		const int gone = um_stub_threads_gone(k.pid);
		const uint32_t bad = (1u << UM_UEV_EXCEPTION) | (1u << UM_UEV_FAULT) | (1u << UM_UEV_SYSCALL);
		CHECK(qr == 0 && queued == 1 && chains >= 1 && mk == 0 && k0 == UM_UEV_DEAD && !(saw0 & bad) &&
		      (nt < 2 || (k1 == UM_UEV_DEAD && !(saw1 & bad))) && gone && kills == 1 && (!forge || fbo == 1),
		      "%s: queued %lu, chains %lu, marker %#x (want 0), runs end %u/%u (want DEAD %u; events seen %#x/%#x), "
		      "stub gone %d, stub op kills +%lu, byte-only failures +%lu", name, (unsigned long)queued,
		      (unsigned long)chains, mk, k0, k1, UM_UEV_DEAD, saw0, saw1, gone, (unsigned long)kills,
		      (unsigned long)fbo);
	}
	task_end(&k);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	const int mfd = memfd_create("physmem", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (physmap == MAP_FAILED) { perror("mmap"); return 2; }
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	CHECK(um_skas_install(&ops, mfd, &cfg) == 0, "um_skas_install");
	struct um_skas_info si;
	um_skas_get_info(&si);
	if (si.run_mode != UM_SKAS_RUN_RING || !si.defer) {
		printf("bf_test: needs ring + mailbox mode with queueing (run mode %u, defer %u): skipped\n", si.run_mode, si.defer);
		return 77;
	}
	put_code();
	one_case("F control, munmap succeeds", 1, 0, 0, 1, 0, DATA_PA0);
	one_case("A sole uthread, munmap fails", 1, 0, 0, 0, 0, DATA_PA0 + PG);
	one_case("B sole uthread, mprotect RW->R fails", 1, 1, 0, 0, 0, DATA_PA0 + 2 * PG);
	one_case("C two stopped uthreads, munmap fails, sibling resumed after", 2, 0, 0, 0, 0, DATA_PA0 + 3 * PG);
	one_case("D two stopped uthreads, both resumed at once", 2, 0, 0, 0, 1, DATA_PA0 + 4 * PG);
	one_case("E sole uthread, failed munmap with forged results", 1, 0, 1, 0, 0, DATA_PA0 + 5 * PG);
	um_skas_get_info(&si);
	CHECK(si.mb_seq_fails == 0 && si.mb_seq_skips == 0, "completion bytes in step (skips %lu, fails %lu)",
	      (unsigned long)si.mb_seq_skips, (unsigned long)si.mb_seq_fails);
	printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
