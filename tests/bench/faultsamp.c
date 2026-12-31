/*
 * faultsamp: sample the user faults that reach vm_fault in an xnu-um guest (macOS only; built by build.sh).
 *
 *   faultsamp run SECS [GAP_MS [DUMP]]   (DUMP: also print the first DUMP records raw) every GAP_MS (default 50) arm machdep.um.fault_log for the next 32 vm faults, read
 *                                 them back and classify each fault address in its process with
 *                                 proc_pidinfo(PROC_PIDREGIONPATHINFO); prints per-kind, per-process, per-tag and
 *                                 per-file counts plus 5-second windows, as "@@PERF fs ..." lines
 *   faultsamp tasks               per-process proc_taskinfo: faults, cow_faults, pageins, CPU (all live pids)
 *   faultsamp stats               machdep.um.stats (as_batch calls, ops, fast faults, vm faults, fault-around pages)
 *   faultsamp mem                 per process: phys_footprint, wired and resident size (proc_pid_rusage), and outside
 *                                 the shared region the tagged-anonymous and untagged-private resident pages, compressed
 *                                 pages and user-wired resident pages (region walk); "@@PERF fm ..." lines
 *   faultsamp proc PID SECS [GAP_MS [DUMP]]   one process's vm faults: every GAP_MS (default 20) arm the fault log and
 *                                 keep PID's records; per fault the region (VM tag, start, size, object id, share mode),
 *                                 a per-page count of sampled faults (repeat histogram, top pages), top regions by
 *                                 faults and regions whose object changed at the same start (unmap + map again);
 *                                 every 1 s its proc_taskinfo deltas; every 5 s a region walk (per-tag size, resident,
 *                                 compressed, dirtied) and the regions new / gone since the last walk (mmap churn).
 *                                 "@@PERF fp ..." lines; DUMP: print the first DUMP records raw
 *   faultsamp watch NAME SECS [GAP_MS [NWIN [MAXWAIT [TAG]]]]   wait (up to MAXWAIT s, default 300) for a new process named
 *                                 NAME (proc_name, polled every 10 ms, pids above the highest one seen at start), then
 *                                 every GAP_MS (default 100) for SECS: its proc_taskinfo (faults, pageins, COW, Mach
 *                                 messages sent/received, Mach and Unix syscalls, context switches, user/system CPU)
 *                                 and the state of each thread (PROC_PIDTHREADINFO: running / waiting, CPU); at the
 *                                 end the top processes by CPU over the window. NWIN (default 1) windows, one per new
 *                                 instance (respawns, each waited for 20 s after the previous window).
 *                                 "@@PERF wg ..." lines; t = s since the process started. TAG: also
 *                                 "@@PERF loopstart TAG_wN SECS+3" on stderr when instance N is found
 *
 * Fault kinds (address in the faulting process; write = the access includes write; np = not present in the stub).
 * A DAX-backed file mapping has no vnode pager, so region info shows no path for it: those land in u0 / u0-w.
 *   sr-text               shared region, tag 32 (nested dyld shared cache text and read-only data: DAX), read/exec
 *   sr-data / sr-data-w   shared region, other (tag 35: unnested 2 MiB __DATA chunks: slide pager + COW), read / write
 *   file / file-w         region with a vnode (UBC file mapping), read or exec / write
 *   u0 / u0-w             no vnode, VM tag 0 (DAX file mappings: images outside the cache, mapped data files;
 *                         also untagged anonymous memory), read or exec / write
 *   zf / zf-w             tagged anonymous (malloc, stack, ...), not present: read / write (zero fill, uchunk)
 *   cow-w                 tagged anonymous, present, write (copy-on-write: fork, or a write after a read fault)
 *   anon-prot             tagged anonymous, present, read or exec
 *   gone / transient      the process exited, or no region contains the address at lookup time (exec, dyld's
 *                         short-lived mappings)
 * clus64k / clus256k: the fault is in the same 16-page / 64-page aligned block of the same process as an earlier fault
 * in the same burst of 32 (a lower bound on what fault-around or a 64 KiB uchunk window could absorb).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

int sysctlbyname(const char *, void *, size_t *, void *, size_t);
int proc_pidinfo(int, int, uint64_t, void *, int);
int proc_name(int, void *, uint32_t);
int proc_listallpids(void *, int);

#define PROC_PIDTASKINFO        4
#define PROC_PIDTBSDINFO        3
#define PROC_PIDTHREADINFO      5
#define PROC_PIDLISTTHREADS     6
#define PROC_PIDREGIONPATHINFO  8
#define SR_BASE 0x00007FF800000000ULL
#define SR_SIZE 0x00000007FE000000ULL
#define NKIND 13
#define K_GONE 11
#define K_TRANSIENT 12
static const char *kname[NKIND] = { "sr-text", "sr-data", "sr-data-w", "file", "file-w", "u0", "u0-w", "zf", "zf-w",
	                            "cow-w", "anon-prot", "gone", "transient" };

struct proc_taskinfo {
	uint64_t pti_virtual_size, pti_resident_size, pti_total_user, pti_total_system, pti_threads_user,
	    pti_threads_system;
	int pti_policy, pti_faults, pti_pageins, pti_cow_faults, pti_messages_sent, pti_messages_received,
	    pti_syscalls_mach, pti_syscalls_unix, pti_csw, pti_threadnum, pti_numrunning, pti_priority;
};
struct proc_bsdinfo {
	uint32_t pbi_flags, pbi_status, pbi_xstatus, pbi_pid, pbi_ppid, pbi_uid, pbi_gid, pbi_ruid, pbi_rgid, pbi_svuid,
	    pbi_svgid, rfu_1;
	char pbi_comm[16], pbi_name[32];
	uint32_t pbi_nfiles, pbi_pgid, pbi_pjobc, e_tdev, e_tpgid;
	int pbi_nice;
	uint64_t pbi_start_tvsec, pbi_start_tvusec;
};
struct proc_threadinfo {
	uint64_t pth_user_time, pth_system_time;
	int pth_cpu_usage, pth_policy, pth_run_state, pth_flags, pth_sleep_time, pth_curpri, pth_priority,
	    pth_maxpriority;
	char pth_name[64];
};
struct timeval64 { long tv_sec; int tv_usec; };
int gettimeofday(struct timeval64 *, void *);
struct proc_regioninfo {
	uint32_t pri_protection, pri_max_protection, pri_inheritance, pri_flags;
	uint64_t pri_offset;
	uint32_t pri_behavior, pri_user_wired_count, pri_user_tag, pri_pages_resident, pri_pages_shared_now_private,
	    pri_pages_swapped_out, pri_pages_dirtied, pri_ref_count, pri_shadow_depth, pri_share_mode,
	    pri_private_pages_resident, pri_shared_pages_resident, pri_obj_id, pri_depth;
	uint64_t pri_address, pri_size;
};
struct vinfo_stat {
	uint32_t vst_dev;
	unsigned short vst_mode, vst_nlink;
	uint64_t vst_ino;
	uint32_t vst_uid, vst_gid;
	long vst_t[8];
	long vst_size, vst_blocks;
	int vst_blksize;
	uint32_t vst_flags, vst_gen, vst_rdev;
	long vst_qspare[2];
};
struct vnode_info { struct vinfo_stat vi_stat; int vi_type, vi_pad; int vi_fsid[2]; };
struct proc_regionwithpathinfo { struct proc_regioninfo prp_prinfo; struct vnode_info vip_vi; char vip_path[1024]; };

static void cpy(char *d, const char *s, size_t n)
{
	size_t i = 0;
	for (; i + 1 < n && s[i]; i++)
		d[i] = s[i];
	d[i] = 0;
}
static const char *base(const char *p)
{
	const char *b = p;
	for (; *p; p++)
		if (*p == '/')
			b = p + 1;
	return b;
}
static double now_s(void)
{
	static struct mach_timebase_info tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

/* small open-addressing tables: (name, kind) counts, tag counts, file counts */
#define NPK 4096
static struct { char name[33]; uint32_t n[NKIND]; } pk[NPK];
static int npk;
static int pk_find(const char *name)
{
	for (int i = 0; i < npk; i++)
		if (strcmp(pk[i].name, name) == 0)
			return i;
	if (npk == NPK)
		return NPK - 1;
	cpy(pk[npk].name, name, sizeof(pk[npk].name));
	return npk++;
}
#define NF 1024
static struct { char name[64]; uint32_t n, w; } fl[NF];
static int nfl;
static void fl_add(const char *path, int w)
{
	const char *b = base(path);
	int i = 0;
	for (; i < nfl; i++)
		if (strcmp(fl[i].name, b) == 0)
			break;
	if (i == nfl) {
		if (nfl == NF)
			i = NF - 1;
		else
			cpy(fl[nfl++].name, b, sizeof(fl[0].name));
	}
	fl[i].n++;
	fl[i].w += w;
}
static uint32_t tagn[256][2];   /* anonymous faults by VM user tag: [tag][0] all, [1] write */

