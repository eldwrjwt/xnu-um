/*
 * xnu-um x86_64: fault breakdown for one watched process (P-PERF16, app-launch faults; DEVELOPMENT kernels only).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 *   machdep.um.fwatch      (write NAME) count the faults of processes whose p_comm is NAME (empty: off); a write
 *                          clears the counters. (read) the name.
 *   machdep.um.fwstat      (read) the counts since the last write:
 *                          "fast:N utrap:N utrap_us:N fa_pages:N" then "SRC.LOC.TYPE:N" for every non-zero cell.
 *     SRC  u = user-mode fault (user_trap), k = kernel-mode (copyio, kernel_trap, the old fault-around path).
 *     LOC  what backs the address (vm_fault.c vm_fault_um_loc): kmap, anon, vnode, dax, slide (shared-region
 *          pager), dyld (dyld pager), other; sr_ prefix inside the shared region submap.
 *     TYPE hit (page resident, mapping only), zf (zero fill), cow, pagein (pager data_request), cmp (compressor),
 *          other, fail (kr != KERN_SUCCESS).
 *   fast = user faults resolved without vm_fault (um_fast_fault), by cause: ref (REF was clear: no host mapping),
 *   mod (first write), resend (host mirror behind), nested (lazy shared-region mirror);
 *   utrap = user faults sent to vm_fault, utrap_us = their time in user_trap, fa_us = time in fault-around after
 *   them, fa_pages = pages it entered in one pass. zfwin = top-object zero fills by why the 64 KiB window fill
 *   (vm-user-chunks.patch vm_um_uchunk_fill) did or did not apply. A user cell is "COUNT/US": US = the time from the trap to the end
 *   of vm_fault for the faults that ended on the vCPU they started on.
 *   cow(...) = the COW copies of those faults (both vm_fault paths; P-PERF18): n, time in vm_page_copy, how many
 *   disconnected the source page from every pmap and the time in that pmap_disconnect, and how many copied a DAX
 *   window page.
 *
 *   NAME "*" (k120, P1 G1 attribution): every process. The global counts above cover all of them, and vm_fault also
 *   fills a per-task table (task unique id + p_comm; exited tasks stay). Boot-args: um_fwatch=NAME turns it on at
 *   boot, um_fwdump=SECS prints the top tasks to the console every SECS s ("xnu-um fw: ..." lines).
 *   machdep.um.fwtasks     (read) the top tasks of the table, one line each (cumulative since the last fwatch write):
 *                          "pid NAME tot:N k:hit/zf/cow/pagein/cmp/other/fail nat:(same types) u:LOC.TYPE:N ...
 *                          tag:T:all/zf ..."; nat = user faults on entries NATIVE-VM G1.1 would make native
 *                          (vm_fault_um_loc bit 16: private anon, not shared/JIT/exec/wired/purgeable, sole owner)
 *                          tag = the VM_MEMORY_* tag (mach/vm_statistics.h) of the map entry, for user faults on
 *                          anonymous memory (loc anon / sr_anon), up to 6 tags per task, then "t?" for the rest.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/kdebug.h>
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/startup.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>

bool um_fwatch_on;
bool um_fwatch_match(void);
void um_fwatch_note(int loc, vm_prot_t prot, int type_of_fault, kern_return_t kr, bool user);
void um_fwatch_trap(bool fast, uint64_t ns, uint64_t fa_ns, uint32_t fa_pages);
void um_fwatch_trap_begin(void);
void um_fwatch_fast(int cause);
void um_fwatch_zf(unsigned why);
void um_fwatch_cow(uint64_t copy_t, uint64_t disc_t, bool disc, bool src_dax);

#if DEVELOPMENT || DEBUG
#define UM_FW_LOC  16
#define UM_FW_TYPE 7
static char um_fw_name[MAXCOMLEN + 1];
static uint64_t um_fw_cnt[2][UM_FW_LOC][UM_FW_TYPE];
static uint64_t um_fw_st[5];            /* fast, utrap, utrap ns, fa pages, fa ns */
static uint64_t um_fw_ns[UM_FW_LOC][UM_FW_TYPE];   /* user faults: trap -> end of vm_fault */
static uint64_t um_fw_fast[4];
static uint64_t um_fw_cow[5];          /* n, copy abs-time, disconnects, disconnect abs-time, DAX sources */
/* user faults on anonymous memory (loc anon / sr_anon) by the G1.1 dry run: [0] native, [w] the first failing
   rule w (um_fw_whyname); [.][0] all, [.][1] zero fill */
