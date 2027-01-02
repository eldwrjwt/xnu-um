/*
 * xnu-um x86_64: machine-layer diagnostics under machdep.um (DEVELOPMENT kernels only).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 *   machdep.um.user_pa     (root, write a user VA, read back) the physical address the caller's pmap
 *                          maps it to (0 if not mapped readable). Lets tests check that shared-region
 *                          pages are the same physical pages in every task / host stub.
 *   machdep.um.nest        (read) "<ranges> <first start> <first end>" of the caller's pmap nesting
 *                          (pmap_nest of the shared region at SHARED_REGION_NESTING_BASE).
 *   machdep.um.kfaults     (read) kernel faults resolved through the kfault entry.
 *   machdep.um.stats       (read) u64[5]: as_batch calls, as_batch ops, user faults resolved by ref/mod
 *                          emulation (no vm_fault), user faults through vm_fault (each is a host round trip),
 *                          pages entered by fault-around (um_faultaround.c).
 *   machdep.um.fault_log   (write N) record the next N (<= 32) user faults that go through vm_fault;
 *                          (read) the records, u64 {pid, va, access | not_present << 8} each.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <mach/mach_types.h>
#include <kern/task.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
extern pmap_t get_task_pmap(task_t);

#if DEVELOPMENT || DEBUG
extern uint64_t um_pmap_user_pa(struct pmap *pmap, uint64_t va, uint32_t access);
extern uint32_t um_pmap_nest_info(struct pmap *pmap, uint64_t *start, uint64_t *end);
extern uint64_t um_kfault_count[];

SYSCTL_NODE(_machdep, OID_AUTO, um, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "xnu-um machine layer");

static int
um_sysctl_user_pa SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t va = 0, pa = 0;
	int error;

	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &va, sizeof(va));
	if (error) {
		return error;
	}
	pa = um_pmap_user_pa(get_task_pmap(current_task()), va, 1 /* UM_PROT_READ */);
	return SYSCTL_OUT(req, &pa, sizeof(pa));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, user_pa, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    0, 0, um_sysctl_user_pa, "Q", "physical address of a user VA in the caller's pmap");

static int
um_sysctl_nest SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t v[3] = { 0, 0, 0 };

	v[0] = um_pmap_nest_info(get_task_pmap(current_task()), &v[1], &v[2]);
	return SYSCTL_OUT(req, v, sizeof(v));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, nest, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    0, 0, um_sysctl_nest, "S", "nested ranges of the caller's pmap: count, first start, first end");

static int
um_sysctl_kfaults SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t sum = 0;

	for (unsigned i = 0; i < 64 /* UM_MAX_CPUS */; i++) {
		sum += um_kfault_count[i];
	}
	return SYSCTL_OUT(req, &sum, sizeof(sum));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, kfaults, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_kfaults, "Q", "kernel faults resolved through the kfault entry");

extern uint64_t um_stat_as_batch_calls, um_stat_as_batch_ops;   /* um_pmap.c */
extern uint64_t um_stat_fast_faults, um_stat_vm_faults;         /* um_trap.c */
extern uint64_t um_stat_fault_around;                           /* um_faultaround.c */

static int
um_sysctl_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t v[5] = { um_stat_as_batch_calls, um_stat_as_batch_ops, um_stat_fast_faults, um_stat_vm_faults,
		          um_stat_fault_around };

	return SYSCTL_OUT(req, v, sizeof(v));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, stats, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    0, 0, um_sysctl_stats, "S",
    "as_batch calls, as_batch ops, user faults resolved by ref/mod emulation, user faults through vm_fault, "
    "pages entered by fault-around");

extern uint32_t um_fault_log, um_fault_nrec;                     /* um_trap.c */
extern uint64_t um_fault_rec[32][3];

/* write N: record the next N (<= 32) user vm faults; read: the records, u64 {pid, va, access | not_present << 8} */
static int
um_sysctl_fault_log SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t n = 0;
	int error;

	if (req->newptr != USER_ADDR_NULL) {
		error = SYSCTL_IN(req, &n, sizeof(n));
		if (error) {
			return error;
		}
		um_fault_log = 0;
		um_fault_nrec = 0;
		um_fault_log = n > 32 ? 32 : n;
		return 0;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {           /* other programs' addresses */
		return EPERM;
	}
	return SYSCTL_OUT(req, um_fault_rec, (size_t)um_fault_nrec * sizeof(um_fault_rec[0]));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fault_log, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    0, 0, um_sysctl_fault_log, "S", "record the next N user faults that go through vm_fault (diagnostics)");

/* kernel pages that got the pa after their VA neighbour's (xnu/patches/um/vm-kernel-pa-contig.patch) */
extern uint64_t vm_um_kcontig_hits, vm_um_kcontig_misses, vm_um_kcontig_vahints;
SYSCTL_QUAD(_machdep_um, OID_AUTO, kcontig_hits, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kcontig_hits, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kcontig_misses, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kcontig_misses, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kcontig_vahints, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kcontig_vahints, "");
/* kernel identity chunks (xnu/patches/um/vm-kernel-chunks.patch) */
extern uint64_t vm_um_kc_st_live, vm_um_kc_st_created, vm_um_kc_st_norun, vm_um_kc_st_lowmem, vm_um_kc_st_identity,
    vm_um_kc_st_fallback, vm_um_kc_st_held, vm_um_kc_st_released, vm_um_kc_st_lost;
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_live, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_live, "chunks owned now");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_created, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_created, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_released, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_released, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_norun, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_norun, "no free aligned run");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_lowmem, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_lowmem, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_identity, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_identity, "identity pages mapped");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_fallback, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_fallback, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_held, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_held, "free pages held by chunks");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_lost, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_lost, "");
extern uint64_t vm_um_kc_st_spare_used, vm_um_kc_st_spare_made, vm_um_kc_st_spare_fail, vm_um_kc_st_trimmed;
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_spare_made, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_spare_made, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_spare_used, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_spare_used, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_spare_fail, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_spare_fail, "");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_trimmed, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_trimmed, "");
extern uint64_t vm_um_kc_st_near, vm_um_kc_st_reclaimed;
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_near, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_near, "chunks placed pa-next to a VA neighbour's");
SYSCTL_QUAD(_machdep_um, OID_AUTO, kchunk_reclaimed, CTLFLAG_RD | CTLFLAG_LOCKED, &vm_um_kc_st_reclaimed, "lost slots taken back");
/*
 * osserialize-kalloc.patch self-tests, libkern OSSerialize.cpp, test builds only (XNU_UM_TESTS=1):
 *   machdep.um.osser_selftest  OSSerialize_um_selftest(): XML and binary round trips of OSData around KHEAP_MAX_SIZE,
 *                              across the kalloc/kmem limit
 *   machdep.um.osser_timing    OSSerialize_um_timing(): binary serializations of 12 KiB .. 1 MiB, linear vs geometric
 * A read only returns the last result ("not run" before the first) and never runs anything. Writing "1" (root, as
 * every sysctl write) runs the test and then returns its result; EBUSY while either test runs. Handlers that run on
 * a read would make every "sysctl -a" run both (osser_timing alone wires a lot of memory), and two overlapping timing
 * runs could leave the global OSSerialize_um_grow off until reboot: OSSerialize_um_timing saves, changes and
 * restores it. One run at a time (um_osser_busy) makes the restore exact; while a timing run is in progress other
 * serializations may grow linearly (both growth modes are correct), and nothing stays changed after it.
 */