static char (*pname)[33];      /* pid -> name, refreshed once per burst (exec keeps the pid) */
static uint32_t *pburst, cur_burst;
#define MAXPID 100000
static const char *name_of(int pid)
{
	if (pid <= 0 || pid >= MAXPID)
		return "?";
	if (pname[pid][0] == 0 || pburst[pid] != cur_burst) {
		pburst[pid] = cur_burst;
		if (proc_name(pid, pname[pid], sizeof(pname[pid])) <= 0)
			cpy(pname[pid], "?", 2);
	}
	return pname[pid];
}

static int cmd_run(int secs, int gap_ms, int dump)
{
	uint64_t rec[32][3];
	uint32_t kind_n[NKIND] = { 0 }, c64[NKIND] = { 0 }, c256[NKIND] = { 0 }, kx[NKIND] = { 0 }, knp[NKIND] = { 0 },
	    win[64][NKIND];
	uint64_t bursts = 0, recs = 0, self = 0, errs = 0, sr_fast = 0, sr_lo[8], sr_hi[8];
	int nsr = 0;
	int me = getpid();
	struct proc_regionwithpathinfo rp;

	pname = malloc(sizeof(*pname) * MAXPID);
	pburst = malloc(sizeof(*pburst) * MAXPID);
	if (pname == NULL || pburst == NULL)
		return 1;
	memset(pburst, 0, sizeof(*pburst) * MAXPID);
	memset(pname, 0, sizeof(*pname) * MAXPID);
	memset(win, 0, sizeof(win));
	uint32_t n32 = 32;
	if (sysctlbyname("machdep.um.fault_log", NULL, NULL, &n32, sizeof(n32)) != 0) {
		dprintf(1, "@@PERF fs error machdep.um.fault_log arm errno=%d\n", errno);
		return 1;
	}
	double t0 = now_s(), t;
	dprintf(1, "@@PERF loopstart faultsamp %d\n", secs);
	while ((t = now_s() - t0) < secs) {
		/* the burst is the first 32 vm faults after the arm: read it 5 ms later and classify at once, so that few
		   processes have exec'd or exited before their region lookup; then wait out the rest of the gap */
		(void)sysctlbyname("machdep.um.fault_log", NULL, NULL, &n32, sizeof(n32));
		usleep(5000);
		size_t len = sizeof(rec);
		if (sysctlbyname("machdep.um.fault_log", rec, &len, NULL, 0) != 0) {
			errs++;
			continue;
		}
		int nr = (int)(len / sizeof(rec[0]));
		bursts++;
		cur_burst = (uint32_t)bursts;
		int w = (int)((now_s() - t0) / 5);
		if (w > 63)
			w = 63;
		for (int i = 0; i < nr; i++) {
			int pid = (int)rec[i][0];
			uint64_t va = rec[i][1];
			int write = (rec[i][2] & 2) != 0, np = (rec[i][2] >> 8) & 1;
			if (pid == me) {
				self++;
				continue;
			}
			recs++;
			/* the region walk behind PROC_PIDREGIONPATHINFO is costly for the 1 GiB shared-region text submap:
			   once its range is known, classify shared-region addresses without a lookup (text inside it,
			   unnested __DATA outside it) */
			int k, r, vn;
			const struct proc_regioninfo *ri = &rp.prp_prinfo;
			int known = -1;
			for (int q = 0; q < nsr; q++)
				if (va >= sr_lo[q] && va < sr_hi[q])
					known = q;
			if (known >= 0) {          /* a nested (tag 32) shared-region range seen before: no lookup */
				k = write ? 2 : 0;
				sr_fast++;
				r = 0;
				vn = 0;
				goto classified;
			}
			r = proc_pidinfo(pid, PROC_PIDREGIONPATHINFO, va, &rp, sizeof(rp));
			vn = r > 0 && rp.vip_path[0] != 0;
			if (r > 0 && ri->pri_user_tag == 32 && ri->pri_address >= SR_BASE && va >= ri->pri_address &&
			    va < ri->pri_address + ri->pri_size && nsr < 8) {
				sr_lo[nsr] = ri->pri_address;
				sr_hi[nsr++] = ri->pri_address + ri->pri_size;
			}
			if (r <= 0)
				k = K_GONE;
			else if (va < ri->pri_address || va >= ri->pri_address + ri->pri_size)
				k = K_TRANSIENT;
			else if (va >= SR_BASE && va < SR_BASE + SR_SIZE)      /* tag 32 nested, 35 unnested __DATA */
				k = ri->pri_user_tag == 32 ? (write ? 2 : 0) : 1 + write;
			else if (vn)
				k = 3 + write;
			else if (ri->pri_user_tag == 0)
				k = 5 + write;
			else if (np)
				k = 7 + write;
			else
				k = write ? 9 : 10;
classified:
			if (dump > 0 && r > 0) {
				dump--;
				dprintf(1, "@@PERF fs raw %s pid=%d va=0x%llx acc=%llu np=%d k=%s r=%d start=0x%llx size=0x%llx "
				    "prot=%u/%u tag=%u sm=%u ref=%u shd=%u depth=%u off=0x%llx res=%u path=%s\n", name_of(pid), pid,
				    (unsigned long long)va, (unsigned long long)(rec[i][2] & 255), np, kname[k], r,
				    (unsigned long long)ri->pri_address, (unsigned long long)ri->pri_size, ri->pri_protection,
				    ri->pri_max_protection, ri->pri_user_tag, ri->pri_share_mode, ri->pri_ref_count,
				    ri->pri_shadow_depth, ri->pri_depth, (unsigned long long)ri->pri_offset,
				    ri->pri_pages_resident, vn ? rp.vip_path : "-");
			}
			if (vn && k < K_GONE && r > 0)
				fl_add(rp.vip_path, write);
			kx[k] += (rec[i][2] & 4) != 0;
			knp[k] += np;
			if (k >= 5 && k <= 10 && r > 0) {
				tagn[ri->pri_user_tag & 255][0]++;
				tagn[ri->pri_user_tag & 255][1] += write;
			}
			kind_n[k]++;
			win[w][k]++;
			pk[pk_find(name_of(pid))].n[k]++;
			int s64 = 0, s256 = 0;
			for (int j = 0; j < i; j++) {
				if ((int)rec[j][0] != pid)
					continue;
				s64 |= (rec[j][1] >> 16) == (va >> 16);
				s256 |= (rec[j][1] >> 18) == (va >> 18);
			}
			c64[k] += s64;
			c256[k] += s256;
		}
		if (gap_ms > 5)
			usleep((unsigned)(gap_ms - 5) * 1000);
	}
	dprintf(1, "@@PERF fs total secs=%d gap_ms=%d bursts=%llu recs=%llu self=%llu errs=%llu sr_fast=%llu sr_ranges=%d\n",
	    secs, gap_ms, (unsigned long long)bursts, (unsigned long long)recs, (unsigned long long)self,
	    (unsigned long long)errs, (unsigned long long)sr_fast, nsr);
	for (int q = 0; q < nsr; q++)
		dprintf(1, "@@PERF fs srrange 0x%llx-0x%llx\n", (unsigned long long)sr_lo[q], (unsigned long long)sr_hi[q]);
	for (int k = 0; k < NKIND; k++)
		dprintf(1, "@@PERF fs kind %s n=%u exec=%u np=%u clus64k=%u clus256k=%u\n", kname[k], kind_n[k], kx[k], knp[k],
		    c64[k], c256[k]);
	for (int w = 0; w * 5 < secs && w < 64; w++) {
		char b[512];
		int o = snprintf(b, sizeof(b), "@@PERF fs win %d", w * 5);
		for (int k = 0; k < NKIND; k++)
			o += snprintf(b + o, sizeof(b) - (size_t)o, " %s=%u", kname[k], win[w][k]);
		dprintf(1, "%s\n", b);
	}
	for (int i = 0; i < npk; i++) {
		char b[512];
		int o = snprintf(b, sizeof(b), "@@PERF fs proc %s", pk[i].name);
		for (int k = 0; k < NKIND; k++)
			o += snprintf(b + o, sizeof(b) - (size_t)o, " %u", pk[i].n[k]);
		dprintf(1, "%s\n", b);
	}
	for (int t2 = 0; t2 < 256; t2++)
		if (tagn[t2][0])
			dprintf(1, "@@PERF fs tag %d n=%u w=%u\n", t2, tagn[t2][0], tagn[t2][1]);
	for (int i = 0; i < nfl; i++)
		if (fl[i].n >= 3)
			dprintf(1, "@@PERF fs file %s n=%u w=%u\n", fl[i].name, fl[i].n, fl[i].w);
	return 0;
}