static uint64_t um_fw_why[16][2];
static size_t um_fw_why_fmt(char *buf, size_t sz);
static const char *const um_fw_whyname[16] = { "native", "submap", "shared", "jit", "needs_copy", "exec",
	                                       "wired", "inherit_share", "purgeable", "true_share", "copy_obj",
	                                       "shadow", "refs", "?13", "?14", "?15" };
static uint64_t um_fw_zf[16];           /* top-object zero fills: why the 64 KiB window fill (vm-user-chunks) did not apply */
static struct {
	thread_t th;
	uint64_t t0;
} __attribute__((aligned(64))) um_fw_pc[64];     /* per thread (hashed; a collision only loses a sample) */
#define UM_FW_SLOT(th) (((uint32_t)((uintptr_t)(th) >> 4) * 0x9E3779B1u) >> 26)

#define UM_FW_ADD(p, n) __c11_atomic_fetch_add((_Atomic uint64_t *)(p), (n), __ATOMIC_RELAXED)
#define UM_FW_ADD32(p) __c11_atomic_fetch_add((_Atomic uint32_t *)(p), 1, __ATOMIC_RELAXED)

/* NAME "*": all processes, with the per-task table */
static bool um_fw_all;
#define UM_FWT_N    2048        /* table slots (power of 2; about 1.2 MiB, allocated at the first "*"); slot 0 collects whatever finds no slot */
#define UM_FWT_PROBE 64
#define UM_FWT_TAGS 6
struct um_fwt {
	uint64_t key;                           /* task unique id and p_comm hash, never 0; 0 = free */
	int32_t pid;
	char name[MAXCOMLEN + 1];
	uint32_t u[UM_FW_LOC][UM_FW_TYPE];      /* user-mode faults by backing and type */
	uint32_t k[UM_FW_TYPE];                 /* kernel-mode faults by type */
	uint32_t nat[UM_FW_TYPE];               /* user faults on entries G1.1 would make native (dry run) */
	uint32_t tag[UM_FWT_TAGS];              /* VM tag + 1 of the slot, 0 = free */
	uint32_t tn[UM_FWT_TAGS + 1][2];        /* user faults on anonymous memory by tag: all, zero fill */
};
static struct um_fwt *um_fwt;

/*
 * Tasks seen matching (filled by um_fwatch_note, from vm_fault). The trap-side hooks run with interrupts soft-masked
 * (um_trap.c) or under UM_LOCK (um_fast_fault), where touching proc memory may take a kernel fault that cannot be
 * resolved, so they compare current_task() with this set only.
 */
#define UM_FW_TASKS 8
static task_t um_fw_tasks[UM_FW_TASKS];

static bool
um_fwatch_match_fast(void)
{
	task_t t = current_task();

	if (um_fw_all) {
		return true;
	}
	for (int i = 0; i < UM_FW_TASKS; i++) {
		if (um_fw_tasks[i] == t) {
			return true;
		}
	}
	return false;
}

static void
um_fwatch_task_seen(void)
{
	task_t t = current_task();

	if (um_fwatch_match_fast()) {
		return;
	}
	for (int i = 0; i < UM_FW_TASKS; i++) {
		if (os_atomic_cmpxchg(&um_fw_tasks[i], TASK_NULL, t, relaxed)) {
			return;
		}
	}
	um_fw_tasks[(uint32_t)(uintptr_t)t >> 4 & (UM_FW_TASKS - 1)] = t;
}