#if XNU_UM_TESTS
extern int OSSerialize_um_selftest(char *msg, size_t msglen);
extern int OSSerialize_um_timing(char *msg, size_t msglen);
#define UM_OSSER_RES 512
static char um_osser_res[2][UM_OSSER_RES] = { "not run", "not run" };   /* [0] selftest, [1] timing */
static uint32_t um_osser_busy;
static LCK_GRP_DECLARE(um_osser_grp, "um_osser");
static LCK_MTX_DECLARE(um_osser_mtx, &um_osser_grp);    /* um_osser_res copies only (never held across a run) */

static int
um_sysctl_osser(struct sysctl_req *req, int which)
{
	char buf[UM_OSSER_RES];
	int error;

	if (req->newptr != USER_ADDR_NULL) {
		char in[4] = { 0 };

		if (req->newlen < 1 || req->newlen > sizeof(in) - 1) {
			return EINVAL;
		}
		if ((error = SYSCTL_IN(req, in, req->newlen)) != 0) {
			return error;
		}
		if (in[0] != '1' || (in[1] != '\0' && in[1] != '\n')) {
			return EINVAL;
		}
		if (!os_atomic_cmpxchg(&um_osser_busy, 0, 1, acquire)) {
			return EBUSY;
		}
		buf[0] = '\0';
		if (which == 0) {
			(void)OSSerialize_um_selftest(buf, sizeof(buf));
		} else {
			(void)OSSerialize_um_timing(buf, sizeof(buf));
		}
		buf[sizeof(buf) - 1] = '\0';
		printf("%s\n", buf);
		lck_mtx_lock(&um_osser_mtx);
		strlcpy(um_osser_res[which], buf, sizeof(um_osser_res[which]));
		lck_mtx_unlock(&um_osser_mtx);
		os_atomic_store(&um_osser_busy, 0, release);
	}
	lck_mtx_lock(&um_osser_mtx);
	strlcpy(buf, um_osser_res[which], sizeof(buf));
	lck_mtx_unlock(&um_osser_mtx);
	return SYSCTL_OUT(req, buf, strnlen(buf, sizeof(buf)) + 1);
}
static int
um_sysctl_osser_selftest SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return um_sysctl_osser(req, 0);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, osser_selftest, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, um_sysctl_osser_selftest, "A", "OSSerialize kalloc/kmem round-trip selftest: write 1 to run, read the last result");
static int
um_sysctl_osser_timing SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return um_sysctl_osser(req, 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, osser_timing, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, um_sysctl_osser_timing, "A", "OSSerialize growth timing (linear vs geometric): write 1 to run, read the last result");
#endif /* XNU_UM_TESTS */
extern uint32_t um_klazy_log;   /* um_pmap.c: countdown of foreign-enter log lines (diagnostics) */
SYSCTL_UINT(_machdep_um, OID_AUTO, klazy_log, CTLFLAG_RW | CTLFLAG_LOCKED, &um_klazy_log, 0, "log the next N klazy foreign enters");
/* vm-fault-kernel-chunks.patch: kernel_pmap grabs / identity pages per vm_fault grab site 1..7 */
extern uint64_t vm_um_fault_ident_st[8][2];
static int
um_sysctl_kchunk_fault SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = 0;
	for (int i = 1; i < 8 && n < (int)sizeof(buf); i++) {
		n += scnprintf(buf + n, sizeof(buf) - (size_t)n, "%s%d:%llu/%llu", i > 1 ? " " : "", i,
		    (unsigned long long)vm_um_fault_ident_st[i][0], (unsigned long long)vm_um_fault_ident_st[i][1]);
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, kchunk_fault, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_kchunk_fault, "A", "vm_fault kernel_pmap grabs/identity pages per site");
/* lazy kernel chunks (um_pmap.c): chunks mapped, pages installed / zapped, foreign pages put back, enters
   refused (live pages at another base), kfault re-installs, host op failures, installs needing a protect, emptied chunks made holes again */
extern uint64_t um_klz_st[9];
extern uint64_t um_cio_kretry;  /* um_pmap.c: copyio retries whose kernel side went away after the pre-touch */
static int
um_sysctl_klazy SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = scnprintf(buf, sizeof(buf), "chunks:%llu install:%llu zap:%llu relazy:%llu foreign:%llu refault:%llu "
	    "fail:%llu reprot:%llu holes:%llu ciokretry:%llu", um_klz_st[0], um_klz_st[1], um_klz_st[2], um_klz_st[3],
	    um_klz_st[4], um_klz_st[5], um_klz_st[6], um_klz_st[7], um_klz_st[8], um_cio_kretry);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, klazy, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_klazy, "A", "lazy kernel chunk counters");
#if XNU_UM_TESTS
/* um_refclr_diag=1 (um_pmap.c): callers that clear REF on mapped pages, "pc2/pc3:count" */
extern uint64_t um_refclr_pc[12][3];
/* um_w_timer_call.c, um_timer_gap / um_timer_old: pauses, timers lost, the same for long-term timers */
extern uint64_t um_timer_st[4];
static int
um_sysctl_timer_gap SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[96];
	int n = scnprintf(buf, sizeof(buf), "%llu %llu %llu %llu", um_timer_st[0], um_timer_st[1], um_timer_st[2], um_timer_st[3]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, timer_gap, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_timer_gap, "A", "timer test: pauses, timers lost, the same for long-term timers");
