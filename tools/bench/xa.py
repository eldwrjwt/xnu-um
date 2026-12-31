#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""xa.py RUN_DIR [TOP]: per-phase XNU attribution of a boot that ran tests/bench/guest/xa.sh (PROFILE=prof, PERFREC=1,
XNU_UM_SKAS_STATS=N). For each window (login, settled, launch):

  - syscalls and Mach traps by on-CPU time (DTrace systrace aggregation from the guest): count, wall, on-vCPU
    (vtimestamp), off-vCPU (wall - on: blocking by design, lock blocking, or waiting for a vCPU in XNU's run queue);
  - the on-vCPU split from perf (perf-PHASE.data, cpu-clock user-mode callchains of the vcpu threads, 1 sample =
    1/FREQ s of user CPU): XNU code, lock spin (hw_lock / lck_* contended), host runtime user code (hostfs, as_batch,
    ...). on-vCPU minus perf user CPU is host-kernel or host-blocked time inside a synchronous host op (pread, mmap,
    futex on the mailbox) or host preemption of the vCPU thread;
  - faults: SKAS "kern after FAULT", faultsamp counters, vm_stat, DAX / slide / uchunk sysctls, and the perf fault
    paths by mechanism (faultprof.MECH);
  - the SKAS host-op totals of the window (hfs_* by op, as_batch, mailbox trip) and the vCPU-time line.
Writes RUN_DIR/xa.json.
"""
import bisect, collections, json, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import perfsym  # noqa: E402
import faultprof  # noqa: E402

RE_STAMP = re.compile(r"^\+\s*(-?[\d.]+) (.*)$")
RE_ROW = re.compile(r"^\s+(\S.*?)\s{2,}(\d+)\s+([\d.]+)\s+([\d.]+)")
RE_VCPU = re.compile(r"vCPU time over ([\d.]+) s wall: uthread_run ([\d.]+) s, cpu_idle ([\d.]+) s, hfs ([\d.]+) s")
RE_ANS = re.compile(r"xnu answer (.+?)\s+(\d+)\s+mean\s+([\d.]+) us")
RE_ASB = re.compile(r"^\s+(as_batch total|as->lock wait|under the lock|mailbox trip|stub mm thread)\s+(\d+)\s+([\d.]+)")
LOCK = {"_hw_lock_lock_contended", "_lck_rw_lock_shared_gen", "_lck_rw_lock_exclusive_gen", "_lck_mtx_lock_contended",
        "_lck_mtx_lock_spin_contended", "_lck_spin_lock_contended", "_hw_lck_ticket_contended", "_lck_ticket_contended",
        "_hw_wait_while_equals32", "_hw_wait_while_equals64", "_lck_mtx_lock_adaptive_spin"}
INTERPOSE = {"_dtrace_systrace_syscall", "_dtrace_machtrace_syscall"}
FREQ = 999.0


def parse(d):
    r = {"win": {}, "dt": collections.defaultdict(dict), "dtp": collections.defaultdict(dict), "stats": {},
         "sysctl": collections.defaultdict(dict), "vmstat": collections.defaultdict(dict), "launch": [], "notes": [],
         "dumps": []}
    cur = None
    with open(os.path.join(d, "stamped.log"), errors="replace") as f:
        for line in f:
            m = RE_STAMP.match(line.rstrip("\n"))
            if not m:
                continue
            t, l = float(m.group(1)), m.group(2)
            if "skas profile (count" in l:
                cur = {"t": t, "rows": {}, "ans": {}, "asb": {}}
                r["dumps"].append(cur)
                continue
            if cur is not None and "@@PERF" not in l:
                a = RE_ANS.search(l)
                if a:
                    cur["ans"][a.group(1).strip()] = (int(a.group(2)), int(a.group(2)) * float(a.group(3)) / 1e3)
                    continue
                v = RE_VCPU.search(l)
                if v:
                    cur["vcpu"] = tuple(float(x) for x in v.groups())
                    continue
                b = RE_ASB.match(l)
                if b:
                    cur["asb"][b.group(1)] = (int(b.group(2)), float(b.group(3)))
                    continue
                w = RE_ROW.match(l)
                if w and not w.group(1).startswith("xnu answer"):
                    cur["rows"].setdefault(w.group(1).strip(), (int(w.group(2)), float(w.group(3))))
            i = l.find("@@PERF ")
            if i < 0:
                continue
            p = l[i + 7:].split()
            if len(p) >= 3 and p[0] == "loopstart":
                r["win"].setdefault(p[1], {})["t0"] = t
                r["win"][p[1]]["secs"] = int(p[2])
            if not p or p[0] != "xa" or len(p) < 2:
                continue
            if p[1] == "window" and len(p) >= 3:
                r["win"].setdefault(p[2], {})["t1"] = t
            elif p[1] == "dt" and len(p) >= 4:
                ph = p[2]
                kv = dict(x.split("=", 1) for x in p[4:] if "=" in x)
                if p[3] == "P":
                    r["dtp"][ph][" ".join(x for x in p[4:] if "=" not in x)] = int(kv.get("c", 0))
                elif len(p) >= 5 and p[3] in ("u", "m"):
                    r["dt"][ph][(p[3], p[4])] = {k: int(v) for k, v in kv.items()}
            elif p[1] == "stats" and len(p) >= 3:
                r["stats"][p[2]] = {k: float(v) for k, v in (x.split("=", 1) for x in p[3:] if "=" in x)}
                r["stats"][p[2]]["t"] = t
            elif p[1] == "sysctl" and len(p) >= 4:
                s = " ".join(p[3:])
                if ":" in s:
                    k, v = s.split(":", 1)
                    r["sysctl"][p[2]][k.strip()] = v.strip()
            elif p[1] == "vmstat" and len(p) >= 4:
                s = " ".join(p[3:])
                if ":" in s:
                    k, v = s.split(":", 1)
                    try:
                        r["vmstat"][p[2]][k.strip()] = int(v.strip().rstrip("."))
                    except ValueError:
                        pass
            elif p[1] == "launch":
                r["launch"].append(" ".join(p[2:]))
            elif p[1] in ("dtrace", "dock_up", "begin", "done"):
                r["notes"].append("%.1f %s" % (t, " ".join(p[1:])))
    return r


def dump_at(dumps, t):
    a = [x for x in dumps if x["t"] <= t]
    return a[-1] if a else None


def skas_delta(dumps, t0, t1):
    a, b = dump_at(dumps, t0), dump_at(dumps, t1)
    if not a or not b or a is b:
        return None
    out = {"t0": a["t"], "t1": b["t"], "rows": {}, "ans": {}, "asb": {}}
    for k, (n, ms) in b["rows"].items():
        n0, ms0 = a["rows"].get(k, (0, 0.0))
        if n - n0:
            out["rows"][k] = (n - n0, round(ms - ms0, 1))
    for k, (n, ms) in b["asb"].items():
        n0, ms0 = a["asb"].get(k, (0, 0.0))
        out["asb"][k] = (n - n0, round(ms - ms0, 1))
    for k, (n, ms) in b["ans"].items():
        if k in a["ans"]:
            out["ans"][k] = (n - a["ans"][k][0], round(ms - a["ans"][k][1], 1))
    if "vcpu" in a and "vcpu" in b:
        out["vcpu"] = [round(y - x, 2) for x, y in zip(a["vcpu"], b["vcpu"])]
    return out


def perf_classify(d, ph, addrs, names):
    data = os.path.abspath(os.path.join(d, "perf-%s.data" % ph))
    if not os.path.exists(data) or os.path.getsize(data) == 0:
        return None
    lo, hi = (addrs[0], addrs[-1] + 0x100000) if addrs else (0, 0)
    K = perfsym.K
    txt = subprocess.run([os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "drun.sh"), "--memory=1024m",
                          "--cpuset-cpus=" + os.environ.get("PERFSYM_CPUS", "6,7,14,15"),
                          "--name", "xnu-um-perf-rec-xa-%d" % os.getpid(), "-u", "%d:%d" % (os.getuid(), os.getgid()),
                          "--network", "none", "-v", K + "/scratch:/k/scratch:ro", "-v", perfsym.R + ":/k/" + os.path.basename(perfsym.R) + ":ro", "xnu-um-skas-perf:latest", "perf", "script", "-i", "/k" + data[len(K):],
                          "-F", "comm,tid,ip,sym,dso"], capture_output=True, text=True).stdout

    def sym(ip, s, dso):
        if lo <= ip < hi:
            i = bisect.bisect_right(addrs, ip) - 1
            return names[i] if i >= 0 else "?"
        if 0xff00000000 <= ip < 0x10000000000:
            return "[kext]"
        return "host:" + (s if s and s != "[unknown]" else os.path.basename(dso.strip("()")))

    res = {"sc": collections.defaultdict(collections.Counter), "fault": collections.Counter(),
           "fmech": collections.Counter(), "tot": collections.Counter(), "other": collections.Counter()}
    comm, stack = None, []

    def sub(st):
        if st[0].startswith("host:"):
            return "host"
        if set(st) & LOCK:
            return "lock"
        return "xnu"

    def flush():
        if comm is None or not stack or not comm.startswith("vcpu"):
            return
        res["tot"]["vcpu"] += 1
        st = set(stack)
        for key, ent in (("u", "_unix_syscall64"), ("m", "_mach_call_munger64")):
            if ent in st:
                i = stack.index(ent)
                h = "?"
                for j in range(i - 1, -1, -1):
                    if stack[j] not in INTERPOSE:
                        h = stack[j]
                        break
                h = h[1:] if h.startswith("_") else h
                res["sc"][(key, h)][sub(stack)] += 1
                res["tot"]["sc_" + key] += 1
                return
        if "_um_fault_around" in st:
            root = "around"
        elif "_user_trap" in st and ("_vm_fault_internal" in st or "_vm_fault$XNU_INTERNAL" in st):
            root = "vm"
        elif "_um_fast_fault" in st:
            root = "fast"
        elif "_vm_fault_internal" in st or "_um_kfault" in st:
            root = "kernel"
        else:
            res["tot"]["other"] += 1
            leaf = next((s for s in stack if not s.startswith("host:")), stack[0])
            res["other"][(sub(stack), leaf)] += 1
            return
        res["tot"]["fault"] += 1
        res["fault"][(root, sub(stack))] += 1
        b = "other"
        for name, syms in faultprof.MECH:
            if st.intersection(syms):
                b = name
                break
        res["fmech"][(root, b)] += 1

    for line in txt.splitlines():
        if not line.strip():
            flush()
            comm, stack = None, []
            continue
        if not line.startswith("\t"):   # sample header (perf pads comm with leading spaces); ip lines start with a tab
            flush()
            comm, stack = line.split()[0], []
            continue
        m = re.match(r"\s+([0-9a-f]+)\s+(.*?)\s*(\(.*\))?$", line)
        if m:
            stack.append(sym(int(m.group(1), 16), m.group(2), m.group(3) or ""))
    flush()
    return res


def num(s):
    try:
        return int(str(s).split()[0])
    except (ValueError, IndexError):
        return None


def main():
    d = sys.argv[1]
    top = int(sys.argv[2]) if len(sys.argv) > 2 else 25
    r = parse(d)
    with open(os.path.join(d, "record.json")) as f:
        rec = json.load(f)
    addrs, names = perfsym.kernel_syms(rec)
    out = {"run": os.path.basename(d.rstrip("/")), "notes": r["notes"], "launch": r["launch"], "phases": {}}
    for n in r["notes"]:
        print("note", n)
    for l in r["launch"]:
        print("launch", l)
    for ph in (os.environ.get("XA_PHASES") or "login,settled,launch").split(","):   # XA_PHASES: other loopstart names
        w = r["win"].get(ph, {})
        if "t0" not in w:
            continue
        t0, t1 = w["t0"], w.get("t1", w["t0"] + w["secs"])
        po = {"t0": t0, "t1": t1}
        print("\n==== %s: host %.1f-%.1f s (%.1f s)" % (ph, t0, t1, t1 - t0))
        sk = skas_delta(r["dumps"], t0, t1)
        po["skas"] = sk
        cpu = None
        try:
            with open(os.path.join(d, "cpu-%s.json" % ph)) as f:
                cpu = json.load(f)
        except OSError:
            pass
        if cpu:
            vu = sum(v["user_s"] for k, v in cpu["cpu"].items() if "vcpu" in k)
            vs = sum(v["sys_s"] for k, v in cpu["cpu"].items() if "vcpu" in k)
            po["vcpu_cpu"] = {"wall_s": cpu["wall_s"], "user_s": round(vu, 2), "sys_s": round(vs, 2)}
            print("vcpu threads (perfrec, %.1f s): user %.2f s, Linux sys %.2f s" % (cpu["wall_s"], vu, vs))
        if sk:
            print("skas dumps %.1f-%.1f: vCPU line (wall, uthread_run, cpu_idle, hfs) = %s" % (sk["t0"], sk["t1"], sk.get("vcpu")))
            for k in ("kern after SYSCALL", "kern after FAULT", "kern after INTR", "guest+trap"):
                if k in sk["rows"]:
                    n_, ms = sk["rows"][k]
                    print("  %-20s %9d %10.1f ms %8.2f us" % (k, n_, ms, ms * 1e3 / max(n_, 1)))
            hf = sorted(((k, v) for k, v in sk["rows"].items() if k.startswith("hfs_")), key=lambda x: -x[1][1])
            print("  hostfs total %.1f ms: %s" % (sum(v[1] for k, v in hf), ", ".join("%s %d/%.0fms" % (k, v[0], v[1]) for k, v in hf[:10])))
            print("  as_batch: %s" % ", ".join("%s %d/%.0fms" % (k, v[0], v[1]) for k, v in sk["asb"].items()))
            print("  xnu answer (top-12 classes, wall incl. blocking): %s" % ", ".join("%s %d/%.0fms" % (k, v[0], v[1]) for k, v in sorted(sk["ans"].items(), key=lambda x: -x[1][0])))
        pf = perf_classify(d, ph, addrs, names)
        if pf:
            tv = pf["tot"]["vcpu"]
            print("perf vcpu samples %d (%.1f s): syscalls %d, traps %d, faults %d, other %d" % (
                tv, tv / FREQ, pf["tot"]["sc_u"], pf["tot"]["sc_m"], pf["tot"]["fault"], pf["tot"]["other"]))
        dt = r["dt"].get(ph, {})
        rows = []
        keys = set(dt) | (set(pf["sc"]) if pf else set())
        for k in keys:
            x = dt.get(k, {})
            ps = pf["sc"].get(k, collections.Counter()) if pf else collections.Counter()
            rows.append({"cls": k[0], "name": k[1], "n": x.get("n"), "wall_s": x.get("w", 0) / 1e9 if x else None,
                         "cpu_s": x.get("c", 0) / 1e9 if x else None,
                         "perf_s": {s: round(v / FREQ, 3) for s, v in ps.items()}})
        rows.sort(key=lambda z: -(z["cpu_s"] if z["cpu_s"] is not None else sum(z["perf_s"].values())))
        tot_c = sum(z["cpu_s"] or 0 for z in rows)
        tot_w = sum(z["wall_s"] or 0 for z in rows)
        tot_n = sum(z["n"] or 0 for z in rows)
        print("syscalls+traps (DTrace): %d calls, on-vCPU %.2f s, wall %.2f s; %d names" % (tot_n, tot_c, tot_w, len(dt)))
        print("  %-1s %-28s %8s %8s %8s %8s %7s | perf: %6s %6s %6s %8s" % ("", "name", "count", "onCPU_s", "us/call", "off_s",
                                                                       "share", "xnu_s", "lock_s", "host_s", "rest_s"))
        for z in rows[:top]:
            ps = z["perf_s"]
            pu = sum(ps.values())
            c = z["cpu_s"]
            print("  %-1s %-28s %8s %8s %8s %8s %6s%% | %6.2f %6.2f %6.2f %8s" % (
                z["cls"], z["name"][:28], z["n"] if z["n"] is not None else "-",
                "%.2f" % c if c is not None else "-", "%.1f" % (c * 1e6 / z["n"]) if c and z["n"] else "-",
                "%.2f" % (z["wall_s"] - c) if c is not None else "-", "%.1f" % (100 * c / tot_c) if c and tot_c else "-",
                ps.get("xnu", 0), ps.get("lock", 0), ps.get("host", 0), "%.2f" % (c - pu) if c is not None else "-"))
        po["calls"] = rows
        if r["dtp"].get(ph):
            print("  on-vCPU syscall time by process: %s" % ", ".join("%s %.2fs" % (k, v / 1e9) for k, v in sorted(r["dtp"][ph].items(), key=lambda x: -x[1])[:12]))
            po["by_proc"] = r["dtp"][ph]
        # faults
        s0, s1 = r["stats"].get(ph + ".0"), r["stats"].get(ph + ".1")
        fo = {}
        if s0 and s1:
            fo["counters"] = {k: int(s1[k] - s0[k]) for k in s1 if k in s0 and k != "t"}
        v0, v1 = r["vmstat"].get(ph + ".0", {}), r["vmstat"].get(ph + ".1", {})
        fo["vmstat"] = {k: v1[k] - v0[k] for k in v1 if k in v0 and v1[k] != v0[k]}
        c0, c1 = r["sysctl"].get(ph + ".0", {}), r["sysctl"].get(ph + ".1", {})
        fo["sysctl"] = {}
        for k in c1:
            a_, b_ = num(c0.get(k)), num(c1[k])
            if a_ is not None and b_ is not None:
                fo["sysctl"][k.replace("machdep.um.", "")] = b_ - a_
            else:
                fo["sysctl"][k.replace("machdep.um.", "")] = [c0.get(k), c1[k]]
        print("faults: counters %s" % fo.get("counters"))
        print("  vm_stat %s" % {k: v for k, v in fo["vmstat"].items() if "fault" in k.lower() or "zero" in k.lower() or "copy" in k.lower() or "page" in k.lower()})
        print("  sysctl %s" % fo["sysctl"])
        if pf:
            fo["perf"] = {"%s/%s" % k: round(v / FREQ, 3) for k, v in pf["fault"].items()}
            fo["perf_mech"] = {"%s/%s" % k: round(v / FREQ, 3) for k, v in pf["fmech"].most_common()}
            print("  perf fault path/sub (s): %s" % ", ".join("%s %.2f" % (k, v) for k, v in sorted(fo["perf"].items(), key=lambda x: -x[1])))
            print("  perf fault path/mechanism (s): %s" % ", ".join("%s %.2f" % (k, v) for k, v in list(fo["perf_mech"].items())[:18]))
            po["perf_other"] = [["%s/%s" % k, round(v / FREQ, 3)] for k, v in pf["other"].most_common(15)]
            print("  perf other (not syscall/fault) top: %s" % ", ".join("%s %.2f" % (k, v) for k, v in po["perf_other"]))
        po["faults"] = fo
        out["phases"][ph] = po
    with open(os.path.join(d, "xa.json"), "w") as f:
        json.dump(out, f, indent=1, default=str)


if __name__ == "__main__":
    main()
