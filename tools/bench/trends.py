#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""trends.py RESULTS.jsonl TRENDS.md: the performance dashboard, regenerated from scratch/perf/results.jsonl.

Guest runs are grouped by (kernel sha256, host sha256, SKAS mode, profile); each cell is the median over the group's
successful runs, with [min-max] when there is more than one. The native Linux reference (tools/bench/native.sh) is the
last column of the runtime table, and the ratio column is guest/native (time) or native/guest (throughput) for the
newest group. Every number comes from a JSON record; the records carry the exact commands (meta.command).
"""
import json, os, re, statistics, sys, time

BOOT = ["kernel_entry", "init_done", "launchd", "iokit_daemon", "iokit_quiet", "shell", "quiet", "en0", "cmd_end", "host_exit"]
MEM = [  # (label, path in a mem sample, divisor to MiB)
    ("cgroup memory.current", ("cgroup", "current_kb")),
    ("cgroup memory.peak", ("cgroup", "peak_kb")),
    ("cgroup anon", ("cgroup", "anon_kb")),
    ("cgroup shmem (guest RAM)", ("cgroup", "shmem_kb")),
    ("cgroup file", ("cgroup", "file_kb")),
    ("cgroup pagetables", ("cgroup", "pagetables_kb")),
    ("cgroup slab_unreclaimable", ("cgroup", "slab_unreclaimable_kb")),
    ("cgroup kernel_stack", ("cgroup", "kernel_stack_kb")),
    ("RAM memfd allocated", ("memfd_alloc_kb",)),
    ("  of it guest RAM range", ("memfd_split", "ram_kb")),
    ("  of it after RAM (slide window)", ("memfd_split", "after_ram_kb")),
    ("kernel proc Pss", ("kernel", "Pss")),
    ("kernel proc VmRSS", ("kernel", "VmRSS")),
    ("kernel proc VmPTE", ("kernel", "VmPTE")),
    ("stubs Pss (sum)", ("stubs", "Pss")),
    ("stubs Rss (sum)", ("stubs", "Rss")),
    ("stubs VmPTE (sum)", ("stubs", "VmPTE")),
]
COUNTS = [("stub processes", ("stubs", "count")), ("stub VMAs", ("stubs", "vmas")),
          ("stub RAM VMAs", ("stubs", "ram_vmas")), ("stub DAX file VMAs", ("stubs", "file_vmas")),
          ("stub 2 MiB regions (pmd2m)", ("stubs", "pmd2m")), ("kernel proc VMAs", ("kernel", "vmas"))]
VMSTAT = ["Pages_free", "Pages_active", "Pages_inactive", "Pages_wired_down", "File-backed_pages", "Anonymous_pages",
          "Pages_stored_in_compressor", "Pages_occupied_by_compressor", "Pages_purgeable"]
HIGHER_BETTER = {"MB/s"}


def on_lane(r, src):
    """the boot ran on the pinned timing lane (bootslot XNU_UM_BOOT_TIMED, from 2026-12-23 ~17:00): bench.sh's
    lane meta, or the "timing lane acquired" line in the run's driver.log (bench.sh copies from before the meta)"""
    m = r.get("meta") or {}
    if m.get("lane"):
        return True
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(src)), "runs", m.get("id", "-"), "driver.log")) as f:
            return re.search(r"bootslot: (wide )?timing lane (\d+ )?acquired", f.read()) is not None
    except OSError:
        return False


def lane_kind(r, src):
    """"wide" (bootslot XNU_UM_BOOT_TIMED=wide: both lanes, 4 physical cores), "lane" (one timing lane, 2 physical
    cores) or "" (unpinned): desktop rows on different lanes are not comparable"""
    m = r.get("meta") or {}
    if m.get("lane") == "wide":
        return "wide"
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(src)), "runs", m.get("id", "-"), "driver.log")) as f:
            if "bootslot: wide timing lane acquired" in f.read():
                return "wide"
    except OSError:
        pass
    return "lane" if on_lane(r, src) else ""


def stack_cap(r):
    """the run's xnu-um layer (date-time of its name; UMMetal.bundle from xnu-um-20261223-223150) and the container
    memory cap override (XNU_UM_JOB_MB; run-macos default MEM+1536 = 2560 MiB for GUI at MEM=1G)"""
    m = r.get("meta") or {}
    lay = re.search(r"layer/xnu-um-(\d{8}-\d{6})", m.get("lowers") or "")
    return (lay.group(1)[4:] if lay else "?"), (m.get("job_mb") or "default")