/* um_heapf.c: write N: a contiguous allocation of N pages (-N: lower half of guest RAM); read: the last result */
int um_hf_test_contig(uint32_t pages, bool low);
static int um_test_contig_last;
static int
um_sysctl_test_contig SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = um_test_contig_last, e = sysctl_handle_int(oidp, &v, 0, req);
	if (e != 0 || req->newptr == USER_ADDR_NULL) {
		return e;
	}
	if (v == 0 || v < -65536 || v > 65536) {
		return EINVAL;
	}
	um_test_contig_last = um_hf_test_contig((uint32_t)(v < 0 ? -v : v), v < 0);
	return 0;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, test_contig, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    0, 0, um_sysctl_test_contig, "I",
    "test: a contiguous allocation of N pages (-N: lower half of RAM); reads the last kern_return_t");

/* write "PID MS OLD": a kernel thread holds PID's task lock for MS ms while a walk of all tasks runs (um_tasks_test,
 * um_hosted.c). Read: the last walk, and how many ended tasks still have references now */
kern_return_t um_tasks_test(task_t t, uint32_t ms, bool old, uint64_t out[4]);
extern task_t proc_task(proc_t);
extern int terminated_tasks_count;
static char um_test_tasks_res[96];
static uint32_t um_test_tasks_busy;
static int
um_sysctl_test_tasks SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	uint64_t v[3] = { }, out[4] = { };
	int n = 0;

	if (req->newptr != USER_ADDR_NULL) {
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		const size_t len = MIN(req->newlen, sizeof(buf) - 1);
		int e = SYSCTL_IN(req, buf, len);
		if (e != 0) {
			return e;
		}
		buf[len] = '\0';
		for (const char *c = buf; *c != '\0' && n < 3; n++) {
			while (*c == ' ') {
				c++;
			}
			if (*c < '0' || *c > '9') {
				break;
			}
			for (; *c >= '0' && *c <= '9'; c++) {
				v[n] = v[n] * 10 + (uint64_t)(*c - '0');
			}
		}
		if (n < 2 || v[0] > INT32_MAX || v[1] == 0 || v[1] > 60000) {
			return EINVAL;
		}
		proc_t p = proc_find((int)v[0]);
		if (p == PROC_NULL) {
			return ESRCH;
		}
		task_t t = proc_task(p);
		if (t != TASK_NULL) {
			task_reference(t);
		}
		proc_rele(p);
		if (t == TASK_NULL) {
			return ESRCH;
		}
		if (!os_atomic_cmpxchg(&um_test_tasks_busy, 0, 1, acquire)) {
			task_deallocate(t);
			return EBUSY;
		}
		const kern_return_t kr = um_tasks_test(t, (uint32_t)v[1], v[2] != 0, out);
		task_deallocate(t);
		if (kr == KERN_SUCCESS) {
			snprintf(um_test_tasks_res, sizeof(um_test_tasks_res), "%s take_us %llu walk_us %llu tasks %llu tries %llu",
			    v[2] != 0 ? "old" : "new", out[0] / 1000, out[1] / 1000, out[2], out[3]);
		}
		os_atomic_store(&um_test_tasks_busy, 0, release);
		if (kr != KERN_SUCCESS) {
			return ENOMEM;
		}
	}
	snprintf(buf, sizeof(buf), "%s terminated_now %d", um_test_tasks_res[0] != '\0' ? um_test_tasks_res : "none",
	    os_atomic_load(&terminated_tasks_count, relaxed));
	return SYSCTL_OUT(req, buf, strnlen(buf, sizeof(buf)) + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, test_tasks, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    0, 0, um_sysctl_test_tasks, "A",
    "test: write \"PID MS OLD\": PID's task lock is held for MS ms during a walk of all tasks; reads the last walk");
#endif /* XNU_UM_TESTS */
extern uint64_t um_reflazy_skipped;     /* um_pmap.c: NOFLUSH REF clears skipped while memory is plentiful */
static int
um_sysctl_refclr SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[640];
	int n = 0;
	buf[0] = 0;
	n = scnprintf(buf, sizeof(buf), "skipped:%llu", um_reflazy_skipped);
#if XNU_UM_TESTS
	for (int i = 0; i < 12 && um_refclr_pc[i][2] != 0 && n < (int)sizeof(buf) - 64; i++) {
		n += scnprintf(buf + n, sizeof(buf) - (size_t)n, " %llx/%llx:%llu", um_refclr_pc[i][0],
		    um_refclr_pc[i][1], um_refclr_pc[i][2]);
	}
#endif /* XNU_UM_TESTS */
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, refclr, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_refclr, "A", "skipped NOFLUSH REF clears; REF clears on mapped pages by caller (test builds, um_refclr_diag=1)");
/* user faults resolved without vm_fault (um_pmap.c um_fast_fault), by cause */
extern uint64_t um_ff_st[4];
extern uint64_t um_add_st[3];
static int
um_sysctl_fastfault SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = scnprintf(buf, sizeof(buf), "ref:%llu mod:%llu resend:%llu nested:%llu add_ops:%llu add_spurious:%llu "
	    "add_resent:%llu", um_ff_st[0], um_ff_st[1], um_ff_st[2], um_ff_st[3], um_add_st[0], um_add_st[1], um_add_st[2]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fastfault, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_fastfault, "A", "fast user faults: REF clear, MOD clear, host mirror behind, lazy nested");
/*
 * Censuses that walk whole queues or tables under a VM or pmap lock. "sysctl -a" reads every node, so a read
 * never starts one: root writes anything to take a census (that call returns it), a read returns the last one.
 */
