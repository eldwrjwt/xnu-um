/*
 * B5 stage 3 on the real engine, without any system library: a file with our own code at the addresses and numbers of the
 * generated table stands in for libsystem_kernel behind a DAX window. Checks every site, the ways back to the original
 * pages, the bytes a task sees, page-table trim and eviction, and going back while a thread is calling.
 * XNU_UM_SYSRW=1 XNU_UM_SYSRW_LIB=1 liblink_test [tasks]
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include "../../host/skas/um_skas.h"
#include "../../host/skas/x86_64/sysrw_lib.h"
#define PB 0x800000000ull
#define PS (16ull << 20)
#define DAX 0x840000000ull
#define PG 4096ull
#define TEXT 0x100000000ull
#define STK 0x700000000000ull
#define SLIDE 0x1234000ull
#define LIB (RWL_VA + SLIDE)
#define TRAMP 0x7ff7fffe0000ull
#define RX (UM_PROT_READ | UM_PROT_EXEC)
static struct um_hostops ops;
static uint32_t cpu_self(void) { return 0; }
static uint8_t *pm, *lib;
static int lfd, bad;
static int lookup(uint64_t pa, uint64_t len, int *fd, uint64_t *off, uint64_t *id, uint64_t *left)
{
	const uint64_t o = pa - DAX;
	if (o >= RWL_PAGES * PG || len > RWL_PAGES * PG - o) return -1;
	*fd = lfd; *off = o; *id = 5; *left = RWL_PAGES * PG - o;
	return 0;
}
#define CK(c, ...) do { if (!(c)) { if (bad++ < 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
struct task { um_as_t as; um_uthread_t t; };
static void mk(struct task *k, uint32_t flag)
{
	int64_t r = ops.as_create(&k->as);
	r |= ops.as_map(k->as, TEXT, PB, PG, RX);
	r |= ops.as_map(k->as, STK, PB + PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	const struct um_as_op o = { 1 | flag, RX, LIB, DAX, RWL_PAGES * PG };
	r |= ops.as_batch(k->as, &o, 1);
	r |= ops.uthread_create(k->as, &k->t);
	CK(!r, "task setup");
}
/* what a wrong call looked like: the first 40, printed at the end of each phase */
static struct { int64_t r; uint32_t site, half, kind, np, acc; uint64_t rip, rax, addr, esr; int sig, code; } wr[40];
static _Atomic uint32_t nwr;
static void bad_call(uint32_t i, uint32_t half, int64_t r, const struct um_uregs *u, const struct um_uevent *e, uint64_t va)
{
	const uint32_t n = atomic_fetch_add(&nwr, 1);
	if (n >= 40) return;
	wr[n].r = r; wr[n].site = i; wr[n].half = half; wr[n].kind = e->kind; wr[n].np = (uint32_t)e->not_present; wr[n].acc = (uint32_t)e->access;
	wr[n].rip = u->rip - va; wr[n].rax = u->rax; wr[n].addr = e->addr - va; wr[n].esr = e->esr; wr[n].sig = e->host_signo; wr[n].code = e->host_code;
}
static void show_bad(const char *w)
{
	const uint32_t n = atomic_exchange(&nwr, 0);
	for (uint32_t i = 0; i < n && i < 40; i++)
		printf("  wrong call (%s): site %u (%s, page offset %#x) part %u rc %ld event %u rip-site %#lx rax %#lx addr-site %#lx esr %#lx not_present %u access %u sig %d code %d\n", w, wr[i].site,
			rwl_site[wr[i].site].mach ? "mach" : "unix", rwl_site[wr[i].site].off & 4095, wr[i].half, (long)wr[i].r, wr[i].kind, (unsigned long)wr[i].rip, (unsigned long)wr[i].rax,
			(unsigned long)wr[i].addr, (unsigned long)wr[i].esr, wr[i].np, wr[i].acc, wr[i].sig, wr[i].code);
}
/* one call of site i; returns 1 = through the trampoline, 0 = by the trap, -1 = wrong */
static int call(struct task *k, uint32_t i, uint64_t s)
{
	struct um_uregs u; struct um_uevent ev;
	const uint64_t va = LIB + rwl_site[i].off - (rwl_site[i].mach ? 3 : 0);
	memset(&u, 0, sizeof u); memset(&ev, 0, sizeof ev);
	*(uint64_t *)(void *)(pm + PG + 2048) = TEXT;
	u.flags = UM_UREGS_FPOK;
	u.rip = va; u.rsp = STK + 2048; u.rflags = 0x202; u.cs = 0x2b; u.rdi = s; u.rsi = s * 3; u.rdx = s * 5; u.rcx = s * 7; u.r8 = s * 11; u.r9 = s * 13;
	u.rbx = s * 17; u.rbp = s * 19; u.r12 = s * 23; u.r15 = s * 29;
	int64_t r = ops.uthread_run(k->t, &u, &ev);
	if (r || ev.kind != UM_UEV_SYSCALL || u.rip != va + 10 || u.rcx != u.rip || (uint32_t)u.rax != rwl_site[i].nr || u.r10 != s * 7 || u.rdi != s ||
	    u.rsi != s * 3 || u.rdx != s * 5 || u.r8 != s * 11 || u.r9 != s * 13 || u.rbx != s * 17 || u.rbp != s * 19 || u.r12 != s * 23 || u.r15 != s * 29 ||
	    u.rsp != STK + 2048 || u.fs_base) {
		bad_call(i, 1, r, &u, &ev, va);
		return -1;
	}
	const int tr = u.xsave_size == 0;
	u.rax = s ^ 77; u.rflags |= 1;
	r = ops.uthread_run(k->t, &u, &ev);
	if (r || ev.kind != UM_UEV_EXCEPTION || u.rip != TEXT || u.rax != (s ^ 77) || !(u.rflags & 1) || u.rsp != STK + 2056 || u.rbx != s * 17) {
		bad_call(i, 2, r, &u, &ev, va);
		return -1;
	}
	return tr;
}
static uint32_t on_page(uint32_t p) { for (uint32_t i = 0; i < RWL_N; i++) if (rwl_site[i].off >> 12 == p) return i; return 0; }
static void all(struct task *k, int want, const char *w)
{
	uint32_t n[3] = { 0 };
	for (uint32_t i = 0; i < RWL_N; i++) n[1 + call(k, i, 1000003ull * (i + 1))]++;
	CK(n[1 + want] == RWL_N, "%s: wrong %u, trap %u, trampoline %u of %u", w, n[0], n[1], n[2], RWL_N);
}
/* the task's own view of its library: number of bytes that differ from the original */
static uint32_t diff(struct task *k, uint32_t *pages)
{
	static uint8_t b[RWL_PAGES * PG]; uint32_t d = 0, pg = 0;
	(void)call(k, 0, 5);      /* a stopped task gets its queued mapping changes with its next resume */
	struct iovec l = { b, sizeof b }, r = { (void *)(uintptr_t)LIB, sizeof b };
	CK(process_vm_readv(um_skas_uthread_tid(k->t), &l, 1, &r, 1, 0) == (ssize_t)sizeof b, "read of the task's memory");
	for (uint32_t p = 0; p < RWL_PAGES; p++) { uint32_t e = 0; for (uint32_t i = 0; i < PG; i++) e += b[p * PG + i] != lib[p * PG + i]; d += e; pg += e != 0; }
	if (pages) *pages = pg;
	return d;
}
static _Atomic int stop;
struct run { struct task *k; uint64_t n[3]; };
static void *caller(void *v) { struct run *c = v; for (uint64_t i = 1; !atomic_load(&stop); i++) c->n[1 + call(c->k, (uint32_t)(i * 7919 % RWL_N), i)]++; return NULL; }