NM_ON_HOSTS = ("1fa48f3390e0",)   # shared host with N:M uthreads on by default (coordinator 2026-12-23 23:40)


def nm_mark(rs):
    """' (N:M on)' when any run used an N:M-on host without XNU_UM_SKAS_NM=0 (cold launches 1.5-2.4x slower)"""
    for r in rs:
        h = (get(r.get("images") or {}, ("host", "sha256")) or "")[:12]
        m = r["meta"]
        if h in NM_ON_HOSTS and "XNU_UM_SKAS_NM=0" not in (m.get("command") or "") + (m.get("extra_env") or ""):
            return " (N:M on)"
    return ""


def get(d, path):
    for p in path:
        if not isinstance(d, dict) or p not in d:
            return None
        d = d[p]
    return d


def cell(vals, fmt="%.1f"):
    vals = [v for v in vals if v is not None]
    if not vals:
        return "-"
    m = statistics.median(vals)
    if len(vals) == 1:
        return fmt % m
    return (fmt % m) + " [" + (fmt % min(vals)) + "-" + (fmt % max(vals)) + "]"


def main():
    src, dst = sys.argv[1], sys.argv[2]
    recs = []
    with open(src) as f:
        for line in f:
            line = line.strip()
            if line:
                try:
                    recs.append(json.loads(line))
                except ValueError:
                    pass
    guests = [r for r in recs if r.get("type") == "guest" and r.get("meta", {}).get("profile") != "warmup"]
    # a record without the VM's image hashes means the monitor never found the VM's processes (no memory samples)
    unseen = [r["meta"].get("id") for r in guests if not get(r, ("images", "kernel", "sha256"))]
    guests = [r for r in guests if get(r, ("images", "kernel", "sha256"))]
    # excluded.tsv next to the results file: "run id<TAB>reason" for runs known to be perturbed (e.g. a second guest)
    excl = {}
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(src)), "excluded.tsv")) as f:
            for line in f:
                i, _, why = line.rstrip("\n").partition("\t")
                if i and not i.startswith("#"):
                    excl[i] = why
    except OSError:
        pass
    # the monitor saw another perf guest up during the run (contention samples from 5 s to cmd_end). Profiling boots
    # are left to excluded.tsv: their own perf recorder containers (xnu-um-perf-rec-*) were counted before 06:58 UTC.
    # Timing-lane runs are not excluded: since 2026-12-23 20:40 there is no global guest lock, two lane boots run at
    # once on disjoint pinned cpus by design (bootslot), and their isolation is the lane.
    for r in guests:
        end = get(r, ("boot", "cmd_end")) or 1e9
        if r["meta"].get("profile") != "prof" and r["meta"].get("id") not in excl and not on_lane(r, src) and any(
                c.get("other_perf_vms") and 5 <= (c.get("t") or 0) <= end for c in (r.get("contention") or [])):
            excl[r["meta"].get("id")] = "another perf guest was up during the run (monitor contention samples)"
    excluded = [(r["meta"].get("id"), excl[r["meta"].get("id")]) for r in guests if r["meta"].get("id") in excl]
    guests = [r for r in guests if r["meta"].get("id") not in excl]
    natives = [r for r in recs if r.get("type") == "native" and r.get("ok")]
    groups = {}
    for r in guests:
        img = r.get("images") or {}
        key = ((get(img, ("kernel", "sha256")) or "?")[:12], (get(img, ("host", "sha256")) or "?")[:12],
               r["meta"].get("mode", "?"), r["meta"].get("profile", "?"),
               # mem and cpus in the key (P-PERF27: a GUI desktop at 1G is memory-short, 10-27% slower launches than
               # 2G): runs of different sizes never share a column
               " ".join(x for x in (r["meta"].get("bootargs_extra", ""), r["meta"].get("extra_env", ""),
                                    "mem=%s cpus=%s" % (r["meta"].get("mem", "?"), r["meta"].get("cpus", "?"))) if x))
        groups.setdefault(key, []).append(r)
    for k, rs in groups.items():   # refuse to pool across sizes (guard for a future key change)
        sizes = {(r["meta"].get("mem"), r["meta"].get("cpus")) for r in rs}
        if len(sizes) > 1:
            sys.exit("trends: column %s mixes mem/cpus %s; refusing to compare across sizes" % (k[:2], sorted(map(str, sizes))))
    order = sorted(groups, key=lambda k: min(x["ts"] for x in groups[k]))
    cols = [(k, [r for r in groups[k] if r.get("ok")], groups[k]) for k in order]
    out = ["# xnu-um performance trends", "",
           "Generated by `tools/bench/trends.py` from `scratch/perf/results.jsonl` at %s (%d guest runs, %d native)." % (
               time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime()), len(guests), len(natives)),
           "Each cell: median over successful runs [min-max]. Columns: kernel sha256 / host sha256 (12 hex), SKAS mode,",
           "profile, runs ok/total, first run time. All numbers are host-verified by `tools/bench/bench.sh` (command per",
           "run in each record's `meta.command`); times are seconds from the host xnu-um process start.", ""]
    hdr = ["metric"] + ["k %s<br>h %s<br>%s %s%s<br>%d/%d %s" % (k[0], k[1], k[2], k[3], ("<br>" + k[4]) if k[4] else "",
                                                                 len(ok), len(al),
                                                               min(x["ts"] for x in al)[5:16]) for k, ok, al in cols]

    # history of the shared images: one row per (kernel, host) pair that ran unpinned (xnu/out + host/build), ring/full,
    # no extra args, in the order they were first measured (watch.sh measures each promotion), with contention notes
    hist = {}
    for r in guests:
        m = r["meta"]
        if (m.get("kernel_arg") == "xnu/out/xnu-um.kernel" and m.get("hostbin_arg") == "host/build/x86_64/xnu-um" and
                m.get("mode") == "ring" and m.get("profile") == "full" and not m.get("bootargs_extra") and
                not m.get("extra_env")):
            img = r.get("images") or {}
            hist.setdefault(((get(img, ("kernel", "sha256")) or "?")[:12], (get(img, ("host", "sha256")) or "?")[:12],
                             on_lane(r, src)),
                            []).append(r)
    if hist:
        def mic(rs, n, f="%.3g", scale=1.0):
            return cell([get(r, ("micro", n, "v")) / scale if get(r, ("micro", n, "v")) is not None else None
                         for r in rs], f)

        def loads(rs):
            v = [c["load1"] for r in rs for c in (r.get("contention") or []) if c.get("load1") is not None]
            v += [float(get(r, ("mem", t, "host_loadavg"))[0]) for r in rs for t in ("1", "2")
                  if get(r, ("mem", t, "host_loadavg"))]
            return cell(v, "%.1f") if v else "-"

        def others(rs):
            v = [c["other_vms"] for r in rs for c in (r.get("contention") or []) if c.get("other_vms") is not None]
            p = [c["other_perf_vms"] for r in rs for c in (r.get("contention") or []) if c.get("other_perf_vms")]
            return ("%s%s" % (cell(v, "%.0f"), "; other perf guest seen" if p else "")) if v else "not recorded"

        def timing(rs):
            if all(on_lane(r, src) for r in rs):
                if any(lane_kind(r, src) == "wide" for r in rs):
                    return "wide timing lane (8 pinned cpus)"
                return "timing lane (4 pinned cpus)"
            # AGENTS.md: times are only valid from boots that ran alone (XNU_UM_BOOT_EXCLUSIVE=1); load1 above 4 on
            # 16 cores means other guests shared the host
            v = [c["load1"] for r in rs for c in (r.get("contention") or []) if c.get("load1") is not None]
            v += [float(get(r, ("mem", t, "host_loadavg"))[0]) for r in rs for t in ("1", "2")
                  if get(r, ("mem", t, "host_loadavg"))]
            ex = all(r["meta"].get("exclusive") == "1" for r in rs)
            o = [c["other_vms"] for r in rs for c in (r.get("contention") or []) if c.get("other_vms") is not None]
            if ex and o and max(o) == 0:
                # alone; load1 is a 1-min average, so it still decays from the previous guests' load for a minute
                return "exclusive, no other VM (load1 %.1f-%.1f)" % (min(v), max(v)) if v else "exclusive, no other VM"
            if (o and max(o) > 0) or (v and max(v) > 4):
                return "CONTENDED (load1 up to %.1f, other VMs up to %s)" % (max(v) if v else 0, max(o) if o else "?")
            return ("exclusive" if ex else "not exclusive") + (", load1 <= %.1f" % max(v) if v else "")
        def private_mib(r):
            # memory.current minus the host page cache charged to this VM (file - shmem: shared host files, charged to
            # whichever VM touched them first) and reclaimable slab (dentries/inodes): the per-VM part that a change
            # in kernel or host can grow
            c = get(r, ("mem", "1", "cgroup"))
            if not c or c.get("current_kb") is None:
                return None
            return (c["current_kb"] - (c.get("file_kb", 0) - c.get("shmem_kb", 0)) - c.get("slab_reclaimable_kb", 0)) / 1024
        out.append("## Shared kernel/host history (one row per promotion measured; ring, full profile)")
        out.append("")
        out.append("| first run (UTC) | kernel | host | ok/runs | shell s | getppid us | pagefault us | fork ms | spawn ms | "
                   "stat us | find s | osascript ms | mem.current +30 MiB | private +30 MiB | load avg (1 min) | "
                   "other VMs up | bootslot wait s | timing |")
        out.append("|" + "---|" * 18)
        for key in sorted(hist, key=lambda k: min(r["ts"] for r in hist[k])):
            rs = hist[key]
            ok = [r for r in rs if r.get("ok")]
            out.append("| %s | %s | %s | %d/%d | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                min(r["ts"] for r in rs)[:16], key[0], key[1] + (" (lane)" if key[2] else "") + nm_mark(rs), len(ok), len(rs),
                cell([get(r, ("boot", "shell")) for r in ok], "%.2f"), mic(ok, "sys_getppid", scale=1000), mic(ok, "pagefault_anon", scale=1000),
                mic(ok, "fork_wait", scale=1000), mic(ok, "spawn_true"), mic(ok, "fs_stat", scale=1000),
                mic(ok, "find_system_xdev"),
                mic(ok, "launch_osascript"),
                cell([(get(r, ("mem", "1", "cgroup", "current_kb")) or 0) / 1024 if get(r, ("mem", "1", "cgroup",
                      "current_kb")) else None for r in ok], "%.0f"),
                cell([private_mib(r) for r in ok], "%.0f"),
                loads(ok), others(ok), cell([r.get("bootslot_waited_s") for r in ok], "%.0f"), timing(ok)))
        out.append("")
        out.append("Load average and other VMs come from the monitor's samples during each run (every 30 s, plus the "
                   "memory samples). A high load or another perf guest means the row's times are inflated: rows marked "
                   "CONTENDED (load1 above 4) are not valid for comparisons; since 2026-12-23 13:15 bench.sh boots run "
                   "alone (XNU_UM_BOOT_EXCLUSIVE=1), and from about 17:00 on the pinned timing lane (4 cpus, rows marked "
                   "\"(lane)\"): lane rows are a new baseline, not comparable with the unpinned rows above them. "
                   "private = memory.current - (file - shmem) - slab_reclaimable: without the shared host page cache "
                   "and dentry/inode slab, which are charged to whichever VM touched the files first.")
        out.append("")

    # logged-in desktop (tests/bench/guest/desktop.sh, GUI=1 AUTOLOGIN=1): app launch to first window and idle CPU
    desk = {}
    for r in guests:
        m = r["meta"]
        if "desktop.sh" in (m.get("cmd") or "") and r.get("micro"):
            img = r.get("images") or {}
            # before 2026-12-23 23:00 desktop.sh reported a launch with no window in 20 s as -1 ms: leave it out
            r = dict(r, micro={k: v for k, v in r["micro"].items()
                               if not (k.startswith("app_") and isinstance(v, dict) and (v.get("v") or 0) < 0)})
            desk.setdefault(((get(img, ("kernel", "sha256")) or "?")[:12], (get(img, ("host", "sha256")) or "?")[:12],
                             lane_kind(r, src), str(m.get("cpus") or "2")) + stack_cap(r), []).append(r)
    if desk and hist:   # mic() and timing() come from the history block
        def hostcpu(rs, f):
            v = []
            for r in rs:
                try:
                    with open(os.path.join(os.path.dirname(os.path.abspath(src)), "runs", r["meta"].get("id", "-"),
                                           "cpu-idle.json")) as fh:
                        ps = sorted(json.load(fh).get("cg_cpu_per_s") or [])
                except (OSError, ValueError):
                    continue
                if ps:
                    v.append(f(ps))
            return cell(v, "%.3f") if v else "-"
        out.append("## Logged-in desktop (desktop.sh: GUI=1 AUTOLOGIN=1 OSK=1, MEM=1G; one row per kernel/host/lane/vCPUs/layer/cap)")
        out.append("")
        out.append("| first run (UTC) | kernel | host | vCPUs | xnu-um layer / mem cap MiB | runs | desktop ready / login complete s | Dock up s | Calculator cold / warm / paused ms | "
                   "TextEdit cold / warm / paused ms | Clock cold / warm / paused ms | idle guest CPU % | idle respawns (300 s) | idle host CPU cores mean | "
                   "idle host CPU cores p95 | timing |")
        out.append("|" + "---|" * 16)
        for key in sorted(desk, key=lambda k: min(r["ts"] for r in desk[k])):
            rs = desk[key]
            app = lambda a: "%s / %s / %s" % (mic(rs, "app_%s_cold" % a, "%.0f"), mic(rs, "app_%s_warm" % a, "%.0f"),
                                              mic(rs, "app_%s_paused" % a, "%.0f"))
            out.append("| %s | %s | %s | %s | %s | %d | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                min(r["ts"] for r in rs)[:16], key[0], key[1] + {"lane": " (lane)", "wide": " (wide lane)"}.get(key[2], "") + nm_mark(rs), key[3],
                "%s / %s" % (key[4], key[5]), len(rs),
                "%s / %s" % (mic(rs, "lw_ContinueAfterDesktopReady", "%.1f"), mic(rs, "lw_LoginComplete", "%.1f")),
                mic(rs, "desktop_dock", "%.0f"), app("calculator"), app("textedit"), app("clock"),
                mic(rs, "idle_guest_cpu", "%.1f"), mic(rs, "idle_respawns", "%.0f"),
                hostcpu(rs, lambda p: sum(p) / len(p)), hostcpu(rs, lambda p: p[min(len(p) - 1, int(0.95 * len(p)))]),
                timing(rs) if hist else "-"))
        out.append("")
        out.append("App times: `open -a` to the first on-screen layer-0 window >= 50x50 of the app or of a process "
                   "started after the open (appwin polls every 20 ms); warm = median of the relaunches after a quit; paused = "
                   "warm relaunches with iconservicesagent, ReportCrash and coresymbolicationd SIGSTOPped (runs from "
                   "2026-12-23 20:45 on; before that only ReportCrash was stopped). "
                   "Desktop ready / login complete: loginwindow KeyMilestones ContinueAfterDesktopReady / LoginComplete in guest "
                   "uptime s (AUTOLOGIN has no LoginwindowUIShown; desktop.sh from 2026-12-23 21:30). "
                   "Idle: 300 s from 60 s after the Dock runs; guest CPU = all guest processes (proc_taskinfo) in % of "
                   "one CPU; host CPU = the VM container's cgroup, sampled each second (perfrec cpu-idle.json).")
        out.append("")

    def table(title, rows, extra_hdr=None):
        out.append("## " + title)
        out.append("")
        h = hdr + (extra_hdr or [])
        out.append("| " + " | ".join(h) + " |")
        out.append("|" + "---|" * len(h))
        for r in rows:
            out.append("| " + " | ".join(r) + " |")
        out.append("")

    table("Boot (s from host start)", [[m] + [cell([get(r, ("boot", m)) for r in ok], "%.2f") for _, ok, _ in cols]
                                        for m in BOOT])
    for t in ("1", "2"):
        rows = [[lab + " (MiB)"] + [cell([(get(r, ("mem", t) + p) or 0) / 1024 if get(r, ("mem", t) + p) is not None
                                          else None for r in ok]) for _, ok, _ in cols] for lab, p in MEM]
        rows += [[lab] + [cell([get(r, ("mem", t) + p) for r in ok], "%.0f") for _, ok, _ in cols] for lab, p in COUNTS]
        rows += [["guest vm_stat " + v + " (MiB)"] +
                 [cell([(get(r, ("guest_vm_stat", t, v)) or 0) * (get(r, ("guest_vm_stat", t, "page_size")) or 4096)
                        / 1048576 if get(r, ("guest_vm_stat", t, v)) is not None else None for r in ok])
                  for _, ok, _ in cols] for v in VMSTAT]
        if t == "2":
            def idle_cpu(r):
                a, b = get(r, ("mem", "1", "cgroup", "cpu_usage_usec")), get(r, ("mem", "2", "cgroup", "cpu_usage_usec"))
                ta, tb = get(r, ("mem", "1", "t")), get(r, ("mem", "2", "t"))
                return 100.0 * (b - a) / 1e6 / (tb - ta) if None not in (a, b, ta, tb) and tb > ta else None
            rows += [["host CPU % of one core, shell+30..+120 s (idle guest)"] +
                     [cell([idle_cpu(r) for r in ok]) for _, ok, _ in cols]]
            rows += [["host page cache charged (file - shmem, MiB)"] +
                     [cell([(get(r, ("mem", t, "cgroup", "file_kb")) - get(r, ("mem", t, "cgroup", "shmem_kb"))) / 1024
                            if get(r, ("mem", t, "cgroup", "file_kb")) is not None else None for r in ok])
                      for _, ok, _ in cols]]
        for key in ("machdep.um.slide_inuse", "machdep.um.slide_pages", "machdep.um.dax_pages", "vm.page_wire_count",
                    "vm.page_free_count"):
            vals = [get(r, ("guest_sysctl", t)) for r in guests]
            if any(v and key in v for v in vals):
                rows += [["guest sysctl %s (MiB)" % key] +
                         [cell([(get(r, ("guest_sysctl", t)) or {}).get(key, 0) * 4096 / 1048576
                                if key in (get(r, ("guest_sysctl", t)) or {}) else None for r in ok])
                          for _, ok, _ in cols]]
        rows += [["host load average (1 min) at sample"] +
                 [cell([float(get(r, ("mem", t, "host_loadavg"))[0]) if get(r, ("mem", t, "host_loadavg")) else None
                        for r in ok]) for _, ok, _ in cols]]
        rows += [["guest processes"] + [cell([get(r, ("guest_procs", t)) for r in ok], "%.0f") for _, ok, _ in cols]]
        table("Memory per VM at shell+%s s" % ("30" if t == "1" else "120"), rows)
    names = []
    for r in guests + natives:
        for n in r.get("micro", {}):
            if n not in names:
                names.append(n)
    rows = []
    last_ok = cols[-1][1] if cols else []
    for n in names:
        unit = next((r["micro"][n]["unit"] for r in guests + natives if n in r.get("micro", {})), "")
        nat = [r["micro"][n]["v"] for r in natives if n in r["micro"]]
        g = [r["micro"][n]["v"] for r in last_ok if n in r.get("micro", {})]
        ratio = "-"
        if nat and g:
            a, b = statistics.median(g), statistics.median(nat)
            ratio = "%.1fx" % ((b / a) if unit in HIGHER_BETTER else (a / b)) if a and b else "-"
        rows.append(["%s (%s)" % (n, unit)] + [cell([r["micro"][n]["v"] for r in ok if n in r.get("micro", {})], "%.3g")
                                              for _, ok, _ in cols] + [cell(nat, "%.3g"), ratio])
    table("Runtime microbenchmarks and throughput (guest; native Linux reference)", rows,
          ["native Linux", "newest/native (slowdown)"])
    errs = {}
    for _, _, al in cols:
        for r in al:
            for e in r.get("errors", []):
                errs.setdefault(e["name"], e["text"])
    if errs:
        out.append("## Errors reported by runs (first text per name)")
        out.append("")
        for k, v in errs.items():
            out.append("- `%s`: %s" % (k, v))
        out.append("")
    bad = [r["meta"].get("id") for _, _, al in cols for r in al if not r.get("ok")]
    if bad:
        out.append("Runs not counted (no END marker, panic or fatal signal): " + ", ".join(bad))
        out.append("")
    if excluded:
        out.append("Records left out (listed in excluded.tsv):")
        out.append("")
        out += ["- %s: %s" % e for e in excluded]
        out.append("")
    if unseen:
        out.append("Records left out (the monitor did not find the VM's processes): " + ", ".join(unseen))
        out.append("")
    with open(dst + ".tmp", "w") as f:
        f.write("\n".join(out) + "\n")
    os.replace(dst + ".tmp", dst)
    print("trends: %s (%d groups)" % (dst, len(cols)))


if __name__ == "__main__":
    main()