struct um_census_node {
	int    (*fn)(char *buf, size_t len);
	char    *last;                  /* um_census_mtx; UM_CENSUS_SZ bytes, NULL until the first census */
	uint32_t busy;
};
#define UM_CENSUS_SZ 8192ul
static LCK_GRP_DECLARE(um_census_grp, "um_census");
static LCK_MTX_DECLARE(um_census_mtx, &um_census_grp);
static int
um_sysctl_census SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	struct um_census_node *c = arg1;
	int err;

	if (req->newptr != USER_ADDR_NULL) {
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (__atomic_exchange_n(&c->busy, 1, __ATOMIC_ACQUIRE) != 0) {
			return EBUSY;
		}
		char *buf = kalloc_data(UM_CENSUS_SZ, Z_WAITOK | Z_ZERO), *old = NULL;
		if (buf != NULL) {
			(void)c->fn(buf, UM_CENSUS_SZ);
			lck_mtx_lock(&um_census_mtx);
			old = c->last;
			c->last = buf;
			lck_mtx_unlock(&um_census_mtx);
		}
		__atomic_store_n(&c->busy, 0, __ATOMIC_RELEASE);
		if (buf == NULL) {
			return ENOMEM;
		}
		if (old != NULL) {
			kfree_data(old, UM_CENSUS_SZ);
		}
	}
	lck_mtx_lock(&um_census_mtx);
	const char *s = c->last != NULL ? c->last : "not run (root: write any value)";
	err = SYSCTL_OUT(req, s, strnlen(s, UM_CENSUS_SZ - 1) + 1);
	lck_mtx_unlock(&um_census_mtx);
	return err;
}
/* um_dax.c um_pagecensus: queued pages by queue x owner class, top vnodes */
int um_pagecensus(char *buf, size_t len);
static struct um_census_node um_pagecensus_node = { .fn = um_pagecensus };
SYSCTL_PROC(_machdep_um, OID_AUTO, pagecensus, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    &um_pagecensus_node, 0, um_sysctl_census, "A", "root write takes it, read shows the last: queued pages by queue (active inactive anon throttled spec) x owner class, top vnodes");
/* um_dax.c: DAX pv-head chunk occupancy by 64-page sub-chunk */
int um_dax_pvocc(char *buf, size_t len);
static int
um_sysctl_daxpv SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = um_dax_pvocc(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, daxpv, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_daxpv, "A", "DAX pv-head chunks, live 64-head sub-chunks, their bytes and the chunk directory bytes");
/* um_native.c: native anonymous window state and counters */
int um_native_report(char *buf, size_t len, bool addrs);
static int
um_sysctl_native SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[1024];
	int n = um_native_report(buf, sizeof(buf), kauth_cred_issuser(kauth_cred_get()));
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, native, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_native, "A", "native anon: state, window, alloc/free, grants, fills, ranges, balloon");
/* um_pmap.c: radix-table census of every task pmap and nested subord (walks them all: only on a write) */
int um_ptcensus(char *buf, size_t len);
static struct um_census_node um_ptcensus_node = { .fn = um_ptcensus };
SYSCTL_PROC(_machdep_um, OID_AUTO, ptcensus, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    &um_ptcensus_node, 0, um_sysctl_census, "A", "root write takes it, read shows the last: radix tables of all task pmaps and subords: leaf tables by content (DAX/RAM/mixed), occupancy");
/* um_native.c: fresh private anonymous RW entries at vm_map_enter by VM tag and size class (for sizing the native window's grants) */
int um_anon_census_report(char *buf, size_t len);
static int
um_sysctl_anoncensus SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t sz = 8192;
	char *buf = kalloc_data(sz, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	int n = um_anon_census_report(buf, sz);
	int err = SYSCTL_OUT(req, buf, (size_t)n + 1);
	kfree_data(buf, sz);
	return err;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, anoncensus, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_anoncensus, "A", "fresh private anon RW entries: tag/class(<64K,<1M,<4M,<16M,16M+):entries:KiB");
/* um_debug.c: one task's suspend state and threads (to debug a hang of `sample`). Write the pid to taskdump_pid,
   then read taskdump. Root only (both). */
int um_debug_task_report(task_t task, char *buf, size_t len);
extern task_t proc_task(proc_t);
static int um_taskdump_pid = -1;
SYSCTL_INT(_machdep_um, OID_AUTO, taskdump_pid, CTLFLAG_RW | CTLFLAG_LOCKED, &um_taskdump_pid, 0,
    "pid that machdep.um.taskdump reports");
static int
um_sysctl_taskdump SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t sz = 16384;
	int n, err;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	proc_t p = proc_find(um_taskdump_pid);
	if (p == PROC_NULL) {
		return ESRCH;
	}
	task_t task = proc_task(p);
	if (task == TASK_NULL) {
		proc_rele(p);
		return ESRCH;
	}
	task_reference(task);
	proc_rele(p);
	char *buf = kalloc_data(sz, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		task_deallocate(task);
		return ENOMEM;
	}
	n = um_debug_task_report(task, buf, sz);
	task_deallocate(task);
	err = SYSCTL_OUT(req, buf, (size_t)n + 1);
	kfree_data(buf, sz);
	return err;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, taskdump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_taskdump, "A", "task of machdep.um.taskdump_pid: suspend counts and suspenders, threads (state, counts, wait event, kernel bt)");
/* um_pmap.c um_reserve: pmap pool levels and refills */
extern uint64_t um_pool_st[4], um_pool_trim_st[2];
void um_pool_levels(uint32_t out[4]);
static int
um_sysctl_pool SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[200];
	uint32_t lv[4];
	um_pool_levels(lv);
	int n = scnprintf(buf, sizeof(buf), "tables:%u pv:%u refill:%llu sync:%llu qlocked:%llu fail:%llu "
	    "tblpages:%u pvpages:%u trimmed:%llu/%llu", lv[0], lv[1], um_pool_st[0], um_pool_st[1], um_pool_st[2], um_pool_st[3], lv[2],
	    lv[3], um_pool_trim_st[0], um_pool_trim_st[1]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, pool, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_pool, "A", "pmap pools: free tables, free pv entries, refill/sync/queue-locked/failed grabs");
/* one-pass fault-around (um_faultaround.c, vm-fault-around-onepass.patch) */
extern uint64_t um_fa_st[3];
extern uint64_t vm_um_fa_skip[6];       /* vm_fault.c vm_fault_um_around */
static int
um_sysctl_fa SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[224];
	int n = scnprintf(buf, sizeof(buf), "onepass:%llu entered:%llu fallback:%llu skip_absent:%llu skip_busy:%llu "
	    "skip_tainted:%llu skip_novalid:%llu skip_mapped:%llu skip_enter:%llu", um_fa_st[0], um_fa_st[1], um_fa_st[2],
	    vm_um_fa_skip[0], vm_um_fa_skip[1], vm_um_fa_skip[2], vm_um_fa_skip[3], vm_um_fa_skip[4], vm_um_fa_skip[5]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fa, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_fa, "A", "fault-around: one-pass calls, pages entered in one pass, ranges left to vm_fault()");
