#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""skasprof.py RUN_DIR: per-guest-operation host cost of each `perfbench loop OP SECS` window of a PROFILE=prof boot
that ran with XNU_UM_SKAS_STATS=<s> (periodic dumps; HOSTBIN=scratch/perf/hostwrap/xnu-um-stats).

Reads RUN_DIR/stamped.log (monitor.py). Each "skas stats" / "skas profile" dump is a cumulative counter set; for every
loop window it subtracts the last dump before the window from the last dump inside it and divides by the number of
guest ops done in that interval (the loop's rate x interval). Prints a table and writes RUN_DIR/skasprof.json.
CPU split (user vs Linux system time, per thread kind) comes from RUN_DIR/cpu-OP.json (perfrec.py).
"""
import json, os, re, sys

RE_STAMP = re.compile(r"^\+\s*(-?[\d.]+) (.*)$")
RE_ROW = re.compile(r"^\s+(\S.*?)\s{2,}(\d+)\s+([\d.]+)\s+([\d.]+)")
RE_VCPU = re.compile(r"vCPU time over ([\d.]+) s wall: uthread_run ([\d.]+) s, cpu_idle ([\d.]+) s, hfs ([\d.]+) s")
RE_LOOPST = re.compile(r"@@PERF loopstart (\S+) (\d+)")
RE_LOOPB = re.compile(r"@@PERF b loop_(\S+) (\S+) us n=(\d+) .*elapsed_([\d.]+)s")


def main():
    d = sys.argv[1]
    dumps, cur, loops, res = [], None, [], {}
    with open(os.path.join(d, "stamped.log"), errors="replace") as f:
        for line in f:
            m = RE_STAMP.match(line.rstrip("\n"))
            if not m:
                continue
            t, l = float(m.group(1)), m.group(2)
            # one dump = "skas profile" rows (kern after X, hfs_*, cpu_idle), the "vCPU time" line, "skas stats" rows:
            # a dump starts at its "skas profile" header (or at the vCPU line when the host prints no profile block)
            if "skas profile (count" in l:
                cur = {"t": t, "rows": {}, "open": True}
                dumps.append(cur)
                continue
            v = RE_VCPU.search(l)
            if v:
                if cur is None or not cur.get("open"):
                    cur = {"t": t, "rows": {}}
                    dumps.append(cur)
                cur.update({"t": t, "wall": float(v.group(1)), "uthread_run_s": float(v.group(2)),
                            "cpu_idle_s": float(v.group(3)), "hfs_s": float(v.group(4)), "open": False})
                continue
            r = RE_ROW.match(l)
            if r and cur is not None:
                name = r.group(1).strip()
                if name in cur["rows"]:
                    name = "prof:" + name
                cur["rows"][name] = (int(r.group(2)), float(r.group(3)))
            s = RE_LOOPST.search(l)
            if s:
                loops.append({"op": s.group(1), "secs": int(s.group(2)), "t": t})
            b = RE_LOOPB.search(l)
            if b:
                res[b.group(1)] = {"us_per_op": float(b.group(2)), "n": int(b.group(3)), "elapsed": float(b.group(4))}
    dumps = [x for x in dumps if "wall" in x]
    out = {}
    for lp in loops:
        op, t0, t1 = lp["op"], lp["t"], lp["t"] + lp["secs"]
        before = [x for x in dumps if x["t"] <= t0 + 0.5]
        inside = [x for x in dumps if t0 + 0.5 < x["t"] <= t1 + 0.5]
        if not before or not inside or op not in res:
            continue
        a, b = before[-1], inside[-1]
        dt = b["t"] - a["t"]
        rate = res[op]["n"] / res[op]["elapsed"]
        nops = rate * dt
        if nops <= 0:
            continue
        rows = {}
        for k, (c1, ms1) in b["rows"].items():
            c0, ms0 = a["rows"].get(k, (0, 0.0))
            if c1 - c0 > 0:
                rows[k] = {"count_per_op": round((c1 - c0) / nops, 3), "us_per_op": round((ms1 - ms0) * 1000 / nops, 2),
                           "mean_us": round((ms1 - ms0) * 1000 / (c1 - c0), 2)}
        cpu = {}
        cp = os.path.join(d, "cpu-%s.json" % op)
        if os.path.exists(cp):
            with open(cp) as f:
                cpu = json.load(f)
        out[op] = {"guest_us_per_op": res[op]["us_per_op"], "interval_s": round(dt, 2), "ops": round(nops),
                   "vcpu_s": {k: round(b[k] - a[k], 2) for k in ("uthread_run_s", "cpu_idle_s", "hfs_s")},
                   "rows": rows, "cpu": cpu}
    with open(os.path.join(d, "skasprof.json"), "w") as f:
        json.dump(out, f, indent=1)
    for op, o in out.items():
        print("== %s: %.2f us/op in the guest, %d ops over %.1f s; vCPU s: %s" % (
            op, o["guest_us_per_op"], o["ops"], o["interval_s"], o["vcpu_s"]))
        for k, r in sorted(o["rows"].items(), key=lambda kv: -kv[1]["us_per_op"]):
            if r["us_per_op"] >= 0.05 or r["count_per_op"] >= 0.05:
                print("   %-22s %8.3f /op %9.2f us/op (mean %8.2f us)" % (k, r["count_per_op"], r["us_per_op"], r["mean_us"]))
        if o["cpu"]:
            print("   host CPU (s over %.1f s wall): %s" % (o["cpu"].get("wall_s", 0), json.dumps(o["cpu"].get("cpu"))))


if __name__ == "__main__":
    main()