bool
um_fwatch_match(void)
{
	proc_t p = current_proc();

	if (um_fw_all) {
		return true;
	}
	return p != PROC_NULL && strncmp(proc_best_name(p), um_fw_name, sizeof(um_fw_name)) == 0;
}

/* the current task's slot of the per-task table (slot 0 if the table is full near its hash) */
static struct um_fwt *
um_fwt_slot(void)
{
	task_t task = current_task();
	proc_t p = current_proc();
	const char *name = p != PROC_NULL ? proc_best_name(p) : "?";
	uint64_t key = get_task_uniqueid(task) << 16;
	uint32_t h = 2166136261u;

	for (int i = 0; i < MAXCOMLEN && name[i] != 0; i++) {
		h = (h ^ (uint8_t)name[i]) * 16777619u;
	}
	key |= (h ^ (h >> 16)) & 0xffff;
	key |= key == 0;
	uint32_t i0 = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 32) & (UM_FWT_N - 1);
	for (uint32_t n = 0; n < UM_FWT_PROBE; n++) {
		uint32_t i = (i0 + n) & (UM_FWT_N - 1);
		struct um_fwt *e = &um_fwt[i];
		uint64_t k = os_atomic_load(&e->key, relaxed);

		if (i == 0) {
			continue;
		}
		if (k == key) {
			return e;
		}
		if (k == 0 && os_atomic_cmpxchg(&e->key, 0ull, key, relaxed)) {
			e->pid = p != PROC_NULL ? proc_pid(p) : -1;
			strlcpy(e->name, name, sizeof(e->name));
			return e;
		}
	}
	return &um_fwt[0];
}

static void
um_fwt_note(int loc, int tag, int t, bool user, bool nat)
{
	struct um_fwt *e = um_fwt_slot();

	if (!user) {
		UM_FW_ADD32(&e->k[t]);
		return;
	}
	UM_FW_ADD32(&e->u[loc][t]);
	if (nat) {
		UM_FW_ADD32(&e->nat[t]);
	}
	if ((loc & 7) != 1) {
		return;
	}
	int s;
	for (s = 0; s < UM_FWT_TAGS; s++) {
		uint32_t v = os_atomic_load(&e->tag[s], relaxed);

		if (v == (uint32_t)tag + 1) {
			break;
		}
		if (v == 0 && os_atomic_cmpxchg(&e->tag[s], 0u, (uint32_t)tag + 1, relaxed)) {
			break;
		}
		if (os_atomic_load(&e->tag[s], relaxed) == (uint32_t)tag + 1) {
			break;
		}
	}
	UM_FW_ADD32(&e->tn[s][0]);
	if (t == 1) {
		UM_FW_ADD32(&e->tn[s][1]);
	}
}

void
um_fwatch_note(int loc, __unused vm_prot_t prot, int type_of_fault, kern_return_t kr, bool user)
{
	int t, tag = (loc >> 8) & 0xff;
	bool nat = (loc >> 16) & 1;  /* vm_fault_um_loc: G1.1 eligible entry */
	int why = nat ? 0 : (loc >> 17) & 15;

	loc &= 0xff;

	if (kr != KERN_SUCCESS) {
		t = 6;
	} else {
		switch (type_of_fault) {
		case DBG_CACHE_HIT_FAULT: t = 0; break;
		case DBG_ZERO_FILL_FAULT: case DBG_NZF_PAGE_FAULT: t = 1; break;
		case DBG_COW_FAULT: t = 2; break;
		case DBG_PAGEIN_FAULT: case DBG_PAGEINV_FAULT: case DBG_PAGEIND_FAULT: t = 3; break;
		case DBG_COMPRESSOR_FAULT: case DBG_COMPRESSOR_SWAPIN_FAULT: t = 4; break;
		default: t = 5; break;
		}
	}
	if (loc < 0 || loc >= UM_FW_LOC) {
		loc = 6;
	}
	UM_FW_ADD(&um_fw_cnt[user ? 0 : 1][loc][t], 1);
	if (user && (loc & 7) == 1 && (nat || why != 0)) {
		UM_FW_ADD(&um_fw_why[why][0], 1);
		if (t == 1) {
			UM_FW_ADD(&um_fw_why[why][1], 1);
		}
	}
	if (um_fw_all) {
		struct um_fwt *tab = os_atomic_load(&um_fwt, acquire);

		if (tab != NULL) {
			um_fwt_note(loc, tag, t, user, nat);
		}
	} else {
		um_fwatch_task_seen();
	}
	if (user) {
		uint64_t t0 = 0;

		thread_t th = current_thread();
		uint32_t c = UM_FW_SLOT(th);
		if (um_fw_pc[c].th == th) {
			t0 = um_fw_pc[c].t0;
			um_fw_pc[c].th = THREAD_NULL;
		}
		if (t0 != 0) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			UM_FW_ADD(&um_fw_ns[loc][t], ns);
		}
	}
}

