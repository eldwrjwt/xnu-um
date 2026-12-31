/*
 * Glue between the SKAS engine and host/core (UM_HOST_MODULE). Built only as part of the
 * runtime binary (host/user/skas/module.mk); libumskas.a and the tests do not use this file.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "runtime.h"
#include "um_skas.h"

/* IRQ signal interrupted the vCPU while it was in host code (e.g. blocked in uthread_run). */
static void skas_kick_hook(uint32_t cpu)
{
	um_skas_kick_cpu(cpu);  /* async-signal-safe: atomics + tgkill */
}

#ifdef UM_HAVE_DAX
/* P-S4: mem/dax.c extent lookup for the engine */
static int skas_dax_lookup(uint64_t pa, uint64_t len, int *fd, uint64_t *foff, uint64_t *id, uint64_t *left)
{
	struct um_dax_ref r;
	if (um_dax_lookup(pa, len, &r))
		return -1;
	*fd = r.fd;
	*foff = r.foff;
	*id = r.id;
	*left = r.len;
	return 0;
}

/* P-DX3: mem/dax.c range lookup (one hold of its extent lock) for the engine */
static int skas_dax_range(uint64_t pa, uint64_t len, struct um_skas_dax_part *p, uint32_t max)
{
	struct um_dax_ref r[16];
	if (max > 16)
		max = 16;
	const int n = um_dax_lookup_range(pa, len, r, max);
	for (int i = 0; i < n; i++) {
		p[i].id = r[i].id;
		p[i].foff = r[i].foff;
		p[i].len = r[i].len;
		p[i].fd = r[i].fd;
	}
	return n;
}

/* P-DX3 (P-EX1 exit report): whether the inferred cross-extent map case happens, in every boot log */
static void skas_dax_exit_report(void)
{
	struct um_skas_info si;
	um_skas_get_info(&si);
	char line[240];
	const int n = snprintf(line, sizeof(line), "skas: exit: dax %lu window maps, P-DX3 %lu maps split at an extent's end, "
			       "%lu early sends, %lu stale fresh opens, %lu stub op kills\n", (unsigned long)si.dax_maps,
			       (unsigned long)si.dax_dx3_splits, (unsigned long)si.dax_dx3_sends,
			       (unsigned long)si.dax_dx3_stale, (unsigned long)si.stub_op_kills);
	if (n > 0 && write(2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1) < 0)
		return;
}
#endif