static int cmd_tasks(void)
{
	int cap = 4096, *pids = malloc(sizeof(int) * (size_t)cap);
	if (pids == NULL)
		return 1;
	int n = proc_listallpids(pids, cap * (int)sizeof(int));
	for (int i = 0; i < n; i++) {
		struct proc_taskinfo ti;
		char nm[33];
		if (proc_pidinfo(pids[i], PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != (int)sizeof(ti))
			continue;
		if (proc_name(pids[i], nm, sizeof(nm)) <= 0)
			cpy(nm, "?", 2);
		dprintf(1, "@@PERF fs task %d %s faults=%d cow=%d pageins=%d cpu_ms=%llu\n", pids[i], nm, ti.pti_faults,
		    ti.pti_cow_faults, ti.pti_pageins,
		    (unsigned long long)((ti.pti_total_user + ti.pti_total_system) / 1000000));
	}
	return 0;
}

static int cmd_stats(void)
{
	uint64_t v[5] = { 0 }, kf = 0;
	size_t len = sizeof(v), l2 = sizeof(kf);
	if (sysctlbyname("machdep.um.stats", v, &len, NULL, 0) != 0) {
		dprintf(1, "@@PERF fs error machdep.um.stats errno=%d\n", errno);
		return 1;
	}
	(void)sysctlbyname("machdep.um.kfaults", &kf, &l2, NULL, 0);
	dprintf(1, "@@PERF fs stats t=%.2f as_batch=%llu as_ops=%llu fast=%llu vm=%llu around=%llu kfaults=%llu\n", now_s(),
	    (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3],
	    (unsigned long long)v[4], (unsigned long long)kf);
	return 0;
}

/* watch: one process from its start (see the header) */
static double epoch_s(void)
{
	struct timeval64 tv;
	gettimeofday(&tv, NULL);
	return (double)tv.tv_sec + tv.tv_usec / 1e6;
}
static int find_new(const char *name, int above, int *pids, int cap)
{
	int n = proc_listallpids(pids, cap * (int)sizeof(int));
	for (int i = 0; i < n; i++) {
		char nm[33];
		if (pids[i] <= above || proc_name(pids[i], nm, sizeof(nm)) <= 0)
			continue;
		if (strcmp(nm, name) == 0)
			return pids[i];
	}
	return -1;
}
static int max_pid(int *pids, int cap)
{
	int n = proc_listallpids(pids, cap * (int)sizeof(int)), m = 0;
	for (int i = 0; i < n; i++)
		if (pids[i] > m)
			m = pids[i];
	return m;
}
#define WNP 2048
static struct { int pid; uint64_t cpu; int faults; char nm[33]; } wa[WNP], wb[WNP];
static int snap_all(int *pids, int cap, void *dst)
{
	int n = proc_listallpids(pids, cap * (int)sizeof(int)), k = 0;
	for (int i = 0; i < n && k < WNP; i++) {
		struct proc_taskinfo ti;
		if (proc_pidinfo(pids[i], PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != (int)sizeof(ti))
			continue;
		if (dst == wa) {
			wa[k].pid = pids[i]; wa[k].cpu = ti.pti_total_user + ti.pti_total_system; wa[k].faults = ti.pti_faults;
			if (proc_name(pids[i], wa[k].nm, sizeof(wa[k].nm)) <= 0)
				cpy(wa[k].nm, "?", 2);
		} else {
			wb[k].pid = pids[i]; wb[k].cpu = ti.pti_total_user + ti.pti_total_system; wb[k].faults = ti.pti_faults;
			if (proc_name(pids[i], wb[k].nm, sizeof(wb[k].nm)) <= 0)
				cpy(wb[k].nm, "?", 2);
		}
		k++;
	}
	return k;
}
static int cmd_watch(const char *name, int secs, int gap_ms, int nwin, int maxwait, const char *tag)
{
	int cap = 4096, *pids = malloc(sizeof(int) * (size_t)cap);
	uint64_t tids[256];
	if (pids == NULL)
		return 1;
	int above = max_pid(pids, cap);
	double t_start = now_s();
	dprintf(1, "@@PERF wg wait name=%s above_pid=%d epoch=%.3f\n", name, above, epoch_s());
	double t_last = 0;   /* end of the previous window: a respawn is waited for 20 s at most */
	for (int w = 0; w < nwin; w++) {
		int pid = -1;
		while (pid < 0 && now_s() - t_start < maxwait && (w == 0 || now_s() - t_last < 20)) {
			pid = find_new(name, above, pids, cap);
			if (pid < 0)
				usleep(10000);
		}
		if (pid < 0) {
			dprintf(1, "@@PERF wg none name=%s window=%d after_s=%.1f\n", name, w, now_s() - t_start);
			return 0;
		}
		above = pid;
		if (tag != NULL)   /* on stderr (the console when the caller sends it there): tools/bench/perfrec.py window */
			dprintf(2, "@@PERF loopstart %s_w%d %d\n", tag, w, secs + 3);
		double t_found = now_s(), e_found = epoch_s(), e_birth = e_found;
		struct proc_bsdinfo bi;
		if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) == (int)sizeof(bi))
			e_birth = (double)bi.pbi_start_tvsec + bi.pbi_start_tvusec / 1e6;
		double t0 = t_found - (e_found - e_birth);   /* process start on the now_s() clock */
		dprintf(1, "@@PERF wg found window=%d pid=%d birth_epoch=%.3f found_after_birth_ms=%.0f\n", w, pid, e_birth,
		    (e_found - e_birth) * 1000);
		int na = snap_all(pids, cap, wa);
		struct proc_taskinfo prev;
		memset(&prev, 0, sizeof(prev));
		int nrun = 0, nwait = 0, nsamp = 0, alive = 1;
		uint64_t main_tid = 0;
		double t_end = t_found + secs, last_t = 0;
		while (now_s() < t_end) {
			struct proc_taskinfo ti;
			if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != (int)sizeof(ti)) {
				dprintf(1, "@@PERF wg exit window=%d pid=%d t=%.2f (after the last sample at t=%.2f)\n", w, pid,
				    now_s() - t0, last_t);
				alive = 0;
				break;
			}
			int nt = proc_pidinfo(pid, PROC_PIDLISTTHREADS, 0, tids, sizeof(tids)) / (int)sizeof(uint64_t);
			if (nt > 0 && main_tid == 0)
				main_tid = tids[0];
			char thr[512];
			int off = 0, trun = 0;
			const char *mst = "?";
			uint64_t mcpu = 0;
			for (int i = 0; i < nt && off < (int)sizeof(thr) - 16; i++) {
				struct proc_threadinfo th;
				if (proc_pidinfo(pid, PROC_PIDTHREADINFO, tids[i], &th, sizeof(th)) != (int)sizeof(th))
					continue;
				int r = th.pth_run_state == 1;
				trun += r;
				if (tids[i] == main_tid) {
					mst = r ? "run" : th.pth_run_state == 3 ? "wait" : th.pth_run_state == 4 ? "uwait" : "other";
					mcpu = th.pth_user_time + th.pth_system_time;
					nrun += r;
					nwait += !r;
				}
				thr[off++] = r ? 'R' : th.pth_run_state == 3 ? 'w' : th.pth_run_state == 4 ? 'U' : '.';
			}
			thr[off] = 0;
			nsamp++;
			last_t = now_s() - t0;
			dprintf(1, "@@PERF wg s t=%.2f faults=%d pageins=%d cow=%d msg_sent=%d msg_recv=%d sc_mach=%d sc_unix=%d "
			    "csw=%d user_ms=%llu sys_ms=%llu threads=%d running=%d main=%s main_cpu_ms=%llu thr=%s\n", last_t,
			    ti.pti_faults, ti.pti_pageins, ti.pti_cow_faults, ti.pti_messages_sent, ti.pti_messages_received,
			    ti.pti_syscalls_mach, ti.pti_syscalls_unix, ti.pti_csw,
			    (unsigned long long)(ti.pti_total_user / 1000000), (unsigned long long)(ti.pti_total_system / 1000000),
			    ti.pti_threadnum, trun, mst, (unsigned long long)(mcpu / 1000000), thr);
			prev = ti;
			usleep((unsigned)gap_ms * 1000);
		}
		int nb = snap_all(pids, cap, wb);
		t_last = now_s();
		double wall = t_last - t_found;
		dprintf(1, "@@PERF wg end window=%d pid=%d alive=%d wall_s=%.2f samples=%d main_run=%d main_wait=%d "
		    "faults=%d msg_sent=%d sc_mach=%d sc_unix=%d cpu_ms=%llu\n", w, pid, alive, wall, nsamp, nrun, nwait,
		    prev.pti_faults, prev.pti_messages_sent, prev.pti_syscalls_mach, prev.pti_syscalls_unix,
		    (unsigned long long)((prev.pti_total_user + prev.pti_total_system) / 1000000));
		/* top 15 processes by CPU over the window (new processes count from 0) */
		for (int k = 0; k < 15; k++) {
			int bi2 = -1;
			uint64_t best = 0;
			int bf = 0;
			for (int j = 0; j < nb; j++) {
				uint64_t base0 = 0;
				int f0 = 0;
				for (int i = 0; i < na; i++)
					if (wa[i].pid == wb[j].pid) {
						base0 = wa[i].cpu;
						f0 = wa[i].faults;
						break;
					}
				if (wb[j].cpu >= base0 && wb[j].cpu - base0 > best) {
					best = wb[j].cpu - base0;
					bi2 = j;
					bf = wb[j].faults - f0;
				}
			}
			if (bi2 < 0 || best < 1000000)
				break;
			dprintf(1, "@@PERF wg top window=%d %s pid=%d cpu_ms=%llu faults=%d\n", w, wb[bi2].nm, wb[bi2].pid,
			    (unsigned long long)(best / 1000000), bf);
			wb[bi2].cpu = 0;   /* taken */
			for (int i = 0; i < na; i++)
				if (wa[i].pid == wb[bi2].pid)
					wa[i].cpu = 0;
		}
	}
	return 0;
}