void
um_fwatch_trap_begin(void)
{
	if (um_fwatch_match_fast()) {
		thread_t th = current_thread();
		uint32_t c = UM_FW_SLOT(th);
		um_fw_pc[c].t0 = mach_absolute_time();
		um_fw_pc[c].th = th;
	}
}

void
um_fwatch_zf(unsigned why)
{
	UM_FW_ADD(&um_fw_zf[why & 15], 1);
}

void
um_fwatch_cow(uint64_t copy_t, uint64_t disc_t, bool disc, bool src_dax)
{
	if (!um_fwatch_match_fast()) {
		return;
	}
	UM_FW_ADD(&um_fw_cow[0], 1);
	UM_FW_ADD(&um_fw_cow[1], copy_t);
	if (disc) {
		UM_FW_ADD(&um_fw_cow[2], 1);
		UM_FW_ADD(&um_fw_cow[3], disc_t);
	}
	if (src_dax) {
		UM_FW_ADD(&um_fw_cow[4], 1);
	}
}

void
um_fwatch_fast(int cause)
{
	if (cause >= 0 && cause < 4 && um_fwatch_match_fast()) {
		UM_FW_ADD(&um_fw_fast[cause], 1);
	}
}

void
um_fwatch_trap(bool fast, uint64_t ns, uint64_t fa_ns, uint32_t fa_pages)
{
	if (!um_fwatch_match_fast()) {
		return;
	}
	if (fast) {
		UM_FW_ADD(&um_fw_st[0], 1);
		return;
	}
	UM_FW_ADD(&um_fw_st[1], 1);
	UM_FW_ADD(&um_fw_st[2], ns);
	UM_FW_ADD(&um_fw_st[4], fa_ns);
	if (fa_pages != 0) {
		UM_FW_ADD(&um_fw_st[3], fa_pages);
	}
}

/* turn the watch to NAME (empty: off; "*": every process, with the per-task table); clears the counters */
static void
um_fwatch_set(const char *buf)
{
	bool all = strcmp(buf, "*") == 0;

	um_fwatch_on = false;
	um_fw_all = false;
	if (um_fwt != NULL) {
		bzero(um_fwt, sizeof(struct um_fwt) * UM_FWT_N);
	} else if (all) {
		struct um_fwt *tab = kalloc_data(sizeof(struct um_fwt) * UM_FWT_N, Z_WAITOK | Z_ZERO);

		if (tab != NULL && !os_atomic_cmpxchg(&um_fwt, (struct um_fwt *)NULL, tab, release)) {
			kfree_data(tab, sizeof(struct um_fwt) * UM_FWT_N);
		}
	}
	bzero(um_fw_cnt, sizeof(um_fw_cnt));
	bzero(um_fw_st, sizeof(um_fw_st));
	bzero(um_fw_ns, sizeof(um_fw_ns));
	bzero(um_fw_fast, sizeof(um_fw_fast));
	bzero(um_fw_zf, sizeof(um_fw_zf));
	bzero(um_fw_cow, sizeof(um_fw_cow));
	bzero(um_fw_why, sizeof(um_fw_why));
	bzero(um_fw_tasks, sizeof(um_fw_tasks));
	strlcpy(um_fw_name, buf, sizeof(um_fw_name));
	um_fw_all = all;
	os_atomic_store(&um_fwatch_on, um_fw_name[0] != 0, release);
}

