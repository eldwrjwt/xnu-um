#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""perfrec.py: profile the host side of a running bench boot during each `perfbench loop OP SECS` window.

  python3 -I tools/bench/perfrec.py --log LOG --container NAME --run-dir DIR [--perf 0|1]

Follows the console log. On "@@PERF loopstart OP SECS" it
  - snapshots utime/stime of every thread of the VM's processes (/proc, host side) and again SECS-2 s later, and writes
    DIR/cpu-OP.json: CPU seconds per process kind (kernel process by thread name, stubs summed), user vs system,
    and cg_cpu_per_s: the container cgroup's CPU (cores) in each 1 s step of the window;
  - with --perf 1, runs `perf record --all-user -e cpu-clock -F 999 -g --user-callchains -p KPID` for SECS-3 s from the xnu-um-skas-perf image in
    the container's pid namespace (--pid=container:NAME). There is no PMU here (B23), so cpu-clock (hrtimer) is the
    only sampling event, and perf_event_paranoid=2 keeps it to user mode: the samples cover the host runtime and the
    XNU kernel (both user mode in the xnu-um process), not Linux kernel time (that is the stime in cpu-OP.json).
Stops at the host's "EXIT=" line or DIR/driver.done. Read-only on the VM.
PERFREC_CONT=1 (continuous mode, the scorecard's): instead of one recorder container per window, ONE
`perf record -k CLOCK_MONOTONIC` runs from the first "@@PERF profstart" (or loopstart) line to the end of the
boot into DIR/perf-all.data; each cpu-OP.json then carries its window as t0_mono / t1_mono (CLOCK_MONOTONIC s,
the perf clock) and perfsym.py cuts perf-all.data to that window. A late recorder start can then only shorten
the first window, which perfsym reports (samples, first / last sample time against the window). Every "@@PERF"
line is logged with its CLOCK_MONOTONIC arrival time in DIR/marks.tsv (the workloads' own begin / end marks).
With PERFREC_STUBS=1 it starts as soon as the VM's kernel process exists (PERFREC_CONT_EARLY=1, the default; 0 = at the
first profstart / loopstart; PERFREC_STUBS=0 always starts there, see pearly2), because perf aborts (rc 255, "couldn't open /proc/PID/status") when a process exits while it
synthesizes the existing tasks, which races on a busy boot; later processes inherit the events.
PERFREC_STUBS=0 (the default since 2026-12-26 06:3x, the cheap recorder): the kernel process only (perf record -p).
PERFREC_STUBS=1: also every stub (perf record -u in the VM's pid namespace, i.e. only that VM's processes); costs more,
see "Recorder cost" below. PERFREC_HZ: the sampling rate of both recorders (default 999; 199 is enough for shares).
Recorder cost (rcost 2026-12-26, host-verified; one CLI boot per arm, ring CPUS=3 MEM=1G lane 0, guest
tests/bench/guest/rcost.sh 3 30, /usr/bin/time real, median [range] of 3 reps; runs 20261226-065401/065556/065758/070046):
    recorder                      find4 (4 x find /System)     sh8 (8 shell loops)
    none                          9.33 s [8.81-10.05]          5.38 s [5.36-6.03]
    kernel only (STUBS=0, 999 Hz) 10.26 s [10.04-10.28] +10%   6.44 s [6.32-7.64] +20%
    stubs (STUBS=1, 999 Hz)       13.32 s [12.62-14.07] +43%   6.78 s [6.76-6.91] +26%
    stubs at 199 Hz               12.89 s [11.83-13.14] +38%   6.90 s [6.89-7.37] +28%
  find4 guest user time is 13.7-14.2 s without a recorder and 21.7-24.5 s with the stub recorder.
  199 Hz costs about as much as 999 Hz, so the cost is not the sampling rate (inferred: it comes from the events on
  every task, at switches and at inheritance on every fork and exec). Take absolute times from boots with no recorder;
  recorded boots give shares only, and process-heavy shares (find) are inflated by about 1.4x.
Any mode: "@@PERF profstart" .. "@@PERF profstop" also gives DIR/cpu-all.json (host CPU of the whole pass).
"""
import argparse, json, os, subprocess, threading, time

CLK = os.sysconf("SC_CLK_TCK")
HZ = str(int(os.environ.get("PERFREC_HZ", "999")))   # sampling rate of the perf recorders


def readf(p):
    try:
        with open(p) as f:
            return f.read()
    except OSError:
        return None


def cg_of(name):
    cid = os.popen(f"docker inspect -f '{{{{.Id}}}}' {name} 2>/dev/null").read().strip()
    p = f"/sys/fs/cgroup/system.slice/docker-{cid}.scope"
    return p if cid and os.path.isdir(p) else None


def procs(cg):
    out = {}
    for p in (readf(os.path.join(cg, "cgroup.procs")) or "").split():
        st = readf(f"/proc/{p}/status") or ""
        d = dict(l.split(":", 1) for l in st.splitlines() if ":" in l)
        # the stubs keep the comm of the skas spawner they fork from
        if d.get("Name", "").strip() in ("xnu-um", "skas-spawner"):
            out[int(p)] = (int(d["PPid"]), d.get("NSpid", "").split())
    return out


def threads(pid):
    res = []
    for t in os.listdir(f"/proc/{pid}/task") if os.path.isdir(f"/proc/{pid}/task") else []:
        s = readf(f"/proc/{pid}/task/{t}/stat")
        if not s:
            continue
        comm = s[s.index("(") + 1:s.rindex(")")]
        f = s[s.rindex(")") + 2:].split()
        ss = (readf(f"/proc/{pid}/task/{t}/schedstat") or "0 0 0").split()
        # utime, stime (ticks); schedstat on-CPU ns, run-queue delay ns (runnable, not running)
        res.append((int(t), comm, int(f[11]), int(f[12]), int(ss[0]), int(ss[1])))
    return res


def others(cg):
    """host helper processes of the VM that are not xnu-um: metald and its shader translator"""
    out = {}
    for p in (readf(os.path.join(cg, "cgroup.procs")) or "").split():
        st = readf(f"/proc/{p}/status") or ""
        n = st.split("\n", 1)[0].split(":", 1)[-1].strip()
        if n in ():   # metald and m2v ended 29 Dec 2026
            out[int(p)] = n
    return out


def inproc(cg):
    """fast-mode (um_inproc=1) guest processes: host processes named um-inproc, one per guest process"""
    out = []
    for p in (readf(os.path.join(cg, "cgroup.procs")) or "").split():
        st = readf(f"/proc/{p}/status") or ""
        if st.split("\n", 1)[0].split(":", 1)[-1].strip() == "um-inproc":
            out.append(int(p))
    return out


def cg_usage(cg):
    """CPU microseconds used by the container cgroup so far (cpu.stat usage_usec)"""
    for l in (readf(os.path.join(cg, "cpu.stat")) or "").splitlines():
        if l.startswith("usage_usec "):
            return int(l.split()[1])
    return None


def snapshot(cg):
    ps = procs(cg)
    roots = [p for p, (pp, _) in ps.items() if pp not in ps]
    if not roots:
        return None, {}
    k = min(roots)
    snap = {}
    for p in ps:
        kind = "kernel" if p == k else "stub"
        tu = ts = 0
        for tid, comm, u, s, r, d in threads(p):
            snap[(p, tid)] = (kind, comm, u, s, r, d)
            tu += u
            ts += s
        # stubs-gone (preap.py): process-wide CPU incl. exited threads and reaped children, minus the live threads
        st = readf(f"/proc/{p}/stat")
        if st:
            f = st[st.rindex(")") + 2:].split()
            snap[(p, "gone")] = ("gone", "", int(f[11]) + int(f[13]) - tu, int(f[12]) + int(f[14]) - ts, 0, 0)
    for p, n in others(cg).items():
        for tid, comm, u, s, r, d in threads(p):
            snap[(p, tid)] = (n, comm, u, s, r, d)
    for p in inproc(cg):
        tu = ts = 0
        for tid, comm, u, s, r, d in threads(p):
            snap[(p, tid)] = ("inproc", comm, u, s, r, d)
            tu += u
            ts += s
        st = readf(f"/proc/{p}/stat")
        if st:
            f = st[st.rindex(")") + 2:].split()
            snap[(p, "gone")] = ("inproc-gone", "", int(f[11]) + int(f[13]) - tu, int(f[12]) + int(f[14]) - ts, 0, 0)
    return k, snap


def csw_snap(cg):
    """(pid, tid) -> (row name as in diff(), voluntary, nonvoluntary context switches, minor, major faults)"""
    ps = procs(cg)
    roots = [p for p, (pp, _) in ps.items() if pp not in ps]
    k = min(roots) if roots else None
    out = {}
    for p in ps:
        for t in os.listdir(f"/proc/{p}/task") if os.path.isdir(f"/proc/{p}/task") else []:
            st = readf(f"/proc/{p}/task/{t}/status") or ""
            d = dict(l.split(":", 1) for l in st.splitlines() if ":" in l)
            if "voluntary_ctxt_switches" not in d:
                continue
            name = "kernel:" + d.get("Name", "?").strip() if p == k else "stubs"
            sf = readf(f"/proc/{p}/task/{t}/stat") or ""
            f = sf[sf.rindex(")") + 2:].split() if ")" in sf else []
            mn, mj = (int(f[7]), int(f[9])) if len(f) > 9 else (0, 0)   # minflt, majflt (stat fields 10, 12)
            out[(p, t)] = (name, int(d["voluntary_ctxt_switches"]), int(d["nonvoluntary_ctxt_switches"]), mn, mj)
    for p in inproc(cg):
        for t in os.listdir(f"/proc/{p}/task") if os.path.isdir(f"/proc/{p}/task") else []:
            st = readf(f"/proc/{p}/task/{t}/status") or ""
            d = dict(l.split(":", 1) for l in st.splitlines() if ":" in l)
            if "voluntary_ctxt_switches" not in d:
                continue
            sf = readf(f"/proc/{p}/task/{t}/stat") or ""
            f = sf[sf.rindex(")") + 2:].split() if ")" in sf else []
            mn, mj = (int(f[7]), int(f[9])) if len(f) > 9 else (0, 0)
            out[(p, t)] = ("inproc", int(d["voluntary_ctxt_switches"]), int(d["nonvoluntary_ctxt_switches"]), mn, mj)
    return out


def csw_diff(a, b, cpu):
    # um-inproc threads: the row follows diff()'s split (thread on CPU in the window -> "inproc", else "inproc-idle")
    act = cpu.pop("_inproc_act", set())
    for key, (name, v, i, mn, mj) in b.items():
        v0, i0, mn0, mj0 = (a[key][1], a[key][2], a[key][3], a[key][4]) if key in a else (0, 0, 0, 0)
        if name == "inproc":
            name = "inproc" if key in act else "inproc-idle"
            top = cpu.get("inproc-top")
            tkey = "inproc"
        else:
            top = cpu.get("stub-top")
            tkey = "stubs"
        for r in (cpu.get(name), top if top is not None and name == tkey and int(key[0]) == top.get("pid") else None):
            if r is not None:
                r["vcsw"] = r.get("vcsw", 0) + v - v0
                r["ivcsw"] = r.get("ivcsw", 0) + i - i0
                r["minflt"] = r.get("minflt", 0) + mn - mn0
                r["majflt"] = r.get("majflt", 0) + mj - mj0
    return cpu


def diff(a, b):
    agg, per, iper, act, nthr = {}, {}, {}, set(), {}
    for key, (kind, comm, u, s, r, d) in b.items():
        u0, s0, r0, d0 = (a[key][2], a[key][3], a[key][4], a[key][5]) if key in a else (0, 0, 0, 0)
        name = "kernel:" + comm if kind == "kernel" else "stubs" if kind == "stub" else "stubs-gone" if kind == "gone" else kind
        if kind == "inproc":
            # fast mode: a um-inproc thread counts as active only if it ran in the window (schedstat on-CPU grew);
            # threads that never ran go to inproc-idle, so a daemon's queued wake-ups don't hide in the active row
            if r - r0 > 0:
                act.add((key[0], str(key[1])))
                y = iper.setdefault(key[0], [0, 0, 0, 0])
                y[0] += u - u0
                y[1] += s - s0
                y[2] += r - r0
                y[3] += d - d0
            else:
                name = "inproc-idle"
            nthr[name] = nthr.get(name, 0) + 1
        x = agg.setdefault(name, [0, 0, 0, 0])
        x[0] += u - u0
        x[1] += s - s0
        x[2] += r - r0
        x[3] += d - d0
        if kind == "stub":
            y = per.setdefault(key[0], [0, 0, 0, 0])
            y[0] += u - u0
            y[1] += s - s0
            y[2] += r - r0
            y[3] += d - d0
    # oncpu_s / rqwait_s: /proc schedstat (ns), summed over the threads of the row; rqwait = runnable but waiting
    # for a host CPU. The "stubs" row sums every stub (daemons too: their run delay can dwarf the measured program's);
    # "stub-top" is the one stub process with the most on-CPU time in the window (pid given), e.g. find's stub.
    out = {k: {"user_s": round(v[0] / CLK, 2), "sys_s": round(v[1] / CLK, 2), "oncpu_s": round(v[2] / 1e9, 4),
               "rqwait_s": round(v[3] / 1e9, 4)} for k, v in sorted(agg.items())
           if v[0] or v[1] or v[2] or v[3] or k.startswith("kernel:vcpu") or k == "inproc-idle"}   # an idle vCPU is a result: keep its 0 row
    if per:
        p, v = max(per.items(), key=lambda kv: kv[1][2])
        out["stub-top"] = {"pid": p, "user_s": round(v[0] / CLK, 2), "sys_s": round(v[1] / CLK, 2),
                           "oncpu_s": round(v[2] / 1e9, 4), "rqwait_s": round(v[3] / 1e9, 4)}
    # fast mode: "inproc" = active um-inproc threads, "inproc-idle" = those that did not run in the window,
    # "inproc-top" = the um-inproc process with the most on-CPU time (e.g. find); "threads" counts each row
    for n, c in nthr.items():
        if n in out:
            out[n]["threads"] = c
    if iper:
        p, v = max(iper.items(), key=lambda kv: kv[1][2])
        out["inproc-top"] = {"pid": p, "user_s": round(v[0] / CLK, 2), "sys_s": round(v[1] / CLK, 2),
                             "oncpu_s": round(v[2] / 1e9, 4), "rqwait_s": round(v[3] / 1e9, 4)}
    out["_inproc_act"] = act
    return out


def docker_args_bad(d):
    """a publish flag in a docker argv (-p, -P, --publish, --publish-all, or a short cluster with p / P)"""
    for x in d:
        if x.startswith("--publish") or x in ("-p", "-P"):
            return x
        if x.startswith("-") and not x.startswith("--") and ("p" in x[1:].split("=")[0] or "P" in x[1:].split("=")[0]):
            return x
    return None


def rec_argv(a, name, extra, perf):
    """docker argv (fixed list, built here only) + image + the perf argv; None if the docker list is refused"""
    # pinned to bootslot's general cpus (26 Dec: unpinned recorders ran on the timing lane during pair A)
    d = [os.path.join(a.k, "xnu-um", "tools", "drun.sh"), "--memory=512m", "--memory-swap=512m", "--network=none",
         "--cpuset-cpus=" + os.environ.get("XNU_UM_GEN_CPUS", "6,7,14,15"), f"--pid=container:{a.container}", "-u", f"{os.getuid()}:{os.getgid()}", "--security-opt", "seccomp=unconfined",
         "-v", f"{a.run_dir}:/out"] + list(extra) + ["--name", name]   # only the run dir (27 Dec: was the work root)
    bad = docker_args_bad(d)
    if bad:
        if getattr(a, "marks", None):
            a.marks.write("%.6f\trecorder refused: docker argument %s\n" % (time.monotonic(), bad))
            a.marks.flush()
        return None
    return d + ["xnu-um-skas-perf:latest"] + list(perf)


def window(a, op, secs, cg, kpid_ns):
    dur = max(2, secs - 3)
    rec = None
    if a.perf and kpid_ns and not a.cont:
        out = f"/out/perf-{op}.data"
        cmd = rec_argv(a, f"xnu-um-perf-rec-{os.getpid()}-{op}", [],
                       ["perf", "record", "-q", "--all-user", "-e", "cpu-clock", "-F", HZ, "-g", "--user-callchains",
                        "-p", str(kpid_ns), "-o", out, "--", "sleep", str(dur)])
        if cmd:
            rec = subprocess.Popen(cmd, stdout=open(os.path.join(a.run_dir, f"perf-{op}.out"), "w"),
                                   stderr=subprocess.STDOUT)
    _, s0 = snapshot(cg)
    c0 = csw_snap(cg)
    t0 = time.time()
    m0 = time.monotonic()
    # host CPU of the whole VM (container cgroup: kernel process + stubs, user + system) in each 1 s step
    per_s, u_prev, t_prev = [], cg_usage(cg), t0
    # last-seen thread values (1 s polls): a thread that exits inside the window (e.g. the find of a short readprof
    # window) is gone from the closing snapshot; without these its CPU, run delay and switches were lost (perf
    # 2026-12-27 08:3x: w3 / r1 stub rows missed find's stub). Up to 1 s of a vanished thread's last activity is lost.
    # A thread that exits while its process lives is then in both its row and that process's stubs-gone row.
    ls_s, ls_c = {}, {}
    while time.time() - t0 < dur - 0.05:
        time.sleep(min(1.0, max(0.05, t0 + dur - time.time())))
        u, t = cg_usage(cg), time.time()
        if u is not None and u_prev is not None and t > t_prev:
            per_s.append(round((u - u_prev) / 1e6 / (t - t_prev), 4))
        u_prev, t_prev = u, t
        ls_s.update(snapshot(cg)[1])
        ls_c.update(csw_snap(cg))
    _, s1 = snapshot(cg)
    c1 = csw_snap(cg)
    s1 = {**ls_s, **s1}
    c1 = {**ls_c, **c1}
    m1 = time.monotonic()
    el = time.time() - t0
    with open(os.path.join(a.run_dir, f"cpu-{op}.json"), "w") as f:
        json.dump({"op": op, "wall_s": round(el, 2), "t0_mono": round(m0, 6), "t1_mono": round(m1, 6),
                   "cpu": csw_diff(c0, c1, diff(s0, s1)), "cg_cpu_per_s": per_s}, f, indent=1)
    if rec:
        rec.wait()


def cont_start(a, cg):
    """continuous mode: one perf record over the rest of the boot (stopped by cont_stop); retried on a failed start"""
    k, _ = snapshot(cg)
    ps = procs(cg)
    ns = ps.get(k, (0, []))[1] if k else []
    if not ns:
        return None
    # PERFREC_STUBS (default 1), by uid (perf record -u): every process of the VM's pid namespace, which the recorder
    # container joins (XNU kernel process, stubs, metald, m2v, wrappers), and only those. A pid list (-p) fails with
    # 244 whenever one listed stub has exited before perf builds its thread map, which on a desktop boot is every
    # time; -u skips vanished threads. The perf image has no passwd entry for this uid: a one-line file is mounted.
    stubs = os.environ.get("PERFREC_STUBS", "0") == "1"
    pw = os.path.join(a.run_dir, "perf-passwd")
    if stubs:
        with open(pw + ".tmp", "w") as f:
            f.write("root:x:0:0:root:/root:/bin/sh\nperfrec:x:%d:%d:perfrec:/tmp:/bin/sh\n" % (os.getuid(), os.getgid()))
        os.replace(pw + ".tmp", pw)
    extra = ["-v", f"{pw}:/etc/passwd:ro"] if stubs else []
    name = f"xnu-um-perf-rec-{os.getpid()}-all"

    def perf_args(tgt):
        # the perf list only; retries rebuild it, never the docker list
        return (["perf", "record", "-B", "-N", "-m", "16", "-k", "CLOCK_MONOTONIC", "--sample-cpu", "--all-user", "-e", "cpu-clock",
                 "-F", HZ, "-g", "--user-callchains"] + tgt +
                ["-o", "/out/perf-all.data", "--", "sleep", "7200"])
    tgt = ["-u", str(os.getuid())] if stubs else ["-p", str(ns[-1])]
    cmd = rec_argv(a, name, extra, perf_args(tgt))
    if cmd is None:
        return None
    pl = [ns[-1]] + [v[1][-1] for p, v in sorted(ps.items()) if p != k and v[1]]
    a.marks.write("%.6f\trecorder launch %s (%d processes now) hz %s\n" % (time.monotonic(), "uid" if stubs else "pid", len(pl), HZ))
    a.marks.flush()
    p = subprocess.Popen(cmd, stdout=open(os.path.join(a.run_dir, "perf-all.out"), "w"), stderr=subprocess.STDOUT)
    rec = [name, p]

    def watch():
        # a recorder that exits within 4 s: up to 6 more times as before (2 s apart), then on the kernel process alone
        t2 = list(tgt)
        for n in range(1, 8):
            t = time.time()
            while rec[1].poll() is None and time.time() - t < 4:
                time.sleep(0.2)
            if rec[1].poll() is None:
                return
            if n == 7:
                t2 = ["-p", str(ns[-1])]
            nm = "%s-r%d" % (name, n)
            c2 = rec_argv(a, nm, extra, perf_args(t2))
            if c2 is None:
                return
            a.marks.write("%.6f\trecorder retry %d: rc %s, now %s\n" % (time.monotonic(), n, rec[1].returncode, " ".join(t2)))
            a.marks.flush()
            if t2[0] != "-p":
                time.sleep(2)
            rec[1] = subprocess.Popen(c2, stdout=open(os.path.join(a.run_dir, "perf-all.out"), "a"), stderr=subprocess.STDOUT)
            rec[0] = nm
    threading.Thread(target=watch, daemon=True).start()
    return rec


def cont_stop(a, rec):
    if rec and len(rec) > 2:
        return   # already stopped at profstop
    if rec and rec[1].poll() is None:
        subprocess.run(["docker", "kill", "-s", "INT", rec[0]], capture_output=True)
        try:
            rec[1].wait(timeout=120)
        except subprocess.TimeoutExpired:
            subprocess.run(["docker", "kill", rec[0]], capture_output=True)
    if rec:
        a.marks.write("%.6f\trecorder stop rc=%s\n" % (time.monotonic(), rec[1].poll()))
        a.marks.flush()
        rec.append("stopped")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--container", required=True)
    ap.add_argument("--run-dir", required=True)
    ap.add_argument("--perf", type=int, default=1)
    a = ap.parse_args()
    a.k = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
    a.cont = os.environ.get("PERFREC_CONT", "0") == "1"
    banner = "RECORDER ON: perfrec perf=%s cont=%s stubs=%s hz=%s early=%s" % (
        a.perf, int(a.cont), os.environ.get("PERFREC_STUBS", "0"), HZ, os.environ.get("PERFREC_CONT_EARLY", "1"))
    print(banner, flush=True)
    # early start: uid recorder only (pearly2: in pid mode it attached to the run wrapper before the kernel existed)
    early = os.environ.get("PERFREC_CONT_EARLY", "1") == "1" and os.environ.get("PERFREC_STUBS", "0") == "1"
    a.marks = open(os.path.join(a.run_dir, "marks.tsv"), "a")
    # PERFREC_SYSCOUNT="MARK SECS" (psysc): count the kernel process's host syscalls for SECS s from the first line
    # containing MARK (tests/bench/syscount, ptrace: shares-only boot)
    scnt = os.environ.get("PERFREC_SYSCOUNT", "").rsplit(" ", 1) if os.environ.get("PERFREC_SYSCOUNT") else None
    scnt_done = False
    scbin = os.environ.get("PERFREC_SYSCOUNT_BIN", a.k + "/scratch/perf/build/host/syscount")
    if scnt:
        print("SYSCOUNT ON: %s s from '%s' (%s): shares-only boot" % (scnt[1], scnt[0], scbin), flush=True)
    a.marks.write("%.6f\t%s\n" % (time.monotonic(), banner))
    a.marks.flush()
    crec = None
    passs = None   # whole-pass snapshot (profstart .. profstop): cpu-all.json
    pos, buf, cg, ths = 0, b"", None, []
    done = os.path.join(a.run_dir, "driver.done")
    while True:
        if cg is None:
            cg = cg_of(a.container)
        try:
            with open(a.log, "rb") as f:
                f.seek(pos)
                chunk = f.read()
        except OSError:
            chunk = b""
        pos += len(chunk)
        buf += chunk
        *lines, buf = buf.split(b"\n")
        stop = False
        # PERFREC_CONT_EARLY (default 1): the continuous recorder starts once the kernel process exists (few tasks
        # to synthesize; later processes inherit), instead of at profstart
        if a.cont and a.perf and crec is None and cg and early and snapshot(cg)[0]:
            crec = cont_start(a, cg)
        for raw in lines:
            l = raw.decode("utf-8", "replace")
            j = l.find("@@PERF")
            if j >= 0:
                a.marks.write("%.6f\t%s\n" % (time.monotonic(), l[j:j + 300].replace("\t", " ")))
                a.marks.flush()
            if scnt and not scnt_done and scnt[0] in l and cg:
                scnt_done = True
                kp = snapshot(cg)[0]
                if kp:
                    def _sc(kp=kp):
                        out = os.path.join(a.run_dir, "syscount.txt")
                        a.marks.write("%.6f\tsyscount start pid %d secs %s\n" % (time.monotonic(), kp, scnt[1]))
                        a.marks.flush()
                        with open(out, "w") as f:
                            r = subprocess.run([scbin, str(kp), scnt[1]], stdout=f, stderr=subprocess.STDOUT,
                                               env=dict(os.environ, SYSCOUNT_LOG=os.path.join(a.run_dir, "syscount-log.txt"))).returncode
                        a.marks.write("%.6f\tsyscount end rc=%d\n" % (time.monotonic(), r))
                        a.marks.flush()
                    threading.Thread(target=_sc, daemon=True).start()
            if "@@PERF profstart" in l and cg and passs is None:
                passs = (snapshot(cg)[1], csw_snap(cg), time.monotonic())
            if "@@PERF profstop" in l and cg and passs is not None:
                s1, c1, m1 = snapshot(cg)[1], csw_snap(cg), time.monotonic()
                with open(os.path.join(a.run_dir, "cpu-all.json"), "w") as f:
                    json.dump({"op": "all", "wall_s": round(m1 - passs[2], 2), "t0_mono": round(passs[2], 6),
                               "t1_mono": round(m1, 6), "cpu": csw_diff(passs[1], c1, diff(passs[0], s1))}, f, indent=1)
            if a.cont and crec is not None and len(crec) == 2 and "@@PERF profstop" in l:
                # stopped at profstop: perf must finish while the VM (whose pid namespace it shares) is still up
                t = threading.Thread(target=cont_stop, args=(a, crec))
                t.start()
                ths.append(t)
            if a.cont and a.perf and crec is None and cg and ("@@PERF profstart" in l or "@@PERF loopstart " in l):
                crec = cont_start(a, cg)
            i = l.find("@@PERF loopstart ")
            if i >= 0 and cg:
                op, secs = l[i:].split()[2:4]
                k, _ = snapshot(cg)
                ns = procs(cg).get(k, (0, []))[1] if k else []
                kpid_ns = ns[-1] if ns else None
                t = threading.Thread(target=window, args=(a, op, int(float(secs)), cg, kpid_ns))
                t.start()
                ths.append(t)
            if "EXIT=" in l:
                stop = True
        if stop or os.path.exists(done):
            break
        time.sleep(0.2)
    for t in ths:
        t.join()
    cont_stop(a, crec)


if __name__ == "__main__":
    main()