/* ---- faultsamp proc PID SECS [GAP_MS [DUMP]]: one process's faults (P-PERF19, iconservicesagent) ---- */
#define PROC_PIDREGIONINFO 7
#define NPG (1 << 17)
static struct { uint64_t pg; uint32_t n, w, tag, used; } pgt[NPG];   /* sampled pages: fault count per page */
#define NRG 4096
static struct { uint64_t start, size; uint32_t tag, obj, n, w, np, sm, first, last, objchg; } rgs[NRG];
static int nrgs;
#define NWR 16384
struct wreg { uint64_t start, size; uint32_t tag, obj; };
static struct wreg wa_[NWR], wb_[NWR];

static uint32_t pg_add(uint64_t pg, int w, uint32_t tag)
{
	uint32_t h = (uint32_t)((pg * 0x9E3779B97F4A7C15ULL) >> 47) & (NPG - 1);
	for (uint32_t i = 0; i < NPG; i++, h = (h + 1) & (NPG - 1)) {
		if (!pgt[h].used) {
			pgt[h].used = 1;
			pgt[h].pg = pg;
			pgt[h].tag = tag;
		}
		if (pgt[h].pg == pg) {
			pgt[h].n++;
			pgt[h].w += (uint32_t)w;
			return pgt[h].n;
		}
	}
	return 0;
}