extern uint64_t um_tsc_hz;
/* lockless copyio (um_pmap.c um_pmap_user_access_fast) */
void um_cio_stats(uint64_t out[6]);
extern uint64_t um_cio_bounce_st[2];    /* um_copyio.c: pageable kernel side copied through a bounce buffer */
extern uint64_t um_cio_ef_st[6];        /* um_copyio.c: fault retry rounds and EFAULT causes */
static int
um_sysctl_ciofast SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[320];
	uint64_t st[6];
	um_cio_stats(st);
	int n = scnprintf(buf, sizeof(buf), "fast:%llu kside:%llu nest:%llu pte:%llu refmod:%llu waits:%llu bounce:%llu "
	    "bounce_nofault:%llu retry2:%llu retry_long:%llu ef_nofault:%llu ef_vmfault:%llu ef_abort:%llu kretry2:%llu",
	    st[0], st[1], st[2], st[3], st[4], st[5], um_cio_bounce_st[0], um_cio_bounce_st[1],
	    um_cio_ef_st[3], um_cio_ef_st[0], um_cio_ef_st[1], um_cio_ef_st[2], um_cio_ef_st[4],
	    um_cio_ef_st[5]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, ciofast, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_ciofast, "A", "copyio: fast, slow (kside nest pte refmod), quiesce waits, bounce copies");
/* user anonymous chunks (vm-user-chunks.patch: vm_fault.c, vm_resident.c) */
extern uint64_t vm_um_uc_fault_st[8];
extern uint64_t vm_um_uc_st_runs, vm_um_uc_st_adjacent, vm_um_uc_st_norun, vm_um_uc_st_lowmem, vm_um_uc_st_near_hit,
    vm_um_uc_st_near_miss, vm_um_uc_st_zfall;
static int
um_sysctl_uchunk SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[400];
	int n = scnprintf(buf, sizeof(buf), "eligible:%llu filled:%llu extra:%llu zeroed:%llu entered:%llu "
	    "near_tried:%llu near_given:%llu runs:%llu adjacent:%llu norun:%llu lowmem:%llu near_hit:%llu near_miss:%llu "
	    "zfall:%llu scatter:%llu",
	    vm_um_uc_fault_st[0], vm_um_uc_fault_st[1], vm_um_uc_fault_st[2], vm_um_uc_fault_st[3], vm_um_uc_fault_st[4],
	    vm_um_uc_fault_st[5], vm_um_uc_fault_st[6], vm_um_uc_st_runs, vm_um_uc_st_adjacent, vm_um_uc_st_norun,
	    vm_um_uc_st_lowmem, vm_um_uc_st_near_hit, vm_um_uc_st_near_miss, vm_um_uc_st_zfall,
	    vm_um_uc_fault_st[7]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, uchunk, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_uchunk, "A", "user anonymous chunk counters");
/* run-ahead window fills (vm_fault.c vm_um_uchunk_ahead, boot-arg um_uc_ahead) */
extern uint64_t vm_um_uc_ahead_st[4];
static int
um_sysctl_uc_ahead SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	int n = scnprintf(buf, sizeof(buf), "tried:%llu windows:%llu stop_present:%llu stop_nochunk:%llu",
	    vm_um_uc_ahead_st[0], vm_um_uc_ahead_st[1], vm_um_uc_ahead_st[2], vm_um_uc_ahead_st[3]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, uc_ahead, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_uc_ahead, "A", "run-ahead window fills: tried, filled, stopped (present, no chunk)");
/* um_pmap_lock per-site counters (um_pmap.c um_pmap_lockstat); writing machdep.um.pmlock_reset clears them */
extern int um_pmap_lockstat(char *buf, size_t sz, bool reset);
static int
um_sysctl_pmlock SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	size_t sz = 8192;
	int err;
	bool reset = arg1 != NULL;
	if (reset && req->newptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, "", 1);
	}
	if (reset && (err = kauth_cred_issuser(kauth_cred_get()) ? 0 : EPERM) != 0) {
		return err;
	}
	char *buf = kalloc_data(sz, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	int n = um_pmap_lockstat(buf, sz, reset);
	err = reset ? 0 : SYSCTL_OUT(req, buf, (size_t)n + 1);
	kfree_data(buf, sz);
	return err;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, pmlock, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, um_sysctl_pmlock, "A", "um_pmap_lock per-site line:acq/cont/spin_us/hold_us/maxhold_us");
SYSCTL_PROC(_machdep_um, OID_AUTO, pmlock_reset, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)1, 0, um_sysctl_pmlock, "A", "write anything: clear machdep.um.pmlock");
/* slide window (um_slide.c) */
extern uint64_t um_slide_st_runs, um_slide_st_fallback, um_slide_st_pages, um_slide_st_inuse;
SYSCTL_QUAD(_machdep_um, OID_AUTO, slide_runs, CTLFLAG_RD | CTLFLAG_LOCKED, &um_slide_st_runs, "slide pagers given a window run");
SYSCTL_QUAD(_machdep_um, OID_AUTO, slide_fallback, CTLFLAG_RD | CTLFLAG_LOCKED, &um_slide_st_fallback, "slide pagers on the stock path");
SYSCTL_QUAD(_machdep_um, OID_AUTO, slide_pages, CTLFLAG_RD | CTLFLAG_LOCKED, &um_slide_st_pages, "pages slid into the window");
SYSCTL_QUAD(_machdep_um, OID_AUTO, slide_inuse, CTLFLAG_RD | CTLFLAG_LOCKED, &um_slide_st_inuse, "window pages allocated to pagers");
extern uint64_t um_slide_st_discarded, um_slide_st_kept;
SYSCTL_QUAD(_machdep_um, OID_AUTO, slide_discarded, CTLFLAG_RD | CTLFLAG_LOCKED, &um_slide_st_discarded,
    "pages of freed window runs given back to the host (phys_discard)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, slide_kept, CTLFLAG_RD | CTLFLAG_LOCKED, &um_slide_st_kept,
    "pages of freed window runs whose host copies stay (host refused phys_discard)");
/* shared slid runs (um_slide.c): hit, miss, commit, commit failed, host answer rejected, no key,
   executable mapping (not looked up) */
extern uint64_t um_slide_sh_st[7];
static int
um_sysctl_slide_share SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	int n = scnprintf(buf, sizeof(buf),
	    "hit:%llu miss:%llu commit:%llu commitfail:%llu rejected:%llu nokey:%llu exec:%llu",
	    um_slide_sh_st[0], um_slide_sh_st[1], um_slide_sh_st[2], um_slide_sh_st[3], um_slide_sh_st[4], um_slide_sh_st[5],
	    um_slide_sh_st[6]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, slide_share, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_slide_share, "A", "shared slid runs");