static int
um_sysctl_fwatch SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[MAXCOMLEN + 1];
	int changed = 0, error;

	strlcpy(buf, um_fw_name, sizeof(buf));
	error = sysctl_io_string(req, buf, sizeof(buf), 0, &changed);
	if (error != 0 || !changed) {
		return error;
	}
	um_fwatch_set(buf);
	return 0;
}
static const char *const locs[UM_FW_LOC] = { "kmap", "anon", "vnode", "dax", "slide", "dyld", "other", "?7",
	                                     "sr_kmap", "sr_anon", "sr_vnode", "sr_dax", "sr_slide", "sr_dyld", "sr_other", "?15" };
static const char *const types[UM_FW_TYPE] = { "hit", "zf", "cow", "pagein", "cmp", "other", "fail" };

static uint64_t
um_fwt_total(const struct um_fwt *e)
{
	uint64_t s = 0;

	for (int l = 0; l < UM_FW_LOC; l++) {
		for (int t = 0; t < UM_FW_TYPE; t++) {
			s += e->u[l][t];
		}
	}
	for (int t = 0; t < UM_FW_TYPE; t++) {
		s += e->k[t];
	}
	return s;
}

/* one line for table slot e: "pid N NAME tot:N k:... u: LOC.TYPE:N ... tag: tT:all/zf ..." (no newline) */
static size_t
um_fwt_line(char *buf, size_t sz, const struct um_fwt *e, uint64_t tot)
{
	size_t n = (size_t)scnprintf(buf, sz, "pid %d %s tot:%llu k:%u/%u/%u/%u/%u/%u/%u u:", e->pid,
	    e->key == 0 ? "(table-full)" : e->name, tot, e->k[0], e->k[1], e->k[2], e->k[3], e->k[4], e->k[5], e->k[6]);
	n += (size_t)scnprintf(buf + n, sz - n, " nat:%u/%u/%u/%u/%u/%u/%u", e->nat[0], e->nat[1], e->nat[2], e->nat[3],
	    e->nat[4], e->nat[5], e->nat[6]);

	for (int l = 0; l < UM_FW_LOC; l++) {
		for (int t = 0; t < UM_FW_TYPE; t++) {
			if (e->u[l][t] != 0) {
				n += (size_t)scnprintf(buf + n, sz - n, " %s.%s:%u", locs[l], types[t], e->u[l][t]);
			}
		}
	}
	n += (size_t)scnprintf(buf + n, sz - n, " tag:");
	for (int s = 0; s <= UM_FWT_TAGS; s++) {
		if (e->tn[s][0] == 0) {
			continue;
		}
		if (s < UM_FWT_TAGS && e->tag[s] != 0) {
			n += (size_t)scnprintf(buf + n, sz - n, " t%u:%u/%u", e->tag[s] - 1, e->tn[s][0], e->tn[s][1]);
		} else {
			n += (size_t)scnprintf(buf + n, sz - n, " t?:%u/%u", e->tn[s][0], e->tn[s][1]);
		}
	}
	return n;
}

/* the indexes of the top (at most) NTOP slots by total, biggest first; returns how many */
static int
um_fwt_top(int *idx, uint64_t *tot, int ntop)
{
	int n = 0;

	for (int i = 0; i < UM_FWT_N; i++) {
		uint64_t s = um_fwt_total(&um_fwt[i]);
		int j;

		if (s == 0) {
			continue;
		}
		if (n == ntop && s <= tot[n - 1]) {
			continue;
		}
		j = n < ntop ? n++ : n - 1;
		while (j > 0 && tot[j - 1] < s) {
			tot[j] = tot[j - 1];
			idx[j] = idx[j - 1];
			j--;
		}
		tot[j] = s;
		idx[j] = i;
	}
	return n;
}

#define UM_FWT_TOP  48
#define UM_FWT_LINE 1024