/* walk the task's regions (skipping the shared region), per-tag totals; returns the count stored in out */
static int region_walk(int pid, struct wreg *out, int burst)
{
	struct proc_regioninfo ri;
	uint64_t a = 0;
	int n = 0;
	static uint64_t tsz[256], tres[256], tswp[256], tdirty[256];
	static uint32_t tcnt[256];
	memset(tsz, 0, sizeof(tsz));
	memset(tres, 0, sizeof(tres));
	memset(tswp, 0, sizeof(tswp));
	memset(tdirty, 0, sizeof(tdirty));
	memset(tcnt, 0, sizeof(tcnt));
	for (int guard = 0; guard < 200000; guard++) {
		if (proc_pidinfo(pid, PROC_PIDREGIONINFO, a, &ri, sizeof(ri)) <= 0)
			break;
		if (ri.pri_address >= SR_BASE && ri.pri_address < SR_BASE + SR_SIZE) {
			a = SR_BASE + SR_SIZE;
			continue;
		}
		uint32_t t = ri.pri_user_tag & 255;
		tcnt[t]++;
		tsz[t] += ri.pri_size;
		tres[t] += ri.pri_pages_resident;
		tswp[t] += ri.pri_pages_swapped_out;
		tdirty[t] += ri.pri_pages_dirtied;
		if (n < NWR) {
			out[n].start = ri.pri_address;
			out[n].size = ri.pri_size;
			out[n].tag = t;
			out[n].obj = ri.pri_obj_id;
			n++;
		}
		a = ri.pri_address + ri.pri_size;
	}
	for (int t = 0; t < 256; t++)
		if (tcnt[t])
			dprintf(1, "@@PERF fp regions burst=%d tag=%d n=%u vsize_kb=%llu resident_kb=%llu swapped_kb=%llu "
			    "dirtied_kb=%llu\n", burst, t, tcnt[t], (unsigned long long)(tsz[t] >> 10),
			    (unsigned long long)(tres[t] * 4), (unsigned long long)(tswp[t] * 4), (unsigned long long)(tdirty[t] * 4));
	return n;
}

/* regions of a that are not in b (same start, size and object) */
static int region_diff(const struct wreg *a, int na, const struct wreg *b, int nb, uint32_t *bytag, uint64_t *kb)
{
	int d = 0, j = 0;
	for (int i = 0; i < na; i++) {
		while (j < nb && b[j].start < a[i].start)
			j++;
		if (j < nb && b[j].start == a[i].start && b[j].size == a[i].size && b[j].obj == a[i].obj)
			continue;
		d++;
		bytag[a[i].tag]++;
		*kb += a[i].size >> 10;
	}
	return d;
}