/* the no-key lookups by reason (um_slide_key.h UM_SLIDE_NOKEY_*) */
extern uint64_t um_slide_nokey_st[5];
static int
um_sysctl_slide_nokey SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[128];
	int n = scnprintf(buf, sizeof(buf), "noop:%llu novnode:%llu getfail:%llu readfail:%llu zerouuid:%llu",
	    um_slide_nokey_st[0], um_slide_nokey_st[1], um_slide_nokey_st[2], um_slide_nokey_st[3], um_slide_nokey_st[4]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, slide_nokey, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_slide_nokey, "A", "shared slid runs: lookups without a key, by reason");
/* slide-window pager pages (um_slide.c um_srp_note_page): slid in the guest / host-slid (hit), count and ns */
extern uint64_t um_srp_pg_st[4];
static int
um_sysctl_srp_page_ns SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[128];
	int n = scnprintf(buf, sizeof(buf), "slid:%llu/%lluns hit:%llu/%lluns",
	    um_srp_pg_st[0], um_srp_pg_st[1], um_srp_pg_st[2], um_srp_pg_st[3]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, srp_page_ns, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_srp_page_ns, "A", "slide-window pager pages: slid / host-slid, count and ns");
/* their source cache pages: DAX-backed / guest RAM per path; hit pages not shared after the stock check */
extern uint64_t um_srp_src_st[4], um_srp_fb_st[2];
static int
um_sysctl_srp_src SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	int n = scnprintf(buf, sizeof(buf), "slid_src dax:%llu ram:%llu hit_src dax:%llu ram:%llu fallback:%llu fbfail:%llu",
	    um_srp_src_st[0], um_srp_src_st[1], um_srp_src_st[2], um_srp_src_st[3], um_srp_fb_st[0], um_srp_fb_st[1]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, srp_src, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_srp_src, "A", "slide-window pager source pages (DAX / RAM) and hit fallbacks");
/* um_intr.c um_pal_hlt: idle halts, interrupts taken in the halt window, halts entered runnable */
extern uint64_t um_hlt_st[13];
extern int um_hlt_mode_get(void);
static int
um_sysctl_hltidle SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[320];
	int n = scnprintf(buf, sizeof(buf), "fix:%d halts:%llu irq_on_enable:%llu irq_before_idle:%llu runnable:%llu "
	    "rn_ge1ms:%llu rn_ge100ms:%llu rn_ge1s:%llu rn_ns:%llu rn_max_ns:%llu wakes:%llu skipped:%llu halt_ns:%llu "
	    "spurious:%llu", um_hlt_mode_get(), um_hlt_st[0], um_hlt_st[1], um_hlt_st[2], um_hlt_st[3], um_hlt_st[4],
	    um_hlt_st[5], um_hlt_st[6], um_hlt_st[7], um_hlt_st[8], um_hlt_st[9], um_hlt_st[10], um_hlt_st[11],
	    um_hlt_st[12]);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, hltidle, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_hltidle, "A", "idle halts: interrupts in the halt window, halts entered with work");
/* free-page reporting (um_freerep.c): cumulative counters */
extern uint32_t um_freerep_active;
extern uint64_t um_freerep_sweeps, um_freerep_grabbed, um_freerep_pages, um_freerep_runs, um_freerep_errors,
    um_freerep_ns, um_freerep_held_max, um_freerep_skipped_floor;
extern uint32_t um_freerep_secs(void);
extern uint32_t um_freerep_chunk(void);
static int
um_sysctl_freerep SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[320];
	int n = scnprintf(buf, sizeof(buf), "active:%u secs:%u chunk:%u sweeps:%llu grabbed:%llu pages:%llu runs:%llu "
	    "errors:%llu ns:%llu held_max:%llu skipped_floor:%llu", um_freerep_active,
	    um_freerep_secs(), um_freerep_chunk(), um_freerep_sweeps, um_freerep_grabbed, um_freerep_pages,
	    um_freerep_runs, um_freerep_errors, um_freerep_ns, um_freerep_held_max,
	    um_freerep_skipped_floor);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, freerep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, um_sysctl_freerep, "A", "free-page reporting: sweeps, pages handed back, host runs, errors");
/* DAX (um_dax.c): machdep.um.dax_* counters, cumulative */
extern uint64_t um_dax_st_pagers, um_dax_st_maps, um_dax_st_sr, um_dax_st_pages, um_dax_st_validated,
    um_dax_st_sidt, um_dax_st_eof, um_dax_st_trunc, um_dax_st_sigbus, um_dax_st_fallback, um_dax_st_zap,
    um_dax_st_pvfree;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_pagers, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_pagers, "DAX pagers created");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_maps, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_maps, "mmap/exec mappings via DAX");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_sr, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_sr, "shared-region mappings via DAX");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_pages, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_pages, "pages populated from the window");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_validated, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_validated, "pages code-signature validated");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_sidt, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_sidt, "pages copied to RAM for the sidt rewrite");