static int
um_sysctl_fwtasks SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t sz = UM_FWT_TOP * UM_FWT_LINE, n = 0;
	int idx[UM_FWT_TOP], cnt, error;
	uint64_t tot[UM_FWT_TOP];
	char *buf;

	if (um_fwt == NULL) {
		return SYSCTL_OUT(req, "", 1);
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, sz);
	}
	buf = kalloc_data(sz, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	cnt = um_fwt_top(idx, tot, UM_FWT_TOP);
	for (int i = 0; i < cnt && n + UM_FWT_LINE < sz; i++) {
		n += um_fwt_line(buf + n, UM_FWT_LINE - 1, &um_fwt[idx[i]], tot[i]);
		buf[n++] = '\n';
	}
	error = SYSCTL_OUT(req, buf, n + 1);
	kfree_data(buf, sz);
	return error;
}

/* boot-args um_fwatch=NAME (on at boot) and um_fwdump=SECS (the top tasks to the console every SECS s) */
static uint32_t um_fwdump_secs;
#define UM_FWDUMP_TOP 16
#define UM_SCHEDLAT_B 10
extern uint64_t um_schedlat[2][UM_SCHEDLAT_B + 2], um_schedlat_bogus;      /* um_w_pmCPU.c */

static void
um_fwdump_thread(__unused void *arg, __unused wait_result_t wr)
{
	char *buf = kalloc_data(UM_FWT_LINE, Z_WAITOK | Z_ZERO);
	uint32_t round = 0;

	if (buf == NULL) {
		return;
	}
	for (;;) {
		int idx[UM_FWDUMP_TOP], cnt;
		uint64_t tot[UM_FWDUMP_TOP];

		assert_wait_timeout((event_t)&um_fwdump_secs, THREAD_UNINT, um_fwdump_secs, NSEC_PER_SEC);
		thread_block(THREAD_CONTINUE_NULL);
		round++;
		/* run-queue latency at dispatch (um_w_pmCPU.c): per task kind, n/sum_us then the buckets
		   <5us <10 <25 <50 <100 <250 <500 <1ms <5ms >=5ms; bogus = 10 s or more, not counted */
		for (int k = 0; k < 2; k++) {
			const uint64_t *s = um_schedlat[k];

			printf("xnu-um schedlat: r%u t+%us %s %llu/%lluus %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu "
			    "bogus %llu\n", round, round * um_fwdump_secs, k ? "kernel" : "user", s[UM_SCHEDLAT_B],
			    s[UM_SCHEDLAT_B + 1] / 1000, s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9],
			    um_schedlat_bogus);
		}
		if (!um_fw_all || um_fwt == NULL) {
			continue;
		}
		(void)um_fw_why_fmt(buf, UM_FWT_LINE);
		printf("xnu-um fwg1: r%u t+%us%s\n", round, round * um_fwdump_secs, buf);
		cnt = um_fwt_top(idx, tot, UM_FWDUMP_TOP);
		for (int i = 0; i < cnt; i++) {
			size_t n, o;

			(void)um_fwt_line(buf, UM_FWT_LINE, &um_fwt[idx[i]], tot[i]);
			n = strlen(buf);
			/* the console cuts a printf near 256 bytes: the rest goes out in "xnu-um fw+:" pieces */
			printf("xnu-um fw: r%u t+%us %.180s\n", round, round * um_fwdump_secs, buf);
			for (o = 180; o < n; o += 200) {
				printf("xnu-um fw+: r%u %.200s\n", round, buf + o);
			}
		}
	}
}