static int cmd_proc(int pid, int secs, int gap_ms, int dump)
{
	uint64_t rec[32][3];
	struct proc_regionwithpathinfo rp;
	const struct proc_regioninfo *ri = &rp.prp_prinfo;
	struct proc_taskinfo ti0, ti, tl;
	uint32_t tagn[256][3];   /* [0] all, [1] write, [2] repeat (page sampled before) */
	uint32_t n32 = 32, kinds[NKIND] = { 0 };
	uint64_t bursts = 0, recs = 0, other = 0, repeats = 0, objchg = 0;
	int nwa = 0, nwb, walks = 0;
	char nm[33];

	if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti0, sizeof(ti0)) != (int)sizeof(ti0)) {
		dprintf(1, "@@PERF fp error pid %d not found\n", pid);
		return 1;
	}
	if (proc_name(pid, nm, sizeof(nm)) <= 0)
		cpy(nm, "?", 2);
	memset(tagn, 0, sizeof(tagn));
	tl = ti0;
	if (sysctlbyname("machdep.um.fault_log", NULL, NULL, &n32, sizeof(n32)) != 0) {
		dprintf(1, "@@PERF fp error machdep.um.fault_log arm errno=%d\n", errno);
		return 1;
	}
	dprintf(1, "@@PERF fp start pid=%d name=%s secs=%d gap_ms=%d faults=%d pageins=%d cow=%d cpu_ms=%llu\n", pid, nm,
	    secs, gap_ms, ti0.pti_faults, ti0.pti_pageins, ti0.pti_cow_faults,
	    (unsigned long long)((ti0.pti_total_user + ti0.pti_total_system) / 1000000));
	nwa = region_walk(pid, wa_, 0);
	double t0 = now_s(), t, next_walk = 5, next_task = 1;
	while ((t = now_s() - t0) < secs) {
		(void)sysctlbyname("machdep.um.fault_log", NULL, NULL, &n32, sizeof(n32));
		usleep(5000);
		size_t len = sizeof(rec);
		if (sysctlbyname("machdep.um.fault_log", rec, &len, NULL, 0) != 0)
			continue;
		bursts++;
		int nr = (int)(len / sizeof(rec[0]));
		for (int i = 0; i < nr; i++) {
			if ((int)rec[i][0] != pid) {
				other++;
				continue;
			}
			uint64_t va = rec[i][1];
			int write = (rec[i][2] & 2) != 0, np = (rec[i][2] >> 8) & 1, k;
			recs++;
			int r = proc_pidinfo(pid, PROC_PIDREGIONPATHINFO, va, &rp, sizeof(rp));
			int vn = r > 0 && rp.vip_path[0] != 0;
			uint32_t tag = r > 0 ? (ri->pri_user_tag & 255) : 255;
			if (r <= 0)
				k = K_GONE;
			else if (va < ri->pri_address || va >= ri->pri_address + ri->pri_size)
				k = K_TRANSIENT;
			else if (va >= SR_BASE && va < SR_BASE + SR_SIZE)
				k = ri->pri_user_tag == 32 ? (write ? 2 : 0) : 1 + write;
			else if (vn)
				k = 3 + write;
			else if (ri->pri_user_tag == 0)
				k = 5 + write;
			else if (np)
				k = 7 + write;
			else
				k = write ? 9 : 10;
			kinds[k]++;
			uint32_t pn = pg_add(va >> 12, write, tag);
			tagn[tag][0]++;
			tagn[tag][1] += (uint32_t)write;
			if (pn > 1) {
				repeats++;
				tagn[tag][2]++;
			}
			if (dump > 0) {
				dump--;
				dprintf(1, "@@PERF fp raw t=%.2f va=0x%llx acc=%llu np=%d k=%s tag=%u start=0x%llx size=0x%llx prot=%u "
				    "sm=%u obj=0x%x shd=%u res=%u swp=%u dirty=%u seen=%u path=%s\n", now_s() - t0,
				    (unsigned long long)va, (unsigned long long)(rec[i][2] & 0xffff), np, kname[k], tag,
				    r > 0 ? (unsigned long long)ri->pri_address : 0ULL, r > 0 ? (unsigned long long)ri->pri_size : 0ULL,
				    r > 0 ? ri->pri_protection : 0, r > 0 ? ri->pri_share_mode : 0, r > 0 ? ri->pri_obj_id : 0,
				    r > 0 ? ri->pri_shadow_depth : 0, r > 0 ? ri->pri_pages_resident : 0,
				    r > 0 ? ri->pri_pages_swapped_out : 0, r > 0 ? ri->pri_pages_dirtied : 0, pn,
				    vn ? rp.vip_path : "-");
			}
			if (r <= 0 || k == K_TRANSIENT)
				continue;
			int g = 0;
			for (; g < nrgs; g++)
				if (rgs[g].start == ri->pri_address)
					break;
			if (g == nrgs) {
				if (nrgs == NRG)
					continue;
				nrgs++;
				rgs[g].start = ri->pri_address;
				rgs[g].size = ri->pri_size;
				rgs[g].tag = tag;
				rgs[g].obj = ri->pri_obj_id;
				rgs[g].sm = ri->pri_share_mode;
				rgs[g].first = (uint32_t)t;
			} else if (rgs[g].obj != ri->pri_obj_id || rgs[g].size != ri->pri_size) {
				rgs[g].objchg++;   /* same start, new object or size: unmapped and mapped again */
				objchg++;
				rgs[g].obj = ri->pri_obj_id;
				rgs[g].size = ri->pri_size;
				rgs[g].tag = tag;
			}
			rgs[g].n++;
			rgs[g].w += (uint32_t)write;
			rgs[g].np += (uint32_t)np;
			rgs[g].last = (uint32_t)t;
		}
		t = now_s() - t0;
		if (t >= next_task) {
			next_task += 1;
			if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) == (int)sizeof(ti)) {
				dprintf(1, "@@PERF fp sec t=%.0f faults=%d pageins=%d cow=%d cpu_ms=%llu msgs=%d sc_unix=%d sc_mach=%d "
				    "rss_kb=%llu\n", t, ti.pti_faults - tl.pti_faults, ti.pti_pageins - tl.pti_pageins,
				    ti.pti_cow_faults - tl.pti_cow_faults,
				    (unsigned long long)((ti.pti_total_user + ti.pti_total_system - tl.pti_total_user -
				    tl.pti_total_system) / 1000000), ti.pti_messages_sent - tl.pti_messages_sent,
				    ti.pti_syscalls_unix - tl.pti_syscalls_unix, ti.pti_syscalls_mach - tl.pti_syscalls_mach,
				    (unsigned long long)(ti.pti_resident_size >> 10));
				tl = ti;
			}
		}
		if (t >= next_walk) {
			next_walk += 5;
			uint32_t newt[256], gonet[256];
			uint64_t newkb = 0, gonekb = 0;
			memset(newt, 0, sizeof(newt));
			memset(gonet, 0, sizeof(gonet));
			nwb = region_walk(pid, wb_, ++walks);
			int nn = region_diff(wb_, nwb, wa_, nwa, newt, &newkb);
			int ng = region_diff(wa_, nwa, wb_, nwb, gonet, &gonekb);
			char b[1024];
			int o = snprintf(b, sizeof(b), "@@PERF fp churn t=%.0f regions=%d new=%d (%llu KiB) gone=%d (%llu KiB) new_by_tag",
			    t, nwb, nn, (unsigned long long)newkb, ng, (unsigned long long)gonekb);
			for (int q = 0; q < 256 && o < (int)sizeof(b) - 16; q++)
				if (newt[q])
					o += snprintf(b + o, sizeof(b) - (size_t)o, " %d:%u", q, newt[q]);
			dprintf(1, "%s\n", b);
			memcpy(wa_, wb_, sizeof(wa_[0]) * (size_t)nwb);
			nwa = nwb;
		}
		if (gap_ms > 5)
			usleep((unsigned)(gap_ms - 5) * 1000);
	}
	if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != (int)sizeof(ti))
		ti = tl;
	dprintf(1, "@@PERF fp total secs=%d bursts=%llu recs=%llu other_pid_recs=%llu repeats=%llu objchg=%llu faults=%d "
	    "pageins=%d cow=%d cpu_ms=%llu\n", secs, (unsigned long long)bursts, (unsigned long long)recs,
	    (unsigned long long)other, (unsigned long long)repeats, (unsigned long long)objchg, ti.pti_faults - ti0.pti_faults,
	    ti.pti_pageins - ti0.pti_pageins, ti.pti_cow_faults - ti0.pti_cow_faults,
	    (unsigned long long)((ti.pti_total_user + ti.pti_total_system - ti0.pti_total_user - ti0.pti_total_system) / 1000000));
	for (int k = 0; k < NKIND; k++)
		if (kinds[k])
			dprintf(1, "@@PERF fp kind %s n=%u\n", kname[k], kinds[k]);
	for (int q = 0; q < 256; q++)
		if (tagn[q][0])
			dprintf(1, "@@PERF fp tag %d n=%u write=%u repeat=%u\n", q, tagn[q][0], tagn[q][1], tagn[q][2]);
	/* page repeat histogram over the sampled pages */
	uint32_t h1 = 0, h2 = 0, h3 = 0, h5 = 0, h10 = 0, distinct = 0;
	for (uint32_t i = 0; i < NPG; i++) {
		if (!pgt[i].used)
			continue;
		distinct++;
		uint32_t c = pgt[i].n;
		if (c == 1)
			h1++;
		else if (c == 2)
			h2++;
		else if (c <= 4)
			h3++;
		else if (c <= 9)
			h5++;
		else
			h10++;
	}
	dprintf(1, "@@PERF fp pages distinct=%u once=%u twice=%u x3-4=%u x5-9=%u x10+=%u\n", distinct, h1, h2, h3, h5, h10);
	for (int top = 0; top < 20; top++) {   /* top pages by count (selection; pgt is cleared as we go) */
		uint32_t bi = 0, bn = 0;
		for (uint32_t i = 0; i < NPG; i++)
			if (pgt[i].used && pgt[i].n > bn) {
				bn = pgt[i].n;
				bi = i;
			}
		if (bn < 2)
			break;
		dprintf(1, "@@PERF fp toppage va=0x%llx n=%u write=%u tag=%u\n", (unsigned long long)(pgt[bi].pg << 12), bn,
		    pgt[bi].w, pgt[bi].tag);
		pgt[bi].n = 0;
	}
	for (int top = 0; top < 30; top++) {   /* top regions by sampled faults */
		int bi = -1;
		uint32_t bn = 0;
		for (int g = 0; g < nrgs; g++)
			if (rgs[g].n > bn) {
				bn = rgs[g].n;
				bi = g;
			}
		if (bi < 0)
			break;
		dprintf(1, "@@PERF fp topregion start=0x%llx size_kb=%llu tag=%u sm=%u n=%u write=%u np=%u objchg=%u first=%u last=%u\n",
		    (unsigned long long)rgs[bi].start, (unsigned long long)(rgs[bi].size >> 10), rgs[bi].tag, rgs[bi].sm, bn,
		    rgs[bi].w, rgs[bi].np, rgs[bi].objchg, rgs[bi].first, rgs[bi].last);
		rgs[bi].n = 0;
	}
	return 0;
}