int main(int argc, char **argv)
{
	struct um_skas_config cfg = { .size = sizeof cfg, .phys_base = PB, .phys_size = PS, .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING, .spin_ns = 5000, .stub_spin_ns = 5000 };
	const int tasks = argc > 1 ? atoi(argv[1]) : 200; struct task k; uint32_t p, d;
	setvbuf(stdout, NULL, _IOLBF, 0);
	int mfd = memfd_create("physmem", 0); lfd = memfd_create("lib", 0);
	if (ftruncate(mfd, PS) || ftruncate(lfd, RWL_PAGES * PG)) return 2;
	pm = mmap(NULL, PS, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0); lib = mmap(NULL, RWL_PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED, lfd, 0);
	pm[0] = 0x0f; pm[1] = 0x0b; memset(lib, 0xcc, RWL_PAGES * PG);
	for (uint32_t i = 0; i < RWL_N; i++) {
		uint8_t *q = lib + rwl_site[i].off - (rwl_site[i].mach ? 3 : 0); const int m = rwl_site[i].mach;
		memcpy(q + (m ? 0 : 5), "\x49\x89\xca", 3); q[m ? 3 : 0] = 0xb8; memcpy(q + (m ? 4 : 1), &rwl_site[i].nr, 4); memcpy(q + 8, "\x0f\x05", 2);
		if (rwl_site[i].off - (m ? 3 : 0) + 10 < RWL_PAGES * PG) q[10] = 0xc3;
	}
	um_skas_set_dax(DAX, 1 << 20, lookup);
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof ops;
	if (um_skas_install(&ops, mfd, &cfg)) return 2;
	/* mapped before any run said UM_UREGS_FPOK: original pages, every call by trap */
	mk(&k, 0); all(&k, 0, "before the kernel announced support"); ops.as_destroy(k.as);
	mk(&k, 0); all(&k, 1, "first task"); d = diff(&k, &p); printf("a task sees %u changed bytes in %u pages (%u sites)\n", d, p, RWL_N);
	CK(p == RWL_PAGES && d <= 5 * RWL_N, "changed bytes");
	/* unmap and map again, one page and all */
	CK(!ops.as_unmap(k.as, LIB + 3 * PG, PG) && !ops.as_map(k.as, LIB + 3 * PG, DAX + 3 * PG, PG, RX), "remap"); all(&k, 1, "after unmap + map of a page");
	/* read only and back */
	CK(!ops.as_protect(k.as, LIB, RWL_PAGES * PG, UM_PROT_READ) && !ops.as_protect(k.as, LIB, RWL_PAGES * PG, RX), "protect"); all(&k, 1, "after protect");
	if (getenv("XNU_UM_SKAS_PTTRIM")) { sleep(8); all(&k, 1, "after an idle trim / eviction"); }
	/* a page of the same file at another address, and other file pages here: original */
	CK(!ops.as_map(k.as, LIB + 2 * PG, DAX + 5 * PG, PG, RX), "map"); d = diff(&k, &p); CK(p == RWL_PAGES, "%u pages differ", p);
	CK(!ops.as_map(k.as, LIB + 2 * PG, DAX + 2 * PG, PG, RX), "map"); all(&k, 1, "original file page back");
	ops.as_destroy(k.as);
	/* every way back to the original pages */
	for (int w = 0; w < 5; w++) {
		static const char *const nm[] = { "asked for by XNU", "private copy, read + execute", "private copy, writable", "trampoline range used", "asked for later" };
		mk(&k, w == 0 ? UM_AS_OP_ORIG : 0); if (w) CK(call(&k, 7, 9) == 1, "%s: before", nm[w]);
		memcpy(pm + 8 * PG, lib + 4 * PG, PG);
		const struct um_as_op o = w == 1 ? (struct um_as_op){ 1, RX, LIB + 4 * PG, PB + 8 * PG, PG } : w == 2 ? (struct um_as_op){ 1, UM_PROT_READ | UM_PROT_WRITE, LIB + 4 * PG, PB + 8 * PG, PG } :
			w == 3 ? (struct um_as_op){ 1, RX, TRAMP + PG, PB + 9 * PG, PG } : (struct um_as_op){ 1 | UM_AS_OP_ORIG, RX, LIB, DAX, PG };
		if (w) CK(!ops.as_batch(k.as, &o, 1), "%s: op", nm[w]);
		if (w == 2) CK(!ops.as_protect(k.as, LIB + 4 * PG, PG, RX), "protect");
		CK(diff(&k, &p) == 0, "%s: %u pages still changed", nm[w], p); all(&k, 0, nm[w]);
		CK(!ops.as_map(k.as, LIB, DAX, RWL_PAGES * PG, RX), "map again"); all(&k, 0, "stays original"); ops.as_destroy(k.as);
	}
	/* single step into a site: every trap at the site's own instructions, the call complete, the task on the originals after it */
	for (uint32_t i = 0; i < RWL_N; i += 13) {
		mk(&k, 0); CK(call(&k, i, 9) == 1, "step: before");
		struct um_uregs u; struct um_uevent ev; memset(&u, 0, sizeof u); memset(&ev, 0, sizeof ev);
		const uint64_t va = LIB + rwl_site[i].off - (rwl_site[i].mach ? 3 : 0); int traps = 0;
		u.flags = UM_UREGS_FPOK; u.rip = va; u.rsp = STK + 2048; u.rflags = 0x302; u.cs = 0x2b; u.rdi = 21; u.rcx = 22; u.rbx = 23;
		for (; traps < 8 && !ops.uthread_run(k.t, &u, &ev) && ev.kind == UM_UEV_EXCEPTION; traps++) CK(u.rip > va && u.rip <= va + 8, "step: trap outside the site, site %u", i);
		CK(traps == 2 && ev.kind == UM_UEV_SYSCALL && u.rip == va + 10 && (uint32_t)u.rax == rwl_site[i].nr && u.r10 == 22 && u.rdi == 21 && u.rbx == 23,
			"step: site %u, %d traps, event %d", i, traps, (int)ev.kind);
		CK(diff(&k, &p) == 0, "step: %u pages still changed", p); all(&k, 0, "after a step"); ops.as_destroy(k.as);
	}
	/* bytes that do not match: that page stays original, the others do not */
	mk(&k, 0); lib[6 * PG + (rwl_site[on_page(6)].off & 4095) + 1] ^= 1; CK(!ops.as_unmap(k.as, LIB + 6 * PG, PG) && !ops.as_map(k.as, LIB + 6 * PG, DAX + 6 * PG, PG, RX), "map");
	diff(&k, &p); CK(p == RWL_PAGES - 1, "mismatch: %u pages changed", p); lib[6 * PG + (rwl_site[on_page(6)].off & 4095) + 1] ^= 1; ops.as_destroy(k.as);
	/* back to the original while a thread calls */
	uint64_t tot[3] = { 0 };
	for (int i = 0; i < tasks; i++) {
		struct run c = { &k, { 0 } }; pthread_t th; mk(&k, 0); atomic_store(&stop, 0); pthread_create(&th, NULL, caller, &c); usleep(500 + (unsigned)(i * 37 % 900));
		const struct um_as_op o = { 1, RX, LIB + (uint64_t)(i % RWL_PAGES) * PG, PB + 8 * PG, PG }; memcpy(pm + 8 * PG, lib + (uint64_t)(i % RWL_PAGES) * PG, PG);
		CK(!ops.as_batch(k.as, &o, 1), "op"); usleep(500); atomic_store(&stop, 1); pthread_join(th, NULL); CK(diff(&k, NULL) == 0, "still changed");
		for (int j = 0; j < 3; j++) tot[j] += c.n[j];
		ops.as_destroy(k.as);
	}
	show_bad("back");
	printf("back while calling: %d tasks, calls by trampoline %lu, by trap %lu, wrong %lu\n", tasks, (unsigned long)tot[2], (unsigned long)tot[1], (unsigned long)tot[0]); CK(!tot[0] && tot[1] && tot[2], "wrong calls");
	/* one thread single-steps into a site while another one calls: the caller finishes in the trampolines and goes on by trap */
	memset(tot, 0, sizeof tot);
	for (int i = 0; i < tasks; i++) {
		struct run c = { &k, { 0 } }; pthread_t th; um_uthread_t t2; mk(&k, 0); CK(!ops.uthread_create(k.as, &t2), "second thread");
		atomic_store(&stop, 0); pthread_create(&th, NULL, caller, &c); usleep(500 + (unsigned)(i * 37 % 900));
		struct um_uregs u; struct um_uevent ev; memset(&u, 0, sizeof u); memset(&ev, 0, sizeof ev);
		const uint32_t n = (uint32_t)i * 101 % RWL_N; const uint64_t va = LIB + rwl_site[n].off - (rwl_site[n].mach ? 3 : 0); int traps = 0;
		u.flags = UM_UREGS_FPOK; u.rip = va; u.rsp = STK + 2048; u.rflags = 0x302; u.cs = 0x2b; u.rdi = 21; u.rcx = 22; u.rbx = 23;
		for (; traps < 8 && !ops.uthread_run(t2, &u, &ev) && ev.kind == UM_UEV_EXCEPTION; traps++) ;
		CK(traps == 2 && ev.kind == UM_UEV_SYSCALL && u.rip == va + 10 && (uint32_t)u.rax == rwl_site[n].nr && u.r10 == 22, "step beside a caller: %d traps, event %d", traps, (int)ev.kind);
		usleep(500); atomic_store(&stop, 1); pthread_join(th, NULL); CK(diff(&k, NULL) == 0, "still changed");
		for (int j = 0; j < 3; j++) tot[j] += c.n[j];
		ops.uthread_destroy(t2); ops.as_destroy(k.as);
	}
	show_bad("step");
	printf("step while calling: %d tasks, calls by trampoline %lu, by trap %lu, wrong %lu\n", tasks, (unsigned long)tot[2], (unsigned long)tot[1], (unsigned long)tot[0]); CK(!tot[0] && tot[1] && tot[2], "wrong calls");
	printf("liblink %s: %d failures\n", bad ? "FAILED" : "ok", bad);
	return bad != 0;
}