static void
um_fwatch_boot(void)
{
	char name[MAXCOMLEN + 1] = "";

	if (PE_parse_boot_argn("um_fwatch", name, sizeof(name)) && name[0] != 0) {
		um_fwatch_set(name);
		printf("xnu-um fwatch: on at boot for \"%s\"\n", name);
	}
	(void)PE_parse_boot_argn("um_fwdump", &um_fwdump_secs, sizeof(um_fwdump_secs));
	if (um_fwdump_secs != 0) {
		thread_t th;

		if (kernel_thread_start(um_fwdump_thread, NULL, &th) == KERN_SUCCESS) {
			thread_set_thread_name(th, "um_fwdump");
			thread_deallocate(th);
		}
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_fwatch_boot);

SYSCTL_DECL(_machdep_um);
SYSCTL_PROC(_machdep_um, OID_AUTO, fwtasks, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_fwtasks, "A", "machdep.um.fwatch=*: the top tasks by fault count, by backing, type and VM tag");
SYSCTL_PROC(_machdep_um, OID_AUTO, fwatch, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, um_sysctl_fwatch, "A", "count the faults of processes named this (write clears; empty: off)");

/* " g1(native:all/zf RULE:all/zf ...)" for the non-zero rules of the G1.1 dry run */
static size_t
um_fw_why_fmt(char *buf, size_t sz)
{
	size_t n = (size_t)scnprintf(buf, sz, " g1(");

	for (int w = 0; w < 16; w++) {
		if (um_fw_why[w][0] != 0) {
			n += (size_t)scnprintf(buf + n, sz - n, "%s%s:%llu/%llu", n > 4 ? " " : "", um_fw_whyname[w],
			    um_fw_why[w][0], um_fw_why[w][1]);
		}
	}
	n += (size_t)scnprintf(buf + n, sz - n, ")");
	return n;
}

static int
um_sysctl_fwstat SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t sz = 4096, n;
	char *buf = kalloc_data(sz, Z_WAITOK | Z_ZERO);
	int error;

	if (buf == NULL) {
		return ENOMEM;
	}
	n = (size_t)scnprintf(buf, sz, "fast:%llu (ref:%llu mod:%llu resend:%llu nested:%llu) utrap:%llu utrap_us:%llu "
	    "fa_us:%llu fa_pages:%llu", um_fw_st[0], um_fw_fast[0], um_fw_fast[1], um_fw_fast[2], um_fw_fast[3],
	    um_fw_st[1], um_fw_st[2] / 1000, um_fw_st[4] / 1000, um_fw_st[3]);
	n += (size_t)scnprintf(buf + n, sz - n, " zfwin(nowrite:%llu prot:%llu obj:%llu bounds:%llu resident:%llu "
	    "nochunk:%llu filled:%llu notcalled:%llu shadow:%llu pager:%llu copy:%llu purgeable:%llu owner:%llu part:%llu)",
	    um_fw_zf[0], um_fw_zf[1], um_fw_zf[2], um_fw_zf[3], um_fw_zf[4], um_fw_zf[5], um_fw_zf[6], um_fw_zf[7],
	    um_fw_zf[8], um_fw_zf[9], um_fw_zf[10], um_fw_zf[11], um_fw_zf[12], um_fw_zf[13]);
	uint64_t cc_ns, cd_ns;
	absolutetime_to_nanoseconds(um_fw_cow[1], &cc_ns);
	absolutetime_to_nanoseconds(um_fw_cow[3], &cd_ns);
	n += (size_t)scnprintf(buf + n, sz - n, " cow(n:%llu copy_us:%llu disc:%llu disc_us:%llu dax:%llu)", um_fw_cow[0],
	    cc_ns / 1000, um_fw_cow[2], cd_ns / 1000, um_fw_cow[4]);
	n += um_fw_why_fmt(buf + n, sz - n);
	for (int s = 0; s < 2; s++) {
		for (int l = 0; l < UM_FW_LOC; l++) {
			for (int t = 0; t < UM_FW_TYPE; t++) {
				if (um_fw_cnt[s][l][t] != 0 && n + 48 < sz) {
					n += (size_t)scnprintf(buf + n, sz - n, " %c.%s.%s:%llu", s == 0 ? 'u' : 'k', locs[l],
					    types[t], um_fw_cnt[s][l][t]);
					if (s == 0) {
						n += (size_t)scnprintf(buf + n, sz - n, "/%llu", um_fw_ns[l][t] / 1000);
					}
				}
			}
		}
	}
	error = SYSCTL_OUT(req, buf, n + 1);
	kfree_data(buf, sz);
	return error;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fwstat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_fwstat, "A", "faults of the machdep.um.fwatch process by source, backing and type");