/* ---- faultsamp mmapcoh PATH [PAGES]: are a file's mappings coherent with each other and with pread/pwrite? ----
 * iconservicesagent maps its store.index twice (r-- SM=COW and rw- shared); this checks, on the file system of PATH,
 * that a store through a MAP_SHARED rw mapping shows up in a second MAP_SHARED mapping, in an untouched-since-read
 * MAP_PRIVATE mapping and in pread, and that a pwrite shows up in all three mappings. */
ssize_t pread(int, void *, size_t, off_t);
ssize_t pwrite(int, const void *, size_t, off_t);
int msync(void *, size_t, int);
#define MS_SYNC_ 0x0010
static int coh_count(const volatile unsigned char *m, int pages, unsigned char v)
{
	int n = 0;
	for (int i = 0; i < pages; i++)
		n += m[(size_t)i * 4096 + 17] == v;
	return n;
}
static int coh_pread(int fd, int pages, unsigned char v)
{
	int n = 0;
	unsigned char b[32];
	for (int i = 0; i < pages; i++)
		if (pread(fd, b, sizeof(b), (off_t)i * 4096) == (ssize_t)sizeof(b))
			n += b[17] == v;
	return n;
}
static int cmd_mmapcoh(const char *path, int pages)
{
	size_t sz = (size_t)pages * 4096;
	int fd = open(path, O_RDWR | O_CREAT, 0644);
	if (fd < 0) {
		dprintf(1, "@@PERF coh error open %s errno=%d\n", path, errno);
		return 1;
	}
	if (ftruncate(fd, (off_t)sz) != 0) {
		dprintf(1, "@@PERF coh error ftruncate errno=%d\n", errno);
		return 1;
	}
	unsigned char *z = malloc(4096);
	if (z == NULL)
		return 1;
	memset(z, 0, 4096);
	for (int i = 0; i < pages; i++)
		(void)pwrite(fd, z, 4096, (off_t)i * 4096);
	volatile unsigned char *ws = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	volatile unsigned char *rs = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
	volatile unsigned char *rp = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
	if ((void *)ws == MAP_FAILED || (void *)rs == MAP_FAILED || (void *)rp == MAP_FAILED) {
		dprintf(1, "@@PERF coh error mmap errno=%d\n", errno);
		return 1;
	}
	dprintf(1, "@@PERF coh start path=%s pages=%d (first touch: rs=%d rp=%d zero pages)\n", path, pages,
	    coh_count(rs, pages, 0), coh_count(rp, pages, 0));
	int bad = 0;
	for (int r = 1; r <= 3; r++) {
		unsigned char v = (unsigned char)(0x40 + r), u = (unsigned char)(0x80 + r);
		for (int i = 0; i < pages; i++)
			ws[(size_t)i * 4096 + 17] = v;
		int a = coh_count(rs, pages, v), b = coh_count(rp, pages, v), c = coh_pread(fd, pages, v);
		(void)msync((void *)ws, sz, MS_SYNC_);
		int c2 = coh_pread(fd, pages, v);
		dprintf(1, "@@PERF coh round=%d store-via-shared: shared2=%d private=%d pread=%d pread_after_msync=%d of %d\n", r, a,
		    b, c, c2, pages);
		bad += (a != pages) + (b != pages) + (c2 != pages);
		unsigned char w[32];
		memset(w, u, sizeof(w));
		for (int i = 0; i < pages; i++)
			(void)pwrite(fd, w, sizeof(w), (off_t)i * 4096);
		int d = coh_count(ws, pages, u), e = coh_count(rs, pages, u), f = coh_count(rp, pages, u);
		dprintf(1, "@@PERF coh round=%d pwrite: shared_rw=%d shared2=%d private=%d of %d\n", r, d, e, f, pages);
		bad += (d != pages) + (e != pages) + (f != pages);
	}
	dprintf(1, "@@PERF coh result %s mismatched_checks=%d\n", bad ? "INCOHERENT" : "coherent", bad);
	close(fd);
	return 0;
}

