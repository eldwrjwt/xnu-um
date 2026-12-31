#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""applaunch.py RUN_DIR...: app-launch breakdown for desktop.sh boots (tests/bench/guest/desktop.sh, appwin).

Per launch (stamped.log "@@PERF app launch" lines): open / exec / first window times and per-process CPU during the
launch, grouped by owner. For the cold launches it also reads RUN_DIR/guest/log-<app>-cold.txt (the guest's
`log show` of the launch) and puts the log markers on the same time axis (t0 = the first line of the `open` process):
  open: LaunchServices asks CSUIA     -> "LAUNCH: Asking CSUI" (open's LS lookups: lsd mapdb, cfprefs, quarantine)
  runningboardd launch request        -> "Launch request for app<...>"
  launchd spawned the app             -> "Successfully spawned <EXE>[pid]" (xpcproxy -> exec)
  first log line of the app           -> after dyld and the libSystem initializers (libsystem_secinit AppSandbox)
  AppKit "No windows open yet" / "Restoring windows"
  first window (appwin)
and lists the longest gaps in the app's own log between its first line and the window (what it did just before).
"""
import json, os, re, sys
from datetime import datetime

OWNER = [
    ("launch path (LaunchServices, RunningBoard, launchd, sandbox, prefs)",
     r"^(launchservicesd|lsd|runningboardd|launchd|xpcproxy|secinitd|containermanagerd|cfprefsd|open|appwin|"
     r"sandboxd|tccd|trustd|syspolicyd|amfid|opendirectoryd|distnoted|UserEventAgent|coreservicesd)$"),
    ("display (WindowServer, Dock, WindowManager, ControlCenter, ...)",
     r"^(WindowServer|Dock|WindowManager|ControlCenter|SystemUIServer|NotificationCenter|Finder|CursorUIViewService|"
     r"loginwindow|TextInputMenuAgent|universalaccessd|talagent|ViewBridgeAuxiliary|WallpaperAgent)$"),
    ("crash handling (ReportCrash, coresymbolicationd, osanalyticshelper, spindump)",
     r"^(ReportCrash|coresymbolicationd|osanalyticshelper|spindump|SubmitDiagInfo)$"),
    ("icons and fonts (iconservicesagent, iconservicesd, fontd, fontworker)",
     r"^(iconservicesagent|iconservicesd|fontd|fontworker)$"),
    ("XNU kernel_task", r"^kernel_task$"),
]


def tsec(s):
    return datetime.strptime(s, "%Y-%m-%d %H:%M:%S.%f").timestamp()


def owner(name, app):
    if name == app:
        return "the app itself"
    for o, rx in OWNER:
        if re.match(rx, name):
            return o
    return "other (background daemons, widgets, agents)"


def launches(run):
    out, cur = [], None
    with open(os.path.join(run, "stamped.log"), errors="replace") as f:
        for l in f:
            i = l.find("@@PERF ")
            if i < 0:
                continue
            l = l[i:].rstrip("\n")
            m = re.match(r"@@PERF loopstart launch_(\w+?)_(cold|warm\d|paused\d) ", l)
            if m:
                cur = {"app": m.group(1), "kind": m.group(2), "procs": []}
                out.append(cur)
                continue
            if cur is None:
                continue
            m = re.match(r"@@PERF app launch (\S+) (.*)", l)
            if m:
                cur.update({k: v for k, v in re.findall(r"(\w+)=(\S+)", m.group(2))})
                continue
            m = re.match(r"@@PERF app launch-\S+ proc (\S+) pid=(\d+) (old|new) cpu_ms=([\d.]+)", l)
            if m:
                cur["procs"].append((m.group(1), int(m.group(2)), float(m.group(4))))
            m = re.match(r"@@PERF app launch-\S+ cpu_total_ms=([\d.]+)", l)
            if m:
                cur["cpu_total_ms"] = float(m.group(1))
    return out


def markers(logf, exe, window_ms):
    rows = []
    with open(logf, errors="replace") as f:
        for l in f:
            m = re.match(r"(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) +\S+ +(\S+?)\[(\d+):\S+\] (.*)", l)
            if m:
                rows.append((tsec(m.group(1)), m.group(2), int(m.group(3)), m.group(4)))
    t0 = next((t for t, p, _, _ in rows if p == "open"), None)
    if t0 is None:
        return None
    mk = {"t0 (first line of open)": 0.0}

    def first(name, pred):
        for t, p, pid, msg in rows:
            if t >= t0 and pred(p, pid, msg):
                mk[name] = (t - t0) * 1e3
                return pid
        return None
    first("open: LaunchServices asks CSUIA", lambda p, pid, m: p == "open" and "Asking CSUI" in m)
    first("runningboardd launch request", lambda p, pid, m: p == "runningboardd" and "Launch request for app" in m)
    apid = None
    for t, p, pid, msg in rows:
        mm = re.search(r"Successfully spawned %s\[(\d+)\]" % re.escape(exe), msg)
        if t >= t0 and p == "launchd" and mm:
            mk["launchd spawned the app"] = (t - t0) * 1e3
            apid = int(mm.group(1))
            break
    gaps = []
    if apid:
        own = [(t, msg) for t, p, pid, msg in rows if pid == apid and p == exe]
        if own:
            mk["first log line of the app"] = (own[0][0] - t0) * 1e3
        first("AppKit: no windows open yet", lambda p, pid, m: pid == apid and "No windows open yet" in m)
        first("AppKit: restoring windows", lambda p, pid, m: pid == apid and "Restoring windows" in m)
        wabs = t0 + window_ms / 1e3 if window_ms > 0 else None
        def short(m):
            c = re.search(r"activating connection: .*name=(\S+)", m)
            return ("XPC connect " + c.group(1)) if c else m[:110]
        for (ta, ma), (tb, mb) in zip(own, own[1:]):
            if wabs is None or tb <= wabs + 0.05:
                gaps.append((tb - ta, (ta - t0) * 1e3, short(ma), short(mb)))
        gaps.sort(reverse=True)
    if window_ms > 0:
        mk["first window (appwin)"] = window_ms
    return mk, gaps[:6], apid


def idle_summary(run):
    """desktop.sh idle window: guest CPU per process name (appwin idle) and, from guest/log-idle.txt, launchd job exits
    (per label and reason) and ReportCrash corpses (per process): crash loops vs periodic jobs vs real work"""
    cpu, new = {}, {}
    with open(os.path.join(run, "stamped.log"), errors="replace") as f:
        for l in f:
            m = re.search(r"@@PERF app idle proc (\S+) pid=\d+ (old|new) cpu_ms=([\d.]+)", l)
            if m:
                cpu[m.group(1)] = cpu.get(m.group(1), 0) + float(m.group(3))
                if m.group(2) == "new":
                    new[m.group(1)] = new.get(m.group(1), 0) + 1
            m = re.search(r"@@PERF app idle cpu_total_ms=([\d.]+)", l)
            if m:
                cpu["(all guest processes)"] = float(m.group(1))
    if not cpu:
        return
    tot = cpu.pop("(all guest processes)", sum(cpu.values()))
    print("-- idle: guest CPU %.1f s in the window; top processes (s, %% of all):" % (tot / 1e3))
    for k, v in sorted(cpu.items(), key=lambda kv: -kv[1])[:15]:
        print("   %7.1f  %4.1f%%  %s%s" % (v / 1e3, 100 * v / tot, k, "  (%d new pids)" % new[k] if k in new else ""))
    lf = os.path.join(run, "guest", "log-idle.txt")
    if not os.path.exists(lf):
        return
    ex, corpses = {}, {}
    with open(lf, errors="replace") as f:
        for l in f:
            m = re.search(r"launchd\[1:\S+\] \[(?:gui|pid|user|system)/(?:\d+/)?(\S+) \[\d+\]:\] "
                          r"(exited due to (SIG[A-Z]+|exit\(\d+\))|exited with code: \d+|crashed)", l)
            if m:
                lab = re.sub(r"\.[0-9A-F-]{36}$", "", m.group(1))
                k = (lab, m.group(3) or m.group(2))
                ex[k] = ex.get(k, 0) + 1
            m = re.search(r"Formulating (?:fatal )?\S* ?report for corpse\[\d+\] (\S+)", l)
            if m:
                corpses[m.group(1)] = corpses.get(m.group(1), 0) + 1
    print("-- idle: launchd job exits (label, reason, count):")
    for (lab, why), n in sorted(ex.items(), key=lambda kv: -kv[1])[:12]:
        print("   %3d  %-14s %s" % (n, why, lab))
    print("-- idle: ReportCrash corpses (crashes handled): %s" % (
        ", ".join("%s x%d" % kv for kv in sorted(corpses.items(), key=lambda kv: -kv[1])) or "none"))


def main():
    for run in sys.argv[1:]:
        L = launches(run)
        print("== %s: %d launches" % (os.path.basename(run.rstrip("/")), len(L)))
        print("%-11s %-7s %9s %9s %9s %9s %9s %10s" % ("app", "kind", "open ms", "exec ms", "window ms", "app cpu",
                                                     "all cpu", "app share"))
        for x in L:
            appcpu = float(x.get("app_cpu_ms", "-1")) if x.get("app_cpu_ms") else sum(
                c for n, pid, c in x["procs"] if str(pid) == x.get("owner_pid"))
            tot = x.get("cpu_total_ms", 0)
            print("%-11s %-7s %9s %9s %9s %9.0f %9.0f %9.0f%%" % (x["app"], x["kind"], x.get("open_ms"), x.get("exec_ms"),
                  x.get("window_ms"), appcpu, tot, 100 * appcpu / tot if tot else 0))
        # CPU by owner over the launches of each kind
        for kind in ("cold", "warm", "paused"):
            agg, n, tot = {}, 0, 0.0
            for x in L:
                if not x["kind"].startswith(kind):
                    continue
                n += 1
                exe = x["app"]
                for name, pid, c in x["procs"]:
                    o = "the app itself" if str(pid) == x.get("owner_pid") else owner(name, exe)
                    agg[o] = agg.get(o, 0) + c
                tot += x.get("cpu_total_ms", 0)
            if not n:
                continue
            print("-- guest CPU during %s launches (%d launches, %.1f s total; listed processes >= 1 ms):" % (kind, n, tot / 1e3))
            for o, c in sorted(agg.items(), key=lambda kv: -kv[1]):
                print("   %6.1f s  %4.1f%%  %s" % (c / 1e3, 100 * c / tot if tot else 0, o))
        for x in L:
            if x["kind"] != "cold":
                continue
            lf = os.path.join(run, "guest", "log-%s-cold.txt" % x["app"])
            if not os.path.exists(lf):
                continue
            r = markers(lf, x["app"], float(x.get("window_ms", -1)))
            if not r:
                continue
            mk, gaps, apid = r
            print("-- %s cold timeline (ms from the first line of open; log %s):" % (x["app"], os.path.basename(lf)))
            prev = 0.0
            for name, t in sorted(mk.items(), key=lambda kv: kv[1]):
                print("   %8.0f  (+%6.0f)  %s" % (t, t - prev, name))
                prev = t
            print("   longest gaps in %s[%s]'s own log before the window:" % (x["app"], apid))
            for g, at, a, b in gaps:
                print("   %6.0f ms at %7.0f: after '%s'" % (g * 1e3, at, a))
                print("                       next '%s'" % b)
        idle_summary(run)
        js = os.path.join(run, "applaunch.json")
        with open(js, "w") as f:
            json.dump(L, f, indent=1)


if __name__ == "__main__":
    main()