extern uint64_t um_dax_st_sidt_left, um_dax_st_sidt_left_code;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_sidt_left, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_sidt_left, "fills of pages with the sidt pattern and no passed signature check: as in the file");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_sidt_left_code, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_sidt_left_code, "of the first 64 of those pages, the ones that were entered executable");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_eof, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_eof, "faults past EOF");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_trunc, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_trunc, "shrinking-truncate zaps of DAX-mapped files");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_sigbus, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_sigbus, "host SIGBUS on a DAX page turned into a task exception");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_fallback, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_fallback, "eligible mappings that fell back to UBC");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_zap, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_zap, "whole-file zaps (first host mutation: extent mapped again)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_pvfree, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_pvfree, "DAX pv chunks freed (last overlapping extent gone)");
extern uint64_t um_dax_st_relshared, um_dax_st_grow[5];
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_grow_ok, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_grow[0], "a pager followed its file past the page end it was made with");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_grow_ext, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_grow[1], "extents added to pagers for that");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_grow_code, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_grow[2], "not followed: signed, may be code, or a replaced pager");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_grow_host, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_grow[3], "not followed: no room on the host");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_grow_late, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_grow[4], "faults inside the EOF whose bytes did not reach the host in time");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_relshared, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_relshared, "pages unmapped by the release of a pager whose host extent another pager keeps (they fault in again)");
extern uint64_t um_dax_st_relmapped, um_dax_st_relbusy, um_dax_st_nohead, um_dax_st_destroy_busy;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_destroy_busy, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_destroy_busy, "DAX pagers destroyed while their object had other references");
extern uint32_t um_nest_around_pages;
SYSCTL_UINT(_machdep_um, OID_AUTO, nest_around, CTLFLAG_RD | CTLFLAG_LOCKED, &um_nest_around_pages, 0, "lazy nested fault-around window in use, pages");
extern uint64_t um_chwire_absent;
SYSCTL_QUAD(_machdep_um, OID_AUTO, chwire_absent, CTLFLAG_RD | CTLFLAG_LOCKED, &um_chwire_absent, "pages unwired whose mapping was already gone (pmap_change_wiring)");
extern uint64_t um_dax_st_fill_novp, um_dax_st_fill_noblob;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_fill_novp, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_fill_novp, "DAX pages filled without a live vnode (unvalidated)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_fill_noblob, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_fill_noblob, "DAX pages filled from a vnode without a code signature (unvalidated)");
extern uint64_t um_dax_st_fill_nohash, um_dax_st_fill_nohash_cov, um_dax_st_cs_reset[5], um_srp_fill_pages, um_srp_fill_raced;      /* um_dax.c */
extern uint64_t um_fmap_st[6], um_fmap_ft[7], um_fmap_fill_max;
static int
um_sysctl_fmap SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char b[640];
	uint64_t ns, sum;

	absolutetime_to_nanoseconds(um_fmap_fill_max, &ns);
	absolutetime_to_nanoseconds(um_fmap_ft[4], &sum);
	snprintf(b, sizeof(b), "ahead %llu unsigned %llu blocks16k %llu notgood %llu cpunumber %llu unchecked %llu longest %llu us "
	    "notresident %llu looks %llu noanswer %llu fills %llu time %llu us processor %llu us slow %llu",
	    um_fmap_st[0], um_fmap_st[1], um_fmap_st[2], um_fmap_st[3], um_fmap_st[4], um_fmap_st[5], ns / 1000,
	    um_fmap_ft[0], um_fmap_ft[1], um_fmap_ft[2], um_fmap_ft[3], sum / 1000, um_fmap_ft[5] / 1000, um_fmap_ft[6]);
	return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fmap, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, um_sysctl_fmap, "A",
    "um_fmap: pages checked ahead of their first touch");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_fill_nohash, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_fill_nohash, "DAX fills from a signed vnode where cs_validate_page found no hash (unvalidated)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_fill_nohash_covered, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_fill_nohash_cov, "of those, pages inside a blob's range (outside: other slices, past codeLimit)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_cs_reset_uplwire, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_cs_reset[0], "stock cs_validated resets of private pages: upl commit, IO wire, clear dirty");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_cs_reset_upl, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_cs_reset[1], "stock cs_validated resets of private pages: upl commit");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_cs_reset_uiomove, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_cs_reset[2], "stock cs_validated resets of private pages: memory_object_control_uiomove");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_cs_reset_csclear, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_cs_reset[3], "stock cs_validated resets of private pages: vm_fault_cs_clear");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_cs_reset_dax, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_cs_reset[4], "of the resets above, DAX window pages");
SYSCTL_QUAD(_machdep_um, OID_AUTO, srp_fill_pages, CTLFLAG_RD | CTLFLAG_LOCKED, &um_srp_fill_pages, "slide-window pages made with their cs bits in one lock hold");
SYSCTL_QUAD(_machdep_um, OID_AUTO, srp_fill_raced, CTLFLAG_RD | CTLFLAG_LOCKED, &um_srp_fill_raced, "slide-window fills that found the page already entered");
extern uint64_t um_cs16k_blocks, um_cs16k_bad, um_cs16k_refused, um_cs16k_single, um_cs_blob_ealready;  /* ubc_subr.c */
extern uint64_t um_cs16k_sidt_skipped;          /* um_dax.c */
extern uint64_t um_cs_free_gen;                 /* ubc_subr.c */
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs_free_gen, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs_free_gen, "times a file's signature records were freed (um_cs16k=1)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs16k_sidt_skipped, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs16k_sidt_skipped, "pages of 16 KiB signature records that match the SIDT pattern and are not rewritten");
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs16k_blocks, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs16k_blocks, "16 KiB signature blocks hashed (um_cs16k=1), once for each page filled");
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs16k_bad, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs16k_bad, "of those, the hash differs");
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs16k_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs16k_refused, "pages refused: their 16 KiB block is not wholly in the file window");
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs16k_single, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs16k_single, "pages of 16 KiB blocks refused because the caller has a single page");
SYSCTL_QUAD(_machdep_um, OID_AUTO, cs_blob_ealready, CTLFLAG_RD | CTLFLAG_LOCKED, &um_cs_blob_ealready, "signature records refused because of another record of the same file (EALREADY)");
extern uint64_t um_lkmix_mixed;                 /* um_intr.c */
extern uint64_t um_q_mapdrop;                   /* um_pmap.c */
SYSCTL_QUAD(_machdep_um, OID_AUTO, q_mapdrop, CTLFLAG_RD | CTLFLAG_LOCKED, &um_q_mapdrop, "unsent host maps dropped because an unmap of the same range followed");
SYSCTL_QUAD(_machdep_um, OID_AUTO, lkmix_mixed, CTLFLAG_RD | CTLFLAG_LOCKED, &um_lkmix_mixed, "spin locks seen taken with interrupts both enabled and masked");
extern uint64_t um_dax_st_alias, um_dax_st_alias_own;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_alias, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_alias, "new DAX mappings that use another vnode's pager of the same host extent");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_alias_own, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_alias_own, "same-extent pagers kept apart (only the new vnode is signed)");
extern uint64_t um_dax_st_alias_ask, um_dax_st_alias_noans;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_alias_ask, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_alias_ask, "new DAX pagers that asked the host for the file's extent of the other size (signed: file pages, unsigned: window slots)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_alias_noans, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_alias_noans, "of these: the host had no room to answer, the file is mapped from the page cache");
extern uint64_t um_ledger_st[4];        /* um_pmap.c */
SYSCTL_QUAD(_machdep_um, OID_AUTO, ledger_cat, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ledger_st[0], "user leaf ledger category changes (internal/external/reusable credits and debits)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, ledger_cmp, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ledger_st[1], "compressed-marker ledger changes");
SYSCTL_QUAD(_machdep_um, OID_AUTO, ledger_reusable, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ledger_st[2], "mappings moved by SET/CLEAR_REUSABLE");
extern uint64_t um_dax_st_push_refused, um_dax_st_push_again, um_dax_st_wr_older;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_push_again, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_push_again, "pushes repeated because a writable mapping came and went meanwhile");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_push_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_push_refused, "mappings that got the page cache because the push failed or a writable mapping came during it");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_wr_older, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_wr_older, "shared mappings that may write, made while a host view of the file was mapped");
extern uint64_t um_dax_st_map_novref, um_dax_st_race_short, um_dax_st_race_repl, um_dax_st_freed;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_race_short, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_race_short, "first mappings that met another thread's new pager made for a shorter file");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_race_repl, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_race_repl, "of those, the shorter pager was replaced at once after repeated losses");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_freed, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_freed, "DAX pagers freed, extent given back (dax_pagers - dax_freed = live)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_map_novref, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_map_novref, "first DAX mappings without the vnode usecount (vnode going away)");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_relmapped, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_relmapped, "pages still mapped when their extent went back to the host");
extern uint32_t um_ip_on, um_ip_ring, um_kb_places(void);
SYSCTL_UINT(_machdep_um, OID_AUTO, ip_on, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_on, 0, "in-process mode is on");
SYSCTL_UINT(_machdep_um, OID_AUTO, ip_ring, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_ring, 0,
    "address spaces of the ring engine made while the in-process mode was on");
