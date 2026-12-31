#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""faultprof.py RUN_DIR [RUN_DIR ...]: fault attribution of boots that ran tests/bench/guest/faultprof.sh
with PROFILE=prof, a HOSTBIN wrapper that sets XNU_UM_SKAS_STATS, and (for the time split) PERFREC=1.

Per run it reads:
  - console.log "@@PERF fs ..." lines (faultsamp: sampled vm faults by kind and process; counters before / after the
    window: machdep.um.stats, uchunk, slide, DAX, vm_stat; proc_taskinfo per process before / after);
  - stamped.log SKAS dumps ("kern after FAULT" = host-measured kernel time after a user fault, all kinds), the last
    dump before and after the sampling window;
  - perf-faultsamp.data (perfrec.py, cpu-clock on the xnu-um process): every vCPU sample whose callchain is in a fault
    path is put in one mechanism bucket (first match in MECH order).
Prints the tables and writes RUN_DIR/faultprof.json. With several runs it also prints the sum over the runs.
"""
import collections, json, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import perfsym  # noqa: E402  (kernel_syms, K)

KINDS = ["sr-text", "sr-data", "sr-data-w", "file", "file-w", "u0", "u0-w", "zf", "zf-w", "cow-w", "anon-prot", "gone",
         "transient"]
# mechanism buckets for fault-path perf samples: (name, symbols any of which in the callchain selects it)
MECH = [
    ("cs-validate", ("_cs_validate_page", "_cs_validate_range", "_vm_page_validate_cs_mapped")),
    ("dax-fill", ("_um_dax_pager_data_request", "_um_dax_fill_page")),
    ("slide", ("_shared_region_pager_data_request", "_um_srp_window_page", "_vm_shared_region_slide_page")),
    ("pagein", ("_vnode_pager_data_request", "_vnode_pagein", "_apple_protect_pager_data_request")),
    ("decompress", ("_vm_compressor_pager_get", "_vm_decompressor_lock", "_c_decompress_page")),
    ("zero-fill", ("_vm_page_zero_fill", "_pmap_zero_page", "_bzero_phys", "_pmap_zero_part_page", "_vm_um_uchunk_fill",
                   "_vm_um_uchunk_take", "_vm_um_fault_near", "_vm_page_grab_options", "_vm_page_grab_finalize")),
    ("cow-copy", ("_vm_page_copy", "_pmap_copy_page", "_bcopy_phys", "_vm_fault_copy")),
    ("range-info", ("_vm_map_page_range_info_internal",)),
    ("pmap-disconnect", ("_pmap_disconnect_options", "_um_pv_op_locked")),
    ("map-lookup", ("_vm_map_lookup_object_and_lock_entry", "_vm_map_range_sh_lock", "___vmrl_lock_streaming",
                    "_vm_map_lookup_or_next")),
    ("host-queue", ("_um_q_flush_locked",)),
    ("nested-replay", ("_umpt_visit", "_um_replay_cb")),
    ("lock-wait", ("_hw_lock_lock_contended", "_lck_rw_lock_shared_gen", "_lck_rw_lock_exclusive_gen",
                   "_lck_mtx_lock_contended")),
    ("pmap-enter", ("_pmap_enter_options", "_pmap_enter_options_addr", "_um_pmap_user_enter", "st_as_batch",
                    "_vm_fault_enter")),
]
DEBUG = os.environ.get("FAULTPROF_DEBUG") == "1"
RE_STAMP = re.compile(r"^\+\s*(-?[\d.]+) (.*)$")


def parse_console(d):
    r = {"kinds": {}, "procs": {}, "tags": {}, "files": {}, "win": [], "stats": {}, "sysctl": {}, "vmstat": {},
         "tasks": {"0": {}, "1": {}}, "total": {}, "loop_t": None}
    with open(os.path.join(d, "stamped.log"), errors="replace") as f:
        for line in f:
            m = RE_STAMP.match(line.rstrip("\n"))
            if not m:
                continue
            t, l = float(m.group(1)), m.group(2)
            i = l.find("@@PERF ")
            if i < 0:
                continue
            l = l[i + 7:]
            p = l.split()
            if p[:2] == ["loopstart", "faultsamp"]:
                r["loop_t"], r["loop_secs"] = t, int(p[2])
            if not p or p[0] != "fs" or len(p) < 2:
                continue
            w = p[1]
            kv = dict(x.split("=", 1) for x in p[2:] if "=" in x)
            if w == "total":
                r["total"] = kv
                r["end_t"] = t
            elif w == "kind":
                r["kinds"][p[2]] = {k: int(v) for k, v in kv.items()}
            elif w == "proc":
                name = " ".join(p[2:-len(KINDS)])
                r["procs"][name] = dict(zip(KINDS, map(int, p[-len(KINDS):])))
            elif w == "tag":
                r["tags"][int(p[2])] = {k: int(v) for k, v in kv.items()}
            elif w == "file":
                r["files"][p[2]] = {k: int(v) for k, v in kv.items()}
            elif w == "win":
                r["win"].append([int(p[2])] + [int(x.split("=")[1]) for x in p[3:]])
            elif w.startswith("stats"):
                r["stats"][w[5:]] = {k: float(v) for k, v in kv.items()}
                r["stats"][w[5:]]["host_t"] = t
            elif w.startswith("sysctl"):
                s = " ".join(p[2:])
                if ":" in s:
                    k, v = s.split(":", 1)
                    r["sysctl"].setdefault(w[6:], {})[k.strip()] = v.strip()
            elif w.startswith("vmstat"):
                s = " ".join(p[2:])
                if ":" in s:
                    k, v = s.split(":", 1)
                    try:
                        r["vmstat"].setdefault(w[6:], {})[k.strip()] = int(v.strip().rstrip("."))
                    except ValueError:
                        pass
            elif w.startswith("task"):
                pid, name = int(p[2]), " ".join(x for x in p[3:] if "=" not in x)
                r["tasks"][w[4:]][pid] = dict({k: int(v) for k, v in kv.items()}, name=name)
    return r


def skas_fault_ms(d, t0, t1):
    """'kern after FAULT' and 'uthread_run -> FAULT' ms, delta between the last dumps at or before t0 and t1."""
    dumps, cur = [], None
    with open(os.path.join(d, "stamped.log"), errors="replace") as f:
        for line in f:
            m = RE_STAMP.match(line.rstrip("\n"))
            if not m:
                continue
            t, l = float(m.group(1)), m.group(2)
            if "skas profile (count" in l:
                cur = {"t": t}
                dumps.append(cur)
            elif cur is not None:
                mm = re.match(r"\s+(kern after FAULT|kern after SYSCALL|guest\+trap)\s+(\d+)\s+([\d.]+)", l)
                if mm:
                    cur[mm.group(1)] = (int(mm.group(2)), float(mm.group(3)))
                v = re.search(r"vCPU time over ([\d.]+) s wall: uthread_run ([\d.]+) s, cpu_idle ([\d.]+) s", l)
                if v:
                    cur["vcpu"] = (float(v.group(1)), float(v.group(2)), float(v.group(3)))
    a = [x for x in dumps if x["t"] <= t0 and "kern after FAULT" in x]
    b = [x for x in dumps if x["t"] <= t1 and "kern after FAULT" in x]
    if not a or not b or a[-1] is b[-1]:
        return None
    a, b = a[-1], b[-1]
    out = {"t0": a["t"], "t1": b["t"]}
    for k in ("kern after FAULT", "kern after SYSCALL", "guest+trap"):
        if k in a and k in b:
            out[k] = {"count": b[k][0] - a[k][0], "ms": round(b[k][1] - a[k][1], 1)}
    if "vcpu" in a and "vcpu" in b:
        out["wall_s"] = round(b["vcpu"][0] - a["vcpu"][0], 2)
        out["idle_s"] = round(b["vcpu"][2] - a["vcpu"][2], 2)
    return out


def perf_mech(d):
    data = os.path.join(d, "perf-faultsamp.data")
    if not os.path.exists(data):
        return None
    with open(os.path.join(d, "record.json")) as f:
        rec = json.load(f)
    addrs, names = perfsym.kernel_syms(rec)
    import bisect
    lo, hi = (addrs[0], addrs[-1] + 0x100000) if addrs else (0, 0)
    K = perfsym.K
    txt = subprocess.run([os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "tools", "drun.sh"), "--memory=1024m", "--name", "xnu-um-perf-rec-scr-%d" % os.getpid(),
                          "-u", "%d:%d" % (os.getuid(), os.getgid()), "--network", "none", "-v", K + "/scratch:/k/scratch:ro", "-v", perfsym.R + ":/k/" + os.path.basename(perfsym.R) + ":ro", "xnu-um-skas-perf:latest",
                          "perf", "script", "-i", "/k" + data[len(K):], "-F", "comm,tid,ip,sym"],
                         capture_output=True, text=True).stdout
    tot = collections.Counter()
    mech = collections.Counter()
    incl = collections.Counter()
    comm, stack = None, []
    dbg = collections.defaultdict(collections.Counter)

    def sym(ip, s):
        if lo <= ip < hi:
            i = bisect.bisect_right(addrs, ip) - 1
            return names[i] if i >= 0 else "?"
        return s

    def flush():
        if comm is None or not stack or not comm.startswith("vcpu"):
            return
        tot["vcpu"] += 1
        st = set(stack)
        if "_um_fault_around" in st:
            root = "user-around"         # um_user_loop calls it after user_trap returned (um_trap.c)
        elif "_user_trap" in st and ("_vm_fault_internal" in st or "_vm_fault$XNU_INTERNAL" in st):
            root = "user-vm"
        elif "_um_fast_fault" in st:
            root = "user-fast"
        elif "_vm_fault_internal" in st or "_um_kfault" in st:
            root = "kernel"
        elif "_proc_info" in st:
            tot["sampler"] += 1
            return
        else:
            return
        tot[root] += 1
        b = "other"
        for name, syms in MECH:
            if st.intersection(syms):
                b = name
                break
        mech[(root, b)] += 1
        if DEBUG and (b in ("other", "pmap-enter") or root == "user-around"):
            dbg[(root, b)].update(st)
        for name, syms in MECH:
            if st.intersection(syms):
                incl[(root, name)] += 1

    for line in txt.splitlines():
        if not line.strip():
            flush()
            comm, stack = None, []
            continue
        if not line.startswith((" ", "\t")):
            flush()
            comm, stack = line.split()[0], []
            continue
        m = re.match(r"\s+([0-9a-f]+)\s+(.*?)\s*$", line)
        if m:
            stack.append(sym(int(m.group(1), 16), m.group(2)))
    flush()
    for k, c in dbg.items():
        print("debug %s/%s (%d samples): %s" % (k[0], k[1], mech[k], ", ".join("%s:%d" % x for x in c.most_common(45))))
    return {"samples": dict(tot), "mech": {"%s/%s" % k: v for k, v in mech.items()},
            "incl": {"%s/%s" % k: v for k, v in incl.items()}}


def uchunk(s):
    return {k: int(v) for k, v in (x.split(":") for x in s.split())} if s else {}


def analyse(d):
    c = parse_console(d)
    out = {"run": os.path.basename(d.rstrip("/"))}
    s0, s1 = c["stats"].get("0"), c["stats"].get("1")
    if s0 and s1:
        out["counters"] = {k: int(s1[k] - s0[k]) for k in ("vm", "fast", "around", "kfaults", "as_batch")}
        out["window_host_s"] = [round(s0["host_t"], 2), round(s1["host_t"], 2)]
        out["skas"] = skas_fault_ms(d, s0["host_t"], s1["host_t"])
    u0, u1 = uchunk(c["sysctl"].get("0", {}).get("machdep.um.uchunk")), uchunk(c["sysctl"].get("1", {}).get("machdep.um.uchunk"))
    out["uchunk"] = {k: u1[k] - u0.get(k, 0) for k in u1}
    for k in ("machdep.um.slide_pages", "machdep.um.dax_pages", "machdep.um.dax_validated", "machdep.um.dax_maps"):
        try:
            out[k.split(".")[-1]] = int(c["sysctl"]["1"][k]) - int(c["sysctl"]["0"][k])
        except (KeyError, ValueError):
            pass
    v0, v1 = c["vmstat"].get("0", {}), c["vmstat"].get("1", {})
    out["vm_stat"] = {k: v1[k] - v0[k] for k in v1 if k in v0 and k.startswith(("Pages zero", "Copy-on-write",
                                                                                 "Pageins", "Translation",
                                                                                 "Decompressions", "Pages reactivated"))}
    out["sampled"] = c["kinds"]
    out["total"] = c["total"]
    out["procs"] = c["procs"]
    out["tags"] = c["tags"]
    out["files"] = c["files"]
    out["win"] = c["win"]
    t0, t1 = c["tasks"]["0"], c["tasks"]["1"]
    task = collections.defaultdict(lambda: collections.Counter())
    for pid, v in t1.items():
        a = t0.get(pid) if t0.get(pid, {}).get("name") == v["name"] else None
        for k in ("faults", "cow", "pageins", "cpu_ms"):
            task[v["name"]][k] += v[k] - (a[k] if a else 0)
    out["task_delta"] = {k: dict(v) for k, v in task.items()}
    out["perf"] = perf_mech(d)
    with open(os.path.join(d, "faultprof.json"), "w") as f:
        json.dump(out, f, indent=1)
    return out


def report(rs):
    n = len(rs)
    agg = collections.Counter()
    for r in rs:
        for k, v in r["sampled"].items():
            for kk, vv in v.items():
                agg[(k, kk)] += vv
    allrec = sum(agg[(k, "n")] for k in KINDS)
    print("runs: %s" % ", ".join(r["run"] for r in rs))
    for r in rs:
        ct, sk = r.get("counters", {}), r.get("skas") or {}
        print("%s: window %s host s; vm faults %s, fast %s, fault-around pages %s, kfaults %s; sampled %s (%s bursts); "
              "kern after FAULT %s ms over %s s wall, idle %s s; uchunk filled %s entered %s; dax_pages %s, "
              "dax_validated %s, slide_pages %s" % (
                  r["run"], r.get("window_host_s"), ct.get("vm"), ct.get("fast"), ct.get("around"), ct.get("kfaults"),
                  r["total"].get("recs"), r["total"].get("bursts"), (sk.get("kern after FAULT") or {}).get("ms"),
                  sk.get("wall_s"), sk.get("idle_s"), r["uchunk"].get("filled"), r["uchunk"].get("entered"),
                  r.get("dax_pages"), r.get("dax_validated"), r.get("slide_pages")))
        print("   vm_stat deltas: %s" % r["vm_stat"])
    print("\nsampled vm faults by kind (sum of %d runs):" % n)
    print("| kind | share | exec | not present | same 64 KiB block | same 256 KiB block |")
    print("|---|---|---|---|---|---|")
    for k in KINDS:
        nn = agg[(k, "n")]
        if nn:
            print("| %s | %.1f%% | %.0f%% | %.0f%% | %.0f%% | %.0f%% |" % (
                k, 100.0 * nn / allrec, 100.0 * agg[(k, "exec")] / nn, 100.0 * agg[(k, "np")] / nn,
                100.0 * agg[(k, "clus64k")] / nn, 100.0 * agg[(k, "clus256k")] / nn))
    procs = collections.defaultdict(collections.Counter)
    for r in rs:
        for p, v in r["procs"].items():
            procs[p].update(v)
    top = sorted(procs, key=lambda p: -sum(procs[p].values()))[:12]
    print("\ntop processes by sampled vm faults (share of all samples; then the kind mix of that process):")
    print("| process | share | " + " | ".join(KINDS[:11]) + " |")
    print("|---|---|" + "---|" * 11)
    for p in top:
        t = sum(procs[p].values())
        print("| %s | %.1f%% | %s |" % (p, 100.0 * t / allrec, " | ".join(
            "%.0f" % (100.0 * procs[p][k] / t) if procs[p][k] else "" for k in KINDS[:11])))
    task = collections.defaultdict(collections.Counter)
    for r in rs:
        for p, v in r["task_delta"].items():
            task[p].update(v)
    print("\nproc_taskinfo deltas over the window (vm_fault calls incl. fault-around pages, COW, pageins), top 12:")
    for p in sorted(task, key=lambda p: -task[p]["faults"])[:12]:
        print("   %-34s faults %7d  cow %6d  pageins %5d  cpu %6d ms" % (p, task[p]["faults"] / n, task[p]["cow"] / n,
                                                                       task[p]["pageins"] / n, task[p]["cpu_ms"] / n))
    pm = collections.Counter()
    pi = collections.Counter()
    ps = collections.Counter()
    for r in rs:
        if r.get("perf"):
            pm.update(r["perf"]["mech"])
            pi.update(r["perf"]["incl"])
            ps.update(r["perf"]["samples"])
    if ps:
        v = ps["vcpu"]
        print("\nperf (vCPU samples %d): user vm fault %.1f%%, user fast fault %.1f%%, kernel-side %.1f%%, sampler "
              "(proc_info) %.1f%%" % (v, 100.0 * ps["user-vm"] / v, 100.0 * ps["user-fast"] / v,
                                      100.0 * ps["kernel"] / v, 100.0 * ps["sampler"] / v))
        print("| root / mechanism (exclusive, first match) | share of vCPU | inclusive |")
        print("|---|---|---|")
        for k, c in pm.most_common():
            print("| %s | %.1f%% | %.1f%% |" % (k, 100.0 * c / v, 100.0 * pi.get(k, c) / v))
    if ps:
        attribute(rs, pm, ps, agg, allrec, procs, task, top)
    tags = collections.Counter()
    for r in rs:
        for t, vv in r["tags"].items():
            tags[t] += vv["n"]
    print("\nanonymous / u0 sampled faults by VM tag: %s" % ", ".join("%s:%d" % x for x in tags.most_common(12)))
    files = collections.Counter()
    for r in rs:
        for fn, vv in r["files"].items():
            files[fn] += vv["n"]
    print("vnode-backed sampled faults by file: %s" % ", ".join("%s:%d" % x for x in files.most_common(10)))


# which sampled kinds each mechanism's time belongs to (the rest is spread over all kinds by count)
GROUPS = {
    # cs_validate_page is only called from um_dax_fill_page here (perfsym callers), so DAX kinds only; vnode-backed
    # ("file") faults are UBC and page in through the vnode pager
    "cs-validate": ("sr-text", "u0"), "dax-fill": ("sr-text", "u0"), "pagein": ("file",),
    "slide": ("sr-data", "sr-data-w"), "zero-fill": ("zf", "zf-w", "u0-w"), "cow-copy": ("cow-w", "sr-data-w", "u0-w"),
    "pmap-disconnect": ("cow-w", "sr-data-w", "u0-w"), "decompress": ("zf", "zf-w"),
}


def attribute(rs, pm, ps, agg, allrec, procs, task, top):
    """Scale the fault-path perf samples to the host-measured 'kern after FAULT' time and attribute it."""
    fault_ms = sum(((r.get("skas") or {}).get("kern after FAULT") or {}).get("ms", 0) for r in rs)
    fs = ps["user-vm"] + ps["user-fast"] + ps["user-around"]
    if not fault_ms or not fs:
        return
    per = fault_ms / fs
    # on-CPU: perf cpu-clock at 999 Hz for (loop SECS - 3) s (perfrec.py), scaled to the SKAS window length
    wall = sum((r.get("skas") or {}).get("wall_s", 0) for r in rs)
    pdur = sum(max(1, int(r["total"].get("secs", 36)) - 3) for r in rs)
    on = 1000.0 / 999 * wall / pdur if pdur else 0
    on_ms = fs * on
    print("\non-CPU fault time (perf samples x %.2f ms, scaled from %d s of perf to %.0f s of SKAS window): %.0f ms; "
          "'kern after FAULT' wall %.0f ms; off-CPU in fault handling (host mapping waits, blocking, preemption) %.0f ms"
          % (on, pdur, wall, on_ms, fault_ms, fault_ms - on_ms))
    print("| mechanism | on-CPU ms | share of on-CPU fault time |")
    print("|---|---|---|")
    mo = collections.Counter()
    for k, c in pm.items():
        root, m = k.split("/", 1)
        if root in ("user-vm", "user-around", "user-fast"):
            mo[(root, m)] += c
    for (root, m), c in mo.most_common():
        if 100.0 * c / fs >= 0.5:
            print("| %s / %s | %.0f | %.1f%% |" % (root, m, c * on, 100.0 * c / fs))
    vmf = sum(r.get("counters", {}).get("vm", 0) for r in rs)
    fast = sum(r.get("counters", {}).get("fast", 0) for r in rs)
    around = sum(r.get("counters", {}).get("around", 0) for r in rs)
    print("\nfault time: 'kern after FAULT' %.0f ms over the windows (sum of runs), split by the fault-path perf samples:"
          % fault_ms)
    for root, cnt in (("user-vm", vmf), ("user-around", around), ("user-fast", fast)):
        ms = ps[root] * per
        print("   %-12s %7.0f ms  %5.1f%%  %8d events  %.1f us each" % (root, ms, 100.0 * ps[root] / fs, cnt,
                                                                    1000.0 * ms / cnt if cnt else 0))
    print("| mechanism (user-vm + user-around + user-fast) | ms | share of fault time |")
    print("|---|---|---|")
    mech = collections.Counter()
    for k, c in pm.items():
        root, m = k.split("/", 1)
        if root in ("user-vm", "user-around", "user-fast"):
            mech[(root, m)] += c
    for (root, m), c in mech.most_common():
        print("| %s / %s | %.0f | %.1f%% |" % (root, m, c * per, 100.0 * c / fs))
    # user-vm time per sampled kind
    kn = {k: agg[(k, "n")] for k in KINDS}
    kms = collections.Counter()
    for (root, m), c in mech.items():
        ms = c * per
        if root != "user-vm":
            continue
        g = [k for k in GROUPS.get(m, ()) if kn.get(k)]
        tot = sum(kn[k] for k in g) if g else sum(kn.values())
        for k in (g or KINDS):
            kms[k] += ms * kn[k] / tot if tot else 0
    print("user-vm fault time by sampled kind (mechanism time to its kinds, generic time by count):")
    for k in KINDS:
        if kn[k]:
            print("   %-10s %6.0f ms  %5.1f%%  %.0f us per fault" % (k, kms[k], 100.0 * kms[k] / (ps["user-vm"] * per),
                                                                   1000.0 * kms[k] / (vmf * kn[k] / allrec)))
    # per process: user-vm by its kinds; fault-around + fast by its share of proc_taskinfo faults
    tf = sum(v["faults"] for v in task.values())
    other_ms = (ps["user-around"] + ps["user-fast"]) * per
    print("estimated fault time per process (user-vm from its sampled kinds; fault-around + fast faults by its share "
          "of proc_taskinfo faults):")
    rows = []
    for p in set(top) | set(sorted(task, key=lambda p: -task[p]["faults"])[:12]):
        vm_ms = sum(kms[k] * procs[p][k] / kn[k] for k in KINDS if kn.get(k)) if p in procs else 0
        oth = other_ms * task[p]["faults"] / tf if tf and p in task else 0
        rows.append((vm_ms + oth, p, vm_ms, oth))
    for t, p, a, b in sorted(rows, reverse=True)[:14]:
        print("   %-34s %6.0f ms (vm %5.0f, around+fast %5.0f)  %4.1f%% of fault time" % (p, t, a, b, 100.0 * t / fault_ms))
    savings(rs, mo, on, kn, allrec, vmf, procs, task, [p for _, p, _, _ in sorted(rows, reverse=True)[:10]])


SAVE_NOTE = """per-boot on-CPU savings estimates (ms per boot window; estimates, not measured):
  A  fault-around: drop VM_KERNEL_ADDRHASH in the UM_RESIDENT range query (60% of range-info, perfsym) and batch the
     per-page vm_fault (half of its other + map-lookup + lock + pmap-enter time); by the process's proc_taskinfo faults
  U  uchunk: zf-w faults in a 64 KiB block that already faulted in the same burst (clus64k), at the zf-w cost
  P5 shared slid runs: the slide time, by the process's sr-data / sr-data-w faults
  D  host-supplied page hashes for DAX code-signature checks: the cs-validate time, by sr-text + u0 faults
  E  global um_pmap_lock: the lock-wait time (all roots), by proc_taskinfo faults"""


def savings(rs, mo, on, kn, allrec, vmf, procs, task, top):
    n = len(rs)
    ms = lambda root, m: mo.get((root, m), 0) * on / n
    around_total = sum(c for (r, m), c in mo.items() if r == "user-around") * on / n
    a_save = 0.6 * ms("user-around", "range-info") + 0.5 * (ms("user-around", "other") + ms("user-around", "map-lookup") +
                                                          ms("user-around", "lock-wait") + ms("user-around", "pmap-enter"))
    zfw_cost = (ms("user-vm", "zero-fill") + sum(c for (r, m), c in mo.items() if r == "user-vm" and m in
                ("other", "map-lookup", "lock-wait", "pmap-enter")) * on / n * kn["zf-w"] / allrec) / max(1, vmf / n * (
                    kn["zf"] + kn["zf-w"] + kn["u0-w"]) / allrec)
    c64 = sum(r["sampled"].get("zf-w", {}).get("clus64k", 0) for r in rs) / max(1, kn["zf-w"])
    slide = ms("user-vm", "slide")
    cs = ms("user-vm", "cs-validate")
    lock = sum(c for (r, m), c in mo.items() if m == "lock-wait") * on / n
    tf = sum(v["faults"] for v in task.values()) or 1
    vmb = vmf / n
    print("\n" + SAVE_NOTE)
    print("   whole boot window: fault-around %.0f ms (A saves %.0f), uchunk-eligible zf-w %.0f%% at %.1f us, slide %.0f, "
          "cs-validate %.0f, lock-wait %.0f" % (around_total, a_save, 100 * c64, 1000 * zfw_cost, slide, cs, lock))
    print("| process | A fault-around | U uchunk | P5 slide sharing | D DAX hash | E pmap lock |")
    print("|---|---|---|---|---|---|")
    tot = collections.Counter()
    for p in top + ["(all processes)"]:
        if p == "(all processes)":
            row = tot
        else:
            pv, tv = procs.get(p, collections.Counter()), task.get(p, collections.Counter())
            fsh = tv["faults"] / tf
            row = {"A": a_save * fsh,
                   "U": vmb * pv["zf-w"] / allrec * c64 * zfw_cost,
                   "P5": slide * (pv["sr-data"] + pv["sr-data-w"]) / max(1, kn["sr-data"] + kn["sr-data-w"]),
                   "D": cs * (pv["sr-text"] + pv["u0"]) / max(1, kn["sr-text"] + kn["u0"]),
                   "E": lock * fsh}
            for k, v in row.items():
                tot[k] += v
        print("| %s | %.0f | %.0f | %.0f | %.0f | %.0f |" % (p if p != "(all processes)" else "top 10 sum",
                                                          row["A"], row["U"], row["P5"], row["D"], row["E"]))
    print("| whole boot window | %.0f | %.0f | %.0f | %.0f | %.0f |" % (a_save, vmb * kn["zf-w"] / allrec * c64 * zfw_cost,
                                                                     slide, cs, lock))


def main():
    rs = [analyse(d) for d in sys.argv[1:]]
    report(rs)


if __name__ == "__main__":
    main()
