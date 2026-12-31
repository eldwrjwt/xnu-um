#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""perfsym.py RUN_DIR OP [TOP]: flat + caller profile of perf-OP.data (perfrec.py) with XNU symbols.

perf cannot read the Mach-O kernel image, so it reports XNU frames as raw addresses in the imgcache snapshot (or
[unknown] for kext run copies in guest RAM). This runs `perf script` in xnu-um-skas-perf and maps every address in
[image base, image end) through `llvm-nm-19 -n` of the exact kernel snapshot the VM mapped (cached per sha in
scratch/perf/syms/). Host (ELF) frames keep perf's own symbols. Prints, per thread name, the top self symbols and
the top inclusive symbols (any frame of the callchain), as shares of that thread's samples.
PERFSYM_CALLERS=sym1,sym2 also prints, for each named symbol, its top caller chains (the next 3 frames up).
PERFSYM_JSON_TOP=N keeps N symbols per thread in perfsym-OP.json (default 60, 0 = all). The helper containers run on
PERFSYM_CPUS [6,7,14,15] (bootslot's general cpus), off the timing lanes.
PERFSYM_TIME=T0,T1 (CLOCK_MONOTONIC s, as in marks.tsv) cuts perf-all.data to that window instead.
Continuous recordings (perfrec PERFREC_CONT=1): without perf-OP.data, the samples come from perf-all.data cut to
cpu-OP.json's [t0_mono, t1_mono] (perf script --time). Either way perfsym-OP.json records the window, the sample
count and the first / last sample time in perfsym-OP.win.json; perfsym exits 3 on an empty window.
Container names carry "-rec-" so that bench.sh does not take them for perf guests.
PERFSYM_GROUPS=FILE (lines "GROUP<TAB>REGEX", in priority order; # comments): each sample goes to the first group whose
REGEX matches any frame of its callchain (re.search on the symbol names as printed), else "other"; prints per thread
the group shares and writes perfsym-OP.groups.json. Exclusive split: every sample is counted once.
PERFSYM_STACKS=FILE also writes one line per sample, "comm<TAB>tid<TAB>time<TAB>frame;frame;..." (leaf first,
symbolized as above), for time-ordered questions (scratch/perf/rl/wsrun.py: the longest single um_ws page).
"""
import bisect, collections, hashlib, json, os, re, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
K = os.path.dirname(R)


def kernel_syms(rec):
    kp = ((rec.get("images") or {}).get("kernel") or {}).get("path")
    sha = ((rec.get("images") or {}).get("kernel") or {}).get("sha256", "x")
    os.makedirs(os.path.join(K, "scratch/perf/syms"), exist_ok=True)
    cache = os.path.join(K, "scratch/perf/syms", sha[:16] + ".nm")
    if os.path.exists(cache) and os.path.getsize(cache) > 0:
        with open(cache) as f:
            lines = f.read().splitlines()
    else:
        # The nm container sees only the folder holding the kernel image, read-only, with no network, a read-only
        # root, no capabilities (coordinator 12-27: never all of $WORK, whose root holds the OSK key file).
        # record.json gives the image as a container path under /k (= K) or as a host path.
        hp = os.path.join(K, kp[3:]) if kp and kp.startswith("/k/") else (kp or "")
        hp = os.path.realpath(hp)
        idir, iname = os.path.dirname(hp), os.path.basename(hp)
        kreal = os.path.realpath(K)
        if not os.path.isfile(hp) or idir in ("/", kreal) or kreal.startswith(idir + "/"):
            sys.stderr.write("perfsym: kernel image %r is missing or its folder is too wide to mount; no symbols\n" % kp)
            return [], []
        r = subprocess.run([os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "tools", "drun.sh"), "--memory=1024m", "--cpuset-cpus=" + os.environ.get("PERFSYM_CPUS", "6,7,14,15"), "--name", "xnu-um-perf-rec-nm-%d" % os.getpid(),
                            "--network", "none", "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
                            "-u", "%d:%d" % (os.getuid(), os.getgid()), "-v", idir + ":/img:ro", "xnu-um-dev:latest",
                            "llvm-nm-19", "-n", "--defined-only", "/img/" + iname], capture_output=True, text=True)
        out = r.stdout
        lines = out.splitlines()
        if r.returncode == 0 and out.strip():   # cache only a good result; a failed nm is retried next time
            with open(cache + ".tmp", "w") as f:
                f.write(out)
            os.replace(cache + ".tmp", cache)
        else:
            sys.stderr.write("perfsym: llvm-nm failed (rc %d, %d bytes) for %s; not cached\n" % (r.returncode, len(out), kp))
    addrs, names = [], []
    if True:
        for line in lines:
            p = line.split()
            if len(p) >= 3 and p[1] in "tTsS":
                addrs.append(int(p[0], 16))
                names.append(p[2])
    return addrs, names


def main():
    d, op = os.path.abspath(sys.argv[1]), sys.argv[2]
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 25
    with open(os.path.join(d, "record.json")) as f:
        rec = json.load(f)
    addrs, names = kernel_syms(rec)
    lo, hi = (addrs[0], addrs[-1] + 0x100000) if addrs else (0, 0)
    data = "/k" + os.path.join(d, "perf-%s.data" % op)[len(K):]
    tsel, win = [], {}
    cj = os.path.join(d, "cpu-%s.json" % op)
    if os.path.exists(cj):
        c = json.load(open(cj))
        win = {"t0": c.get("t0_mono"), "t1": c.get("t1_mono")}
    if os.environ.get("PERFSYM_TIME"):
        a0, a1 = os.environ["PERFSYM_TIME"].split(",")
        win = {"t0": float(a0), "t1": float(a1), "given": 1}
    if not os.path.exists(os.path.join(d, "perf-%s.data" % op)) and os.path.exists(os.path.join(d, "perf-all.data")):
        if not win.get("t0"):
            print("perfsym: %s: perf-all.data but no t0_mono in cpu-%s.json" % (op, op))
            sys.exit(3)
        data = "/k" + os.path.join(d, "perf-all.data")[len(K):]
        tsel = ["--time", "%.6f,%.6f" % (win["t0"], win["t1"])]
        win["source"] = "perf-all.data cut"
    txt = subprocess.run([os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "tools", "drun.sh"), "--memory=1024m", "--cpuset-cpus=" + os.environ.get("PERFSYM_CPUS", "6,7,14,15"), "--name", "xnu-um-perf-rec-scr-%d" % os.getpid(),
                          "-u", "%d:%d" % (os.getuid(), os.getgid()), "--network", "none", "-v", K + "/scratch:/k/scratch:ro", "-v", K + "/xnu-um:/k/xnu-um:ro", "xnu-um-skas-perf:latest",
                          "perf", "script", "-i", data, "--ns", "-F", "comm,tid,time,ip,sym,dso"] + tsel,
                         capture_output=True, text=True).stdout

    def sym(ip, s, dso):
        if lo <= ip < hi:
            i = bisect.bisect_right(addrs, ip) - 1
            return "xnu:" + (names[i] if i >= 0 else "?")
        if s and s != "[unknown]":
            return s
        if 0xff00000000 <= ip < 0x10000000000:
            return "[kext region]"
        return "[%s]" % os.path.basename(dso.strip("()")) if dso else "[?]"

    self_c = collections.defaultdict(collections.Counter)
    incl_c = collections.defaultdict(collections.Counter)
    tot = collections.Counter()
    comm = None
    stack = []
    want = [w for w in os.environ.get("PERFSYM_CALLERS", "").split(",") if w]
    callers = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
    groups = []
    if os.environ.get("PERFSYM_GROUPS"):
        for gl in open(os.environ["PERFSYM_GROUPS"]):
            if gl.strip() and not gl.startswith("#") and "\t" in gl:
                g, rx = gl.rstrip("\n").split("\t", 1)
                groups.append((g, re.compile(rx)))
    grp_c = collections.defaultdict(collections.Counter)
    stk_f = open(os.environ["PERFSYM_STACKS"], "w") if os.environ.get("PERFSYM_STACKS") else None
    cur = ["", 0.0]

    def flush():
        if comm is not None and stack:
            tot[comm] += 1
            self_c[comm][stack[0]] += 1
            if stk_f:
                stk_f.write("%s\t%s\t%.9f\t%s\n" % (comm, cur[0], cur[1], ";".join(stack)))
            for s in set(stack):
                incl_c[comm][s] += 1
            if groups:
                for g, rx in groups:
                    if any(rx.search(s) for s in stack):
                        grp_c[comm][g] += 1
                        break
                else:
                    grp_c[comm]["other"] += 1
            for w in want:
                for i, s in enumerate(stack):
                    if s == w or s == "xnu:" + w:
                        callers[comm][w][" <- ".join(stack[i + 1:i + 4])] += 1
                        break

    for line in txt.splitlines():
        if not line.strip():
            flush()
            comm, stack = None, []
            continue
        if not line.startswith((" ", "\t")):
            flush()
            comm = line.split()[0]
            mt = re.search(r"\s(\d+\.\d+):", line)
            cur[0] = line.split()[1] if len(line.split()) > 1 else ""
            if mt:
                ts = float(mt.group(1))
                cur[1] = ts
                win["first"] = min(win.get("first", ts), ts)
                win["last"] = max(win.get("last", ts), ts)
            stack = []
            continue
        m = re.match(r"\s+([0-9a-f]+)\s+(.*?)\s*(\(.*\))?$", line)
        if m:
            stack.append(sym(int(m.group(1), 16), m.group(2), m.group(3) or ""))
    flush()
    if stk_f:
        stk_f.close()
    win["samples"] = sum(tot.values())
    print("== %s window: %s" % (op, " ".join("%s=%s" % kv for kv in sorted(win.items()))))
    with open(os.path.join(d, "perfsym-%s.win.json" % op), "w") as f:
        json.dump(win, f)
    res = {}
    for c in sorted(tot, key=lambda c: -tot[c]):
        print("== %s %s: %d samples" % (op, c, tot[c]))
        print("   self:")
        for s, n in self_c[c].most_common(top):
            print("     %5.1f%% %s" % (100.0 * n / tot[c], s))
        print("   inclusive:")
        for s, n in incl_c[c].most_common(top):
            print("     %5.1f%% %s" % (100.0 * n / tot[c], s))
        if groups:
            print("   groups (exclusive, first match in PERFSYM_GROUPS order):")
            for g, n in grp_c[c].most_common():
                print("     %5.1f%% %6d %s" % (100.0 * n / tot[c], n, g))
        for w in want:
            n_w = sum(callers[c][w].values())
            print("   callers of %s (%.1f%% of samples):" % (w, 100.0 * n_w / tot[c]))
            for ch, n in callers[c][w].most_common(8):
                print("     %5.1f%% %s" % (100.0 * n / tot[c], ch))
        jt = int(os.environ.get("PERFSYM_JSON_TOP", "60")) or None   # 0 = every symbol
        res[c] = {"samples": tot[c], "self": self_c[c].most_common(jt), "incl": incl_c[c].most_common(jt)}
    with open(os.path.join(d, "perfsym-%s.json" % op), "w") as f:
        json.dump(res, f, indent=1)
    if groups:
        with open(os.path.join(d, "perfsym-%s.groups.json" % op), "w") as f:
            json.dump({"groups": [g for g, _ in groups], "threads": {c: dict(grp_c[c]) for c in tot}, "samples": dict(tot)}, f, indent=1)
    if not win["samples"]:
        print("perfsym: %s: EMPTY WINDOW (no samples)" % op)
        sys.exit(3)


if __name__ == "__main__":
    main()