#if XNU_UM_TESTS
extern uint32_t um_ip_reuse;
extern uint64_t um_ip_fresh_n[2], um_ip_pre_st[2];
SYSCTL_UINT(_machdep_um, OID_AUTO, ipreuse, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_reuse, 0, "in-process mode: finished host processes are cleaned and used again");
SYSCTL_QUAD(_machdep_um, OID_AUTO, ipreuse_same, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_fresh_n[0], "execs with their parent's credentials");
SYSCTL_QUAD(_machdep_um, OID_AUTO, ipreuse_fresh, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_fresh_n[1], "execs with other credentials: a host process of their own");
SYSCTL_QUAD(_machdep_um, OID_AUTO, ippre_kept, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_pre_st[0], "set-id execs whose prepared host process was new");
SYSCTL_QUAD(_machdep_um, OID_AUTO, ippre_replaced, CTLFLAG_RD | CTLFLAG_LOCKED, &um_ip_pre_st[1], "set-id execs whose prepared host process was replaced");
#endif
static int
um_sysctl_kb_places SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t n = um_kb_places();
	return SYSCTL_OUT(req, &n, sizeof(n));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, kb_places, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, um_sysctl_kb_places, "IU",
    "places that threads of in-process programs hold now");
extern uint64_t um_hf_st[6];            /* um_heapf.c */
SYSCTL_OPAQUE(_machdep_um, OID_AUTO, heapf, CTLFLAG_RD | CTLFLAG_LOCKED, um_hf_st, sizeof(um_hf_st), "Q",
    "heap file: pages in, pages out, frames emptied, calls for that, host short of memory, waits for it");
extern uint64_t um_daxrel_st;
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_relheld, CTLFLAG_RD | CTLFLAG_LOCKED, &um_daxrel_st, "extent releases whose scan ended with the pmap lock held");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_relbusy, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_relbusy, "pv chunks kept at release: a mapping still in them");
SYSCTL_QUAD(_machdep_um, OID_AUTO, dax_nohead, CTLFLAG_RD | CTLFLAG_LOCKED, &um_dax_st_nohead, "window pages entered without pv heads");

/*
 * machdep.um.schedlat: run-queue latency at dispatch (thread_setrun to dispatch, um_w_pmCPU.c),
 * "user n:N avg_us:A <5us:N <10us:N ... >=5ms:N kernel ..." for user-task and kernel_task threads.
 */
#define UM_SCHEDLAT_B 10
extern uint64_t um_schedlat[2][UM_SCHEDLAT_B + 2], um_schedlat_bogus;

static int
um_sysctl_schedlat SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const char *const bn[UM_SCHEDLAT_B] = { "<5us", "<10us", "<25us", "<50us", "<100us", "<250us", "<500us",
		                                       "<1ms", "<5ms", ">=5ms" };
	char buf[512];
	size_t n = 0;

	for (int k = 0; k < 2; k++) {
		uint64_t c = um_schedlat[k][UM_SCHEDLAT_B];

		n += (size_t)scnprintf(buf + n, sizeof(buf) - n, "%s%s n:%llu avg_us:%llu", k ? " " : "",
		    k ? "kernel" : "user", c, c ? um_schedlat[k][UM_SCHEDLAT_B + 1] / c / 1000 : 0);
		for (int b = 0; b < UM_SCHEDLAT_B; b++) {
			n += (size_t)scnprintf(buf + n, sizeof(buf) - n, " %s:%llu", bn[b], um_schedlat[k][b]);
		}
	}
	n += (size_t)scnprintf(buf + n, sizeof(buf) - n, " bogus(>=10s):%llu", um_schedlat_bogus);
	return SYSCTL_OUT(req, buf, n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, schedlat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_schedlat, "A", "run-queue latency at dispatch (setrun to dispatch) by user / kernel task");
#endif /* DEVELOPMENT || DEBUG */

/* pages marked in error that a write request met (vm_object_upl_request, vm_pageout.c) */
extern uint64_t vm_um_upl_err[6];

static int
um_sysctl_upl_err SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	size_t n = (size_t)scnprintf(buf, sizeof(buf), "freed:%llu kept: internal:%llu wired:%llu dirty:%llu laundry:%llu other:%llu",
	    vm_um_upl_err[0], vm_um_upl_err[1], vm_um_upl_err[2], vm_um_upl_err[3], vm_um_upl_err[4], vm_um_upl_err[5]);

	return SYSCTL_OUT(req, buf, n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, upl_err, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_upl_err, "A", "pages marked in error met by a write: freed first, or left as stock, by reason");

/*
 * kern.osbuildconfig: "release" by default (boot-arg um_osbuildconfig=development reports the kernel's own value).
 * userland picks build-config-specific files from it: kernelmanagerd loads SystemKernelExtensions.kc.<config> for
 * anything but "release", and an exported macOS root only has the release KCs. The OID (bsd/kern/kern_sysctl.c) is
 * __security_const_late, so its string pointer is switched before lockdown; osbuild_config itself is const.
 */
#include <kern/startup.h>
#include <pexpert/pexpert.h>
extern struct sysctl_oid sysctl__kern_osbuildconfig;

static char um_osbuildconfig[16] = "release";

static void
um_osbuildconfig_init(void)
{
	char ba[16];

	if (PE_parse_boot_argn("um_osbuildconfig", ba, sizeof(ba)) && strcmp(ba, "development") == 0) {
		return;
	}
	sysctl__kern_osbuildconfig.oid_arg1 = um_osbuildconfig;
}
STARTUP(TUNABLES, STARTUP_RANK_LAST, um_osbuildconfig_init);
