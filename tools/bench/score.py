#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""score.py DIR [DIR...]: the scheme scorecard table (coordinator 2026-12-26), one column per run, side by side.
DIR is a guest run dir (bench.sh, BENCH_CMD=/Library/xnu-um/perf/score.sh) or a native one (tools/bench/
score-native.sh); both hold console.log with the "@@PERF sc ..." lines of tests/bench/guest/score.sh.
Per op: ns_per as us (the op's unit), and for the ops that record per-event latency p50 / p99 / max (us); "-ld" rows
are the same op with 2 x CPUs spinning threads. find / sh8: wall s (user+sys s). Memory (guest only, memmon
mem.jsonl): container anon+shmem at "@@PERF memmark idle" and the peak (memory.peak at the last sample).
Each column header says guest / native, the run id and the host load printed by the run. Read-only."""
import json, math, os, re, sys

LINE = re.compile(r"@@PERF sc (\S+) ns_per=([\d.]+) n=(\d+) secs=([\d.]+) unit=(\S+) load=(\d+)(.*)")
TIME = re.compile(r"@@PERF sc time (\S+) real=([\d.]+) user=([\d.]+) sys=([\d.]+) rc=(\d+)")


def kv(s):
    return {k: float(v) for k, v in re.findall(r"(\w+)=([\d.]+)", s)}


def load_run(d):
    r = {"id": os.path.basename(os.path.abspath(d)), "ops": {}, "time": {}, "kind": "guest", "load": "", "mem": {}}
    with open(os.path.join(d, "console.log"), errors="replace") as f:
        for l in f:
            if "@@PERF native lane" in l:
                r["kind"] = "native"
                m = re.search(r"load (\S+)", l)
                r["load"] = m.group(1) if m else ""
            m = LINE.search(l)
            if m:
                op, load = m.group(1), int(m.group(6))
                r["ops"][op + ("-ld" if load else "")] = dict(ns=float(m.group(2)), unit=m.group(5), load=load, **kv(m.group(7)))
                continue
            m = TIME.search(l)
            if m:
                r["time"][m.group(1)] = (float(m.group(2)), float(m.group(3)) + float(m.group(4)), int(m.group(5)))
            m = re.search(r"@@PERF sc find entries=(\d+)", l)
            if m:
                r["find_n"] = int(m.group(1))
    rj = os.path.join(d, "record.json")
    if os.path.exists(rj) and not r["load"]:
        try:
            r["load"] = str(json.load(open(rj)).get("host", {}).get("loadavg", ""))[:5]
        except (ValueError, AttributeError):
            pass
    mj = os.path.join(d, "mem.jsonl")
    if os.path.exists(mj):
        last = None
        for l in open(mj):
            try:
                j = json.loads(l)
            except ValueError:
                continue
            cg = j.get("cg") or {}
            if j.get("label") == "idle":
                r["mem"]["idle"] = (cg.get("anon", 0) + cg.get("shmem", 0)) / 2**20
            last = cg
        if last:
            r["mem"]["peak"] = last.get("peak", 0) / 2**20
    return r


def main():
    runs = [load_run(d) for d in sys.argv[1:]]
    if not runs:
        raise SystemExit(__doc__)
    order = []
    for r in runs:
        for k in r["ops"]:
            if k not in order:
                order.append(k)
    w = 30
    print("%-14s %-6s" % ("op", "unit") + "".join("%-*s" % (w, "%s %s" % (r["kind"], r["id"][-24:])) for r in runs))
    print("%-21s" % "host load" + "".join("%-*s" % (w, r["load"]) for r in runs))
    for k in order:
        unit = next(r["ops"][k]["unit"] for r in runs if k in r["ops"])
        cells = []
        for r in runs:
            o = r["ops"].get(k)
            if not o:
                cells.append("-")
                continue
            c = "%.2f" % (o["ns"] / 1e3)
            if "p50" in o:
                c += " [%.1f/%.1f/%.0f]" % (o["p50"], o["p99"], o["max"])
            cells.append(c)
        print("%-14s %-6s" % (k, unit) + "".join("%-*s" % (w, c) for c in cells))
    tags = ["find", "sh8"]
    for r in runs:
        for t in r["time"]:
            if t not in tags:
                tags.append(t)
    for t in tags:
        cells = []
        for r in runs:
            v = r["time"].get(t)
            cells.append("%.2f s (cpu %.2f)%s%s" % (v[0], v[1], "" if v[2] == 0 else " rc=%d" % v[2],
                                                    " n=%d" % r["find_n"] if t == "find" and "find_n" in r else "") if v else "-")
        print("%-21s" % t + "".join("%-*s" % (w, c) for c in cells))
    nat = next((r for r in runs if r["kind"] == "native"), None)
    if nat:
        # guest / native per row against the first native column; geometric means over the rows both have
        print("ratio to native %s (wall; time rows also cpu)" % nat["id"][-24:])
        for r in runs:
            if r is nat:
                continue
            rat = []
            for k in order:
                a, b = r["ops"].get(k), nat["ops"].get(k)
                if a and b and b["ns"] > 0:
                    rat.append((k, a["ns"] / b["ns"], None))
            for t in tags:
                a, b = r["time"].get(t), nat["time"].get(t)
                if a and b and b[0] > 0:
                    rat.append((t, a[0] / b[0], a[1] / b[1] if b[1] > 0 else None))
            if not rat:
                continue

            def gm(v):
                v = [x for x in v if x and x > 0]
                return math.exp(sum(math.log(x) for x in v) / len(v)) if v else float("nan")
            print("  %s %s: " % (r["kind"], r["id"][-24:]) + ", ".join(
                "%s %.2f%s" % (k, w, "" if c is None else " (cpu %.2f)" % c) for k, w, c in rat))
            allr = [w for _, w, _ in rat]
            nold = [w for k, w, _ in rat if not k.endswith("-ld")]
            scen = [w for k, w, _ in rat if k.startswith("scen-")]
            scenc = [c for k, _, c in rat if k.startswith("scen-") and c]
            print("    geomean wall: all %d rows %.2f, without -ld rows (%d) %.2f%s" % (
                len(allr), gm(allr), len(nold), gm(nold),
                ", scenario rows (%d) %.2f, their cpu %.2f" % (len(scen), gm(scen), gm(scenc)) if scen else ""))
    for m in ("idle", "peak"):
        print("%-21s" % ("memory " + m + " MiB") + "".join("%-*s" % (w, "%.0f" % r["mem"][m] if m in r["mem"] else "-") for r in runs))
    print("us per op (unit); [p50/p99/max us] where the op records per-event latency; -ld = with 2 x CPUs spinners")
    if any(r["kind"] == "native" for r in runs):
        print("""what "native" is per row: Linux programs on the host (tools/bench/score-native.sh), NOT macOS ones.
  micro rows (getppid .. timer-ld): the same scorebench.c ops built for Linux, the same syscalls / faults / wakes:
      a like-for-like measure of our overhead.
  spawn: a Linux posix_spawn of a Linux binary (ld.so plus a few libraries) against a macOS spawn (dyld plus about
      600 shared-cache libraries, code signing and the macOS launch path): different loaders, so not a pure measure.
  sh8:   the host image's /bin/sh (Linux) against macOS /bin/sh: different shells and libraries, so not a pure measure.
  find:  Linux find over the same exported /System tree against macOS find through UMHostFS: the same file tree,
      different find and libc.
  msgrpc: Mach IPC only, so there is no native row.""")


if __name__ == "__main__":
    main()
