#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""scaling.py LOG LOG [LOG ...]: more CPUs shown to macOS must never make manythreads slower.

Each LOG is the console log of one boot that ran manythreads with the same cases, kernel and host CPUs, and another
number of CPUs shown (XNU_UM_ALLOW_CPUS). Two logs with the same number, or a case that ran twice, give the noise.
Compared with the lowest number, for each case: operations and frames must not fall, and the median frame must not get
longer. The longest wake-up delay of the interactive thread is shown, and so is the real CPU time when LOG.cpu is
there (cpuuse.py). Exit code 1: slower than the noise allows, wrong data, or a case that is missing in one log."""
import re
import sys

LEAST = 0.10        # never call less than this a change


def read(path):
    out, cpus, real = {}, None, {}
    try:
        for s in open(path + ".cpu"):
            name, how, _, used = s.split()
            real.setdefault("%s %s" % (name, how), []).append(float(used))
    except OSError:
        pass
    for s in open(path, errors="replace"):
        m = re.search(r"@@MT r (\w+) procs (\d+) threads (\d+) cpus (\d+) .* bad (\d+) ops (.*) cpu_ms", s)
        if m:
            key = "%s %s-%s" % m.group(1, 2, 3)
            cpus = int(m.group(4))
            out.setdefault(key, []).append({"bad": int(m.group(5)), "real": min(real.get(key, [-1])),
                        "ops": sum(int(v) for v in re.findall(r"=(\d+)", m.group(6)))})
            continue
        m = re.search(r"@@MT i (\w+) (\d+-\d+) (\w+) n (\d+) us p50 (\d+) p90 \d+ p99 \d+ max (\d+)", s)
        if m and "%s %s" % m.group(1, 2) in out:
            out["%s %s" % m.group(1, 2)][-1][m.group(3)] = tuple(int(v) for v in m.group(4, 5, 6))
    return cpus, out


def rate(r):
    return r["frame"][0] if "frame" in r else r["ops"]


def low_real(runs):
    v = min(r["real"] for r in runs)
    return "%.1f" % v if v >= 0 else "?"


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    runs = [read(p) for p in sys.argv[1:]]
    if any(c is None for c, _ in runs):
        sys.exit("no results in one of the logs")
    bad = 0
    keys = sorted(set().union(*(r for _, r in runs)))
    for k in keys:
        if any(k not in r for _, r in runs):
            print("%s: missing in one log: FAIL" % k)
            bad = 1
            continue
        by = {}
        for c, r in runs:
            by.setdefault(c, []).extend(r[k])
        noise = LEAST
        for v in by.values():
            if min(map(rate, v)) > 0:
                noise = max(noise, max(map(rate, v)) / min(map(rate, v)) - 1)
            f = [r["frame"][1] for r in v if "frame" in r]
            if f:
                noise = max(noise, max(f) / max(min(f), 1) - 1)
        low = min(by)
        base = max(map(rate, by[low]))
        frame = min((r["frame"][1] for r in by[low] if "frame" in r), default=None)
        for c in sorted(by):
            n = max(map(rate, by[c]))
            f = min((r["frame"][1] for r in by[c] if "frame" in r), default=None)
            slow = n < base * (1 - noise) or (frame is not None and (f is None or f > frame * (1 + noise)))
            wrong = any(r["bad"] for r in by[c])
            bad |= slow or wrong
            print("%-14s %3d CPUs: %8d %s%s, wake max %d us, real CPU %s s, noise %d %%: %s" % (
                k, c, n, "frames" if frame is not None else "ops", ", median %d us" % f if f is not None else "",
                max(r["wake"][2] for r in by[c] if "wake" in r) if any("wake" in r for r in by[c]) else -1,
                low_real(by[c]), noise * 100,
                "WRONG DATA" if wrong else "SLOWER" if slow else "ok"))
    sys.exit(bad)


if __name__ == "__main__":
    main()