/*
 * machdep.um.pacensus (P-PERF18): write a pid, read the host-mergeable runs of that task's pmap (um_pmap_census):
 * "pid N ram runs/pages b1:R/P b2-3:R/P b4-15:R/P b16-63:R/P b64-511:R/P b512+:R/P dax ...". A run is a range whose
 * va and guest pa both continue with one host protection, which one host VMA can cover.
 */
#define UM_CENSUS_B 6
void um_pmap_census(pmap_t pmap, uint64_t h[2][UM_CENSUS_B][2]);
extern pmap_t vm_map_get_pmap(vm_map_t map);
extern vm_map_t get_task_map_reference(task_t);
extern void vm_map_deallocate(vm_map_t map);
static int um_census_pid;

static int
um_sysctl_pacensus SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const char *const bn[UM_CENSUS_B] = { "1", "2-3", "4-15", "16-63", "64-511", "512+" };
	int pid = um_census_pid, error, changed = 0;

	if (req->newptr != USER_ADDR_NULL) {            /* write: the pid, as a decimal string */
		char in[16];
		long v = 0;

		snprintf(in, sizeof(in), "%d", pid);
		error = sysctl_io_string(req, in, sizeof(in), 0, &changed);
		if (error != 0 || !changed) {
			return error;
		}
		for (const char *q = in; *q >= '0' && *q <= '9' && v < 100000000; q++) {
			v = v * 10 + (*q - '0');
		}
		um_census_pid = (int)v;
		return 0;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, 512);
	}
	proc_t p = proc_find(pid);
	if (p == PROC_NULL) {
		return ESRCH;
	}
	task_t t = proc_task(p);
	vm_map_t map = t != TASK_NULL ? get_task_map_reference(t) : VM_MAP_NULL;
	proc_rele(p);
	if (map == VM_MAP_NULL) {
		return ESRCH;
	}
	uint64_t (*h)[UM_CENSUS_B][2] = kalloc_data(sizeof(uint64_t) * 2 * UM_CENSUS_B * 2, Z_WAITOK | Z_ZERO);
	if (h == NULL) {
		vm_map_deallocate(map);
		return ENOMEM;
	}
	um_pmap_census(vm_map_get_pmap(map), h);
	vm_map_deallocate(map);
	char buf[512];
	size_t n = (size_t)scnprintf(buf, sizeof(buf), "pid %d", pid);
	for (int c = 0; c < 2; c++) {
		n += (size_t)scnprintf(buf + n, sizeof(buf) - n, " %s", c == 0 ? "ram" : "dax");
		for (int b = 0; b < UM_CENSUS_B; b++) {
			n += (size_t)scnprintf(buf + n, sizeof(buf) - n, " %s:%llu/%llu", bn[b], h[c][b][0], h[c][b][1]);
		}
	}
	kfree_data(h, sizeof(uint64_t) * 2 * UM_CENSUS_B * 2);
	return SYSCTL_OUT(req, buf, n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, pacensus, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, um_sysctl_pacensus, "A", "write a pid, read its host-mergeable va/pa runs by length (RAM, DAX)");
#else
bool
um_fwatch_match(void)
{
	return false;
}

void
um_fwatch_note(__unused int loc, __unused vm_prot_t prot, __unused int type_of_fault, __unused kern_return_t kr,
    __unused bool user)
{
}

void
um_fwatch_trap(__unused bool fast, __unused uint64_t ns, __unused uint64_t fa_ns, __unused uint32_t fa_pages)
{
}

void
um_fwatch_trap_begin(void)
{
}

void
um_fwatch_fast(__unused int cause)
{
}

void
um_fwatch_zf(__unused unsigned why)
{
}

void
um_fwatch_cow(__unused uint64_t copy_t, __unused uint64_t disc_t, __unused bool disc, __unused bool src_dax)
{
}
#endif /* DEVELOPMENT || DEBUG */
