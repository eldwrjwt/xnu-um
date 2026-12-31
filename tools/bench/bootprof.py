#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""bootprof.py RUN_DIR [RUN_DIR...]: boot-phase breakdown of bench.sh boots (performance agent).

Reads RUN_DIR/stamped.log (tools/bench/monitor.py: every console line with its host time, s from the host xnu-um
start). Prints, and writes RUN_DIR/bootprof.json:
  1. milestones on the host time axis: kernel entry, load_init_program, launchd hello, each launchd boot task,
     "Early boot complete", the CMD shell (BEGIN); for GUI boots (tests/bench/guest/bootinfo.sh WAIT) loginwindow's
     KeyMilestone login states and process start times (ps lstart, 1 s resolution).
     Guest wall-clock times (launchd's own log lines, `log show`, ps) are mapped to host time with the smallest
     (host stamp - guest wall time) over launchd's console lines: console delivery only ever adds delay.
  2. phases = intervals between consecutive milestones, ranked by length.
  3. with XNU_UM_SKAS_STATS dumps (HOSTBIN=.../xnu-um-stats): per dump window, what the vCPUs did
     (guest user code = uthread_run, hostfs, idle, rest = XNU kernel code) and the SYSCALL/FAULT/as_batch counts.
  4. with bootinfo.sh's ps lines: the processes that used the most CPU by then (guest CPU time).
"""
import calendar, json, os, re, sys, time

RE_STAMP = re.compile(r"^\+\s*(-?[\d.]+) (.*)$")
RE_LAUNCHD = re.compile(r"com\.apple\.xpc\.launchd\|(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) (?:\(([^)]*)\) )?<\w+>: (.*)")
RE_WALL = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)")
RE_ROW = re.compile(r"^\s+(\S.*?)\s{2,}(\d+)\s+([\d.]+)\s+([\d.]+)")
RE_VCPU = re.compile(r"vCPU time over ([\d.]+) s wall: uthread_run ([\d.]+) s, cpu_idle ([\d.]+) s, hfs ([\d.]+) s")
RE_PS = re.compile(r"@@PERF ps\s+(\d+)\s+(\d+)\s+(\w{3} \w{3}\s+\d+ \d\d:\d\d:\d\d \d{4})\s+(\S+)\s+(.*)$")
RE_LW = re.compile(r"@@PERF lw (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) .*login state: (\w+)")
RE_WS = re.compile(r"@@PERF ws (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) .*(Server is starting up|watchdog monitoring)")
RE_BOOTT = re.compile(r"@@PERF bootinfo boottime \{ sec = \d+, usec = (\d+) \} (\w{3} \w{3}\s+\d+ \d\d:\d\d:\d\d \d{4})")


def wall(s):
    """guest local wall time string -> epoch-like seconds (only differences matter; the zone cancels out)"""
    base, frac = s.split(".")
    return calendar.timegm(time.strptime(base, "%Y-%m-%d %H:%M:%S")) + float("0." + frac)


def cputime(s):
    """ps time= (M:SS.ss or H:MM:SS) -> s"""
    p = [float(x) for x in s.replace("-", ":").split(":")]
    v = 0.0
    for x in p:
        v = v * 60 + x
    return v


def analyse(d):
    lines = []
    with open(os.path.join(d, "stamped.log"), errors="replace") as f:
        for line in f:
            m = RE_STAMP.match(line.rstrip("\n"))
            if m:
                lines.append((float(m.group(1)), m.group(2)))
    rec = {}
    try:
        with open(os.path.join(d, "record.json")) as f:
            rec = json.load(f)
    except OSError:
        pass
    # 1. the guest-wall -> host offset from launchd's console lines
    offs = []
    for t, l in lines:
        m = RE_LAUNCHD.search(l)
        if m:
            offs.append(t - wall(m.group(1)))
    off = min(offs) if offs else None
    ms = []          # (host t, name, source)
    b = rec.get("boot", {})
    for k in ("kernel_entry", "init_done", "launchd", "iokit_daemon", "iokit_quiet"):   # iokit_*: P-PERF6, k86+
        if k in b:
            ms.append((b[k], k, "console"))
    seen_task = set()
    dumps, cur, ps, lw = [], None, [], []
    bootwall = None     # kern.boottime as guest local wall time (log show lines of earlier boots are older)
    for t, l in lines:
        m = RE_BOOTT.search(l)
        if m:
            bootwall = calendar.timegm(time.strptime(m.group(2), "%a %b %d %H:%M:%S %Y")) + int(m.group(1)) / 1e6
    for t, l in lines:
        m = RE_LAUNCHD.search(l)
        if m and off is not None:
            label, msg = m.group(2) or "", m.group(3)
            tw = wall(m.group(1)) + off
            if "Doing boot task" in msg and label not in seen_task:
                seen_task.add(label)
                ms.append((round(tw, 3), "boot task " + label, "launchd"))
            elif "Early boot complete" in msg:
                ms.append((round(tw, 3), "early boot complete", "launchd"))
        if "=== xnu-um-cmd BEGIN ===" in l:
            ms.append((t, "shell (CMD BEGIN)", "console"))
        if "skas profile (count" in l:
            cur = {"t": t, "rows": {}, "open": True}
            dumps.append(cur)
            continue
        v = RE_VCPU.search(l)
        if v:
            if cur is None or not cur.get("open"):
                cur = {"t": t, "rows": {}}
                dumps.append(cur)
            cur.update({"t": t, "wall": float(v.group(1)), "run": float(v.group(2)), "idle": float(v.group(3)),
                        "hfs": float(v.group(4)), "open": False})
            continue
        r = RE_ROW.match(l)
        if r and cur is not None:
            name = r.group(1).strip()
            cur["rows"].setdefault(name, (int(r.group(2)), float(r.group(3))))
        p = RE_PS.search(l)
        if p:
            ps.append({"pid": int(p.group(1)), "start": time.mktime(time.strptime(p.group(3), "%a %b %d %H:%M:%S %Y")),
                       "start_s": p.group(3), "cpu_s": cputime(p.group(4)), "comm": p.group(5).strip()})
        w = RE_LW.search(l)
        if w and off is not None and (bootwall is None or wall(w.group(1)) >= bootwall):
            lw.append((round(wall(w.group(1)) + off, 3), "loginwindow " + w.group(2), "log show"))
        w = RE_WS.search(l)
        if w and off is not None and (bootwall is None or wall(w.group(1)) >= bootwall):
            lw.append((round(wall(w.group(1)) + off, 3), "WindowServer: " + w.group(2), "log show"))
    ms += lw
    # process starts: ps lstart is local time with 1 s resolution; map through the launchd process (pid 1) = hello
    procs = {}
    if ps and "launchd" in b:
        p1 = [x for x in ps if x["pid"] == 1]
        if p1:
            base = p1[0]["start"]
            for x in ps:
                procs.setdefault(os.path.basename(x["comm"]), round(b["launchd"] + (x["start"] - base), 1))
            for name in ("WindowServer", "loginwindow", "SecurityAgent", "SystemUIServer", "Dock", "Finder"):
                if name in procs:
                    ms.append((procs[name], "process start " + name + " (ps, +-1 s)", "ps"))
    ms.sort()
    phases = []
    for (t0, n0, _), (t1, n1, _) in zip(ms, ms[1:]):
        phases.append({"from": n0, "to": n1, "t0": round(t0, 2), "t1": round(t1, 2), "s": round(t1 - t0, 2)})
    windows = []
    dumps = [x for x in dumps if "wall" in x]
    prev = {"t": 0.0, "wall": 0.0, "run": 0.0, "idle": 0.0, "hfs": 0.0, "rows": {}}
    for x in dumps:
        dw = x["wall"] - prev["wall"]
        if dw <= 0:
            prev = x
            continue
        ncpu = int(rec.get("meta", {}).get("cpus", 2) or 2)
        run, idle, hfs = x["run"] - prev["run"], x["idle"] - prev["idle"], x["hfs"] - prev["hfs"]
        rows = {k: (c - prev["rows"].get(k, (0, 0))[0], ms_ - prev["rows"].get(k, (0, 0.0))[1])
                for k, (c, ms_) in x["rows"].items()}
        windows.append({"t0": round(prev["t"], 1), "t1": round(x["t"], 1), "vcpu_s": round(ncpu * dw, 1),
                        "guest_user_s": round(run, 2), "hostfs_s": round(hfs, 2), "idle_s": round(idle, 2),
                        "xnu_s": round(ncpu * dw - run - idle - hfs, 2),
                        "syscalls": rows.get("-> SYSCALL", (0, 0))[0], "faults": rows.get("-> FAULT", (0, 0))[0],
                        # "kern after FAULT" is XNU's fault handling (uthread_run return to the next uthread_run of the
                        # same uthread; it contains the as_batch host calls it makes). "-> FAULT" is the whole
                        # uthread_run of runs that ended in a fault: guest user code before the fault + stub signal +
                        # ring back, so it is NOT fault cost (2026-12-23 correction: fault_ms used to add it)
                        "fault_ms": round(rows.get("kern after FAULT", (0, 0))[1]),
                        "fault_run_ms": round(rows.get("-> FAULT", (0, 0))[1]),
                        "syscall_ms": round(rows.get("kern after SYSCALL", (0, 0))[1]),       # same correction
                        "syscall_run_ms": round(rows.get("-> SYSCALL", (0, 0))[1]),
                        "as_batch_ms": round(rows.get("as_batch", (0, 0))[1]),
                        "hfs_lookup": rows.get("hfs_lookup", (0, 0))[0], "hfs_getattr": rows.get("hfs_getattr", (0, 0))[0]})
        prev = x
    top = sorted(ps, key=lambda x: -x["cpu_s"])[:15]
    out = {"run": os.path.basename(d), "offset_s": off,
           "kernel_boot_host_s": round(bootwall + off, 2) if (bootwall is not None and off is not None) else None, "milestones": ms, "phases": phases,
           "ranked": sorted(phases, key=lambda p: -p["s"])[:8], "windows": windows,
           "top_cpu": [{"comm": x["comm"], "cpu_s": x["cpu_s"], "start": procs.get(os.path.basename(x["comm"]))}
                       for x in top],
           "ps_total_cpu_s": round(sum(x["cpu_s"] for x in ps), 1), "ps_count": len(ps)}
    with open(os.path.join(d, "bootprof.json.tmp"), "w") as f:
        json.dump(out, f, indent=1)
    os.replace(os.path.join(d, "bootprof.json.tmp"), os.path.join(d, "bootprof.json"))
    return out


def show(o):
    print("== %s (guest wall -> host offset %s s)" % (o["run"], None if o["offset_s"] is None else round(o["offset_s"], 3)))
    print("milestones (host s):")
    for t, n, src in o["milestones"]:
        print("  %8.2f  %s" % (t, n))
    print("largest phases:")
    for p in o["ranked"]:
        print("  %6.2f s  %8.2f -> %8.2f  %s -> %s" % (p["s"], p["t0"], p["t1"], p["from"], p["to"]))
    if o["windows"]:
        print("vCPU use per stats window (s of vCPU time; xnu = kernel code outside hostfs):")
        print("  %13s %6s %6s %6s %6s %6s %8s %8s %9s %8s %9s %8s" % (
            "host s", "vcpu", "user", "xnu", "hfs", "idle", "syscalls", "sys ms", "faults", "fault ms", "as_batch", "lookups"))
        print("  (sys ms / fault ms = XNU handling, 'kern after SYSCALL' / 'kern after FAULT'; they exclude the guest code"
              " that ran before the trap)")
        for w in o["windows"]:
            print("  %5.1f-%-7.1f %6.1f %6.2f %6.2f %6.2f %6.2f %8d %8d %9d %8d %9d %8d" % (
                w["t0"], w["t1"], w["vcpu_s"], w["guest_user_s"], w["xnu_s"], w["hostfs_s"], w["idle_s"], w["syscalls"],
                w["syscall_ms"], w["faults"], w["fault_ms"], w["as_batch_ms"], w["hfs_lookup"]))
    if o["top_cpu"]:
        print("guest CPU time by process at the ps snapshot (%d processes, %.1f s total):" % (o["ps_count"], o["ps_total_cpu_s"]))
        for x in o["top_cpu"]:
            print("  %7.2f s  start %-6s %s" % (x["cpu_s"], x["start"], x["comm"]))


if __name__ == "__main__":
    for d in sys.argv[1:]:
        show(analyse(d))