static void skas_install(struct um_hostops *ops)
{
	struct um_skas_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.size = sizeof(cfg);
	cfg.phys_base = um_physmem_base();
	cfg.phys_size = um_physmem_size();
	cfg.cpu_self = um_cpu_self;
	cfg.errno_to_darwin = um_errno_linux_to_darwin;
	/* --skas fault=precise|heuristic,mm=mailbox|ptrace,spin=<ns>,spawn=zygote|fork,pool=<n> (-1 = off),check=<bits>,
	   run=ring|ptrace,sspin=<ns> */
	const char *o = um_opt_get("skas", 0);
	char v[32];
	if (o && um_opt_kv(o, "fault", v, sizeof(v)) && !strcmp(v, "heuristic"))
		cfg.fault_mode = UM_SKAS_FAULT_HEURISTIC;
	if (o && um_opt_kv(o, "mm", v, sizeof(v)) && !strcmp(v, "ptrace"))
		cfg.mm_mode = UM_SKAS_MM_PTRACE;
	if (o && um_opt_kv(o, "spin", v, sizeof(v)))
		cfg.spin_ns = (uint32_t)strtoul(v, NULL, 0);
	if (o && um_opt_kv(o, "spawn", v, sizeof(v)) && !strcmp(v, "fork"))
		cfg.spawn_mode = UM_SKAS_SPAWN_FORK;
	if (o && um_opt_kv(o, "check", v, sizeof(v)))
		cfg.check = (uint32_t)strtoul(v, NULL, 0);
	if (o && um_opt_kv(o, "pool", v, sizeof(v)))
		cfg.pool = (int32_t)strtol(v, NULL, 0);
	/* P-S7: run=ring|ptrace, sspin=<ns> (stub-side spin of ring mode) */
	if (o && um_opt_kv(o, "run", v, sizeof(v)) && !strcmp(v, "ring"))
		cfg.run_mode = UM_SKAS_RUN_RING;
	if (o && um_opt_kv(o, "sspin", v, sizeof(v)))
		cfg.stub_spin_ns = (uint32_t)strtoul(v, NULL, 0);
	/* cspin=<ns> (0 = off) and slice=<ns> (custom EEVDF slice of every stub thread): A/B knobs that ride on
	   run-macos's SKAS_OPTS */
	if (o && um_opt_kv(o, "cspin", v, sizeof(v))) {
		unsigned long c = strtoul(v, NULL, 0);
		cfg.cspin_ns = c ? (uint32_t)(c > 100000 ? 100000 : c) : UINT32_MAX;
	}
	if (o && um_opt_kv(o, "slice", v, sizeof(v)))
		cfg.slice_ns = (uint32_t)strtoul(v, NULL, 0);
	/* P-TS1 tslack=<ns> (1..1000000; off by default): timer slack of the runtime's timer and vCPU threads only */
	if (o && um_opt_kv(o, "tslack", v, sizeof(v))) {
		char *e;
		unsigned long n = strtoul(v, &e, 10);
		if (*e || n > 1000000ul)
			um_log("skas: tslack=%s ignored (1..1000000 ns)", v);
		else if (n) {
			um_cpu_set_timerslack(n);
			um_log("skas: P-TS1 timer slack %lu ns on the timer and vCPU threads (Linux default 50000)", n);
		}
	}
#ifdef UM_HAVE_GPU_WINDOW
	/* P-G8: before install, so the zygote (and so every stub) holds the GPU memfd */
	{
		uint64_t gpa, gsz;
		int gfd;
		if (um_gpu_window(&gpa, &gsz, &gfd))
			um_skas_set_gpu(gpa, gsz, gfd);
	}
#endif
#ifdef UM_HAVE_NAT_WINDOW
	/* P-G1: before install too (every stub holds the native memfd) */
	{
		uint64_t npa, nsz;
		int nfd;
		if (um_nat_window(&npa, &nsz, &nfd))
			um_skas_set_native(npa, nsz, nfd);
	}
#endif
#if defined(UM_HAVE_PCIMEM_WINDOW) && defined(UM_SKAS_HAVE_PCIMEM) && defined(__x86_64__)
	/* the PCI slot's memory window: before install too; the slot (prio 90) attached the device's memfd before this module runs */
	{
		uint64_t ppa, psz;
		int pfd;
		if (um_pcimem_window(&ppa, &psz, &pfd))
			um_skas_set_pcimem(ppa, psz, pfd);
	}
#endif
	int rc = um_skas_install(ops, um_physmem_fd(), &cfg);
#ifdef UM_HAVE_DAX
	uint64_t dpa, dsz;
	if (rc == 0 && um_dax_window(&dpa, &dsz)) {
		um_skas_set_dax(dpa, dsz, skas_dax_lookup);
		um_skas_set_dax_range(skas_dax_range);
		(void)um_exit_report_register(skas_dax_exit_report);
	}
#endif
#ifdef UM_HAVE_SLIDE
	/* P-S9: runtime contract (proposed): int um_slide_window(uint64_t *pa, uint64_t *size, uint64_t *memfd_off) */
	uint64_t spa, ssz, soff;
	if (rc == 0 && um_slide_window(&spa, &ssz, &soff))
		um_skas_set_slide(spa, ssz, soff);
#endif
	if (rc) {
		um_log("skas: install failed (%d); as_*/uthread_* stay -ENOSYS", rc);
		return;
	}
	um_cpu_set_kick_hook(skas_kick_hook);
	um_slots_set_urun_b(um_skas_uthread_run_nospin);
	um_slots_set_ucpu(um_skas_uthread_cpu_ns, um_skas_ucpu_stats);
	if (um_verbose)
		um_log("skas: installed (fault=%s mm=%s spin=%u spawn=%s pool=%d run=%s sspin=%u cspin=%d slice=%u)",
		       cfg.fault_mode ? "heuristic" : "precise", cfg.mm_mode ? "ptrace" : "mailbox", cfg.spin_ns,
		       cfg.spawn_mode ? "fork" : "zygote", cfg.pool, cfg.run_mode ? "ring" : "ptrace", cfg.stub_spin_ns,
		       cfg.cspin_ns == UINT32_MAX ? 0 : cfg.cspin_ns ? (int)cfg.cspin_ns : -1, cfg.slice_ns);
}

UM_HOST_MODULE(skas, 100, skas_install);

/* XNU_UM_SKAS_STATS profile: time the hostfs and cpu_idle ops too (they are installed by later modules) */
static void skasprof_install(struct um_hostops *ops)
{
	(void)ops;
	um_skas_prof_late_install();
}
UM_HOST_MODULE(skasprof, 900, skasprof_install);