/* ---- faultsamp mem: per-process memory (P-PERF20, wired / anon breakdown of a GUI guest) ---- */
struct rusage_info_v1_ {
	unsigned char ri_uuid[16];
	uint64_t ri_user_time, ri_system_time, ri_pkg_idle_wkups, ri_interrupt_wkups, ri_pageins, ri_wired_size,
	    ri_resident_size, ri_phys_footprint, ri_proc_start_abstime, ri_proc_exit_abstime, ri_child_user_time,
	    ri_child_system_time, ri_child_pkg_idle_wkups, ri_child_interrupt_wkups, ri_child_pageins,
	    ri_child_elapsed_abstime;
};
int proc_pid_rusage(int, int, void *);

static int cmd_mem(void)
{
	int cap = 4096, *pids = malloc(sizeof(int) * (size_t)cap);
	if (pids == NULL)
		return 1;
	int n = proc_listallpids(pids, cap * (int)sizeof(int));
	uint64_t tfp = 0, tw = 0, tanon = 0, tswp = 0;
	for (int i = 0; i < n; i++) {
		struct rusage_info_v1_ ru;
		char nm[33];
		memset(&ru, 0, sizeof(ru));
		if (proc_pid_rusage(pids[i], 1, &ru) != 0)
			continue;
		if (proc_name(pids[i], nm, sizeof(nm)) <= 0)
			cpy(nm, "?", 2);
		/* outside the shared region, region resident / compressed pages (object counts, not pmap mappings): tagged
		   anonymous memory (malloc, stacks, ...) by share mode (private = SM_PRIVATE / SM_PRIVATE_ALIASED: owned
		   by this task alone, additive across tasks; cow = SM_COW: shared with a fork parent or child until
		   written; shared = SM_SHARED / SM_TRUESHARED / SM_SHARED_ALIASED: shared memory, counted in every
		   mapper), untagged private resident pages (untagged anonymous, DAX file COW copies), user-wired pages */
		struct proc_regioninfo ri;
		uint64_t a = 0, ap = 0, ac = 0, as = 0, sp = 0, so = 0, ures = 0, uw = 0;
		for (int guard = 0; guard < 200000; guard++) {
			if (proc_pidinfo(pids[i], PROC_PIDREGIONINFO, a, &ri, sizeof(ri)) <= 0)
				break;
			if (ri.pri_address >= SR_BASE && ri.pri_address < SR_BASE + SR_SIZE) {
				a = SR_BASE + SR_SIZE;
				continue;
			}
			uint32_t sm = ri.pri_share_mode;
			int priv = sm == 2 || sm == 6, cow = sm == 1;
			if (priv)
				sp += ri.pri_pages_swapped_out;
			else
				so += ri.pri_pages_swapped_out;
			uw += ri.pri_user_wired_count ? ri.pri_pages_resident : 0;
			if (ri.pri_user_tag != 0) {
				if (priv)
					ap += ri.pri_pages_resident;
				else if (cow)
					ac += ri.pri_pages_resident;
				else
					as += ri.pri_pages_resident;
			} else if (priv || cow) {
				ures += ri.pri_pages_resident;
			}
			a = ri.pri_address + ri.pri_size;
		}
		dprintf(1, "@@PERF fm proc %d %s footprint_kb=%llu wired_kb=%llu resident_kb=%llu anon_priv_kb=%llu "
		    "anon_cow_kb=%llu anon_shared_kb=%llu untagged_priv_res_kb=%llu compressed_priv_kb=%llu "
		    "compressed_other_kb=%llu user_wired_res_kb=%llu\n", pids[i], nm,
		    (unsigned long long)(ru.ri_phys_footprint >> 10), (unsigned long long)(ru.ri_wired_size >> 10),
		    (unsigned long long)(ru.ri_resident_size >> 10), (unsigned long long)(ap * 4),
		    (unsigned long long)(ac * 4), (unsigned long long)(as * 4), (unsigned long long)(ures * 4),
		    (unsigned long long)(sp * 4), (unsigned long long)(so * 4), (unsigned long long)(uw * 4));
		tfp += ru.ri_phys_footprint;
		tw += ru.ri_wired_size;
		tanon += ap * 4096;
		tswp += sp * 4096;
	}
	dprintf(1, "@@PERF fm total procs=%d footprint_kb=%llu wired_kb=%llu anon_priv_kb=%llu compressed_priv_kb=%llu\n",
	    n, (unsigned long long)(tfp >> 10), (unsigned long long)(tw >> 10), (unsigned long long)(tanon >> 10),
	    (unsigned long long)(tswp >> 10));
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "mem") == 0)
		return cmd_mem();
	if (argc > 2 && strcmp(argv[1], "mmapcoh") == 0)
		return cmd_mmapcoh(argv[2], argc > 3 ? (int)strtol(argv[3], NULL, 10) : 16);
	if (argc > 3 && strcmp(argv[1], "proc") == 0)
		return cmd_proc((int)strtol(argv[2], NULL, 10), (int)strtol(argv[3], NULL, 10),
		    argc > 4 ? (int)strtol(argv[4], NULL, 10) : 20, argc > 5 ? (int)strtol(argv[5], NULL, 10) : 0);
	if (argc > 3 && strcmp(argv[1], "watch") == 0)
		return cmd_watch(argv[2], (int)strtol(argv[3], NULL, 10), argc > 4 ? (int)strtol(argv[4], NULL, 10) : 100,
		    argc > 5 ? (int)strtol(argv[5], NULL, 10) : 1, argc > 6 ? (int)strtol(argv[6], NULL, 10) : 300,
		    argc > 7 ? argv[7] : NULL);
	if (argc > 2 && strcmp(argv[1], "run") == 0)
		return cmd_run((int)strtol(argv[2], NULL, 10), argc > 3 ? (int)strtol(argv[3], NULL, 10) : 50,
		    argc > 4 ? (int)strtol(argv[4], NULL, 10) : 0);
	if (argc > 1 && strcmp(argv[1], "tasks") == 0)
		return cmd_tasks();
	if (argc > 1 && strcmp(argv[1], "stats") == 0)
		return cmd_stats();
	dprintf(2, "usage: faultsamp run SECS [GAP_MS] | tasks | stats | watch NAME SECS [GAP_MS [NWIN [MAXWAIT [TAG]]]] | "
	    "proc PID SECS [GAP_MS [DUMP]] | mmapcoh PATH [PAGES] | mem\n");
	return 2;
}
