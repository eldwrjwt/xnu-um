#!/usr/bin/env python3
"""vcpucheck.py RUN_DIR: stuck-vs-idle vCPU check for a bench boot (perf, coordinator 2026-12-26 14:3x). Read-only.

Replaces host/tests/vcpuexit.py's irq-batch ratio as the validity rule for perf's boots (scrw boot 3 on): the ratio
voids a boot whose third vCPU simply sleeps more (a faster arm, or a 1-2 thread workload), so it is printed as a hint
only. Ring mode (user code on the vCPUs): a boot is valid ("vcpucheck OK") when all of these hold:
  1. kicks: on every vCPU, kick signals taken = sent (exit summary "xnu-um: vCPU K: ... kick signals S sent ... P-PVL:
     T signals taken"): no wake-up was lost.
  2. coverage: every scorecard window ("@@PERF sc ITEM ... secs=S ... cpu_user=U cpu_sys=Y cpu_idle=I ncpu=N") has
     (U+Y+I)/(S*N) >= 0.9. The guest counts each CPU's time from that CPU's own clock interrupt, so a vCPU that stops
     taking interrupts drops out (about (N-1)/N = 0.67 with 3 vCPUs).
  3. busy: every scorecard window with at least N runnable threads (load >= N; score.sh's load is 2 x CPUs spinning
     threads) has (U+Y)/S >= N - 0.5: no runnable thread waited while a vCPU slept.
In-process mode (console "in-process mode is on" or "shape B B2 user halves on": user threads run on host threads, the
vCPUs carry kernel work only, and the guest's per-CPU times do not describe the vCPUs, inproc STATUS 12:40): rule 1
stays (the vCPUs still take kicks); rule 2 is not applicable ("coverage n/a"); rule 3 uses the host instead: the
container's cgroup CPU (mem.jsonl cpu_usec, MEMMON samples) over each load >= N window must be >= A - 0.5 CPUs, A = the
host allowance ("shape B: ... host allowance A CPUs"; else N). A window with fewer than 2 samples 4 s apart inside it is
"busy unknown". Windows are placed on the host clock with stamped.log offsets and the "@@PERF memmark" labels that
mem.jsonl also records. The host busy figure is printed for ring boots too (information, not a rule there).
Verdicts: "OK"; "FAIL <reasons>"; "UNKNOWN ..." when nothing failed but a rule could not be evaluated (no guest CPU-time
lines, or in-process windows without host samples): not a pass. "FAIL no vCPU exit summary" when the counters are
missing. Output: one verdict line "vcpucheck VERDICT ...; mode M; hint: vcpuexit <its line>", then per-vCPU and
per-window detail. Exit status 0 OK, 1 FAIL, 2 UNKNOWN."""
import json
import os
import re
import sys

SC = re.compile(r"@@PERF sc (\S+) .*?secs=([\d.]+) .*?load=(\d+).*?cpu_user=([\d.]+) cpu_sys=([\d.]+) cpu_idle=([\d.]+) "
                r"ncpu=(\d+)")
VX = re.compile(r"xnu-um: vCPU (\d+): (\d+) irq batches.*?kick signals (\d+) sent.*?P-PVL: (\d+) signals taken")
STAMP = re.compile(r"^\+\s*(-?[\d.]+) (.*)$")
MARK = re.compile(r"@@PERF memmark (\S+)")
ALLOW = re.compile(r"shape B: \d+ slots, \d+ vCPUs, host allowance (\d+) CPUs")
INPROC = ("in-process mode is on", "shape B B2 user halves on")
COV_MIN = 0.9
BUSY_SLACK = 0.5


def host_series(d):
    """mem.jsonl samples (t, cpu_usec) and label -> t."""
    pts, lab = [], {}
    try:
        f = open(os.path.join(d, "mem.jsonl"), errors="replace")
    except OSError:
        return pts, lab
    for ln in f:
        try:
            j = json.loads(ln)
        except ValueError:
            continue
        c = j.get("cg", {}).get("cpu_usec")
        if c is not None and "t" in j:
            pts.append((float(j["t"]), float(c)))
        if j.get("label") not in (None, "p") and "t" in j:
            lab.setdefault(j["label"], float(j["t"]))
    pts.sort()
    return pts, lab


def stamp_windows(d):
    """stamped.log: offset of each scorecard line (window end) and of each memmark."""
    ends, marks = [], {}
    try:
        f = open(os.path.join(d, "stamped.log"), errors="replace")
    except OSError:
        return ends, marks
    for ln in f:
        m = STAMP.match(ln)
        if not m:
            continue
        off, rest = float(m.group(1)), m.group(2)
        k = MARK.search(rest)
        if k:
            marks.setdefault(k.group(1), off)
            continue
        s = SC.search(rest)
        if s:
            ends.append((off, s.group(1), int(s.group(3))))
    return ends, marks


def host_busy(pts, t0, t1):
    inside = [p for p in pts if t0 <= p[0] <= t1]
    if len(inside) < 2 or inside[-1][0] - inside[0][0] < 4.0:
        return None
    return (inside[-1][1] - inside[0][1]) / 1e6 / (inside[-1][0] - inside[0][0])


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: vcpucheck.py RUN_DIR")
    d = sys.argv[1]
    try:
        hint = open(os.path.join(d, "vcpuexit.out")).read().split(": ", 1)[1].strip().splitlines()[0]
    except (OSError, IndexError):
        hint = "-"
    try:
        lines = open(os.path.join(d, "console.log"), errors="replace").read().splitlines()
    except OSError:
        print("vcpucheck FAIL no console.log; hint: vcpuexit %s" % hint)
        return 1
    inproc = any(any(k in ln for k in INPROC) for ln in lines)
    allow = None
    for ln in lines:
        m = ALLOW.search(ln)
        if m:
            allow = int(m.group(1))
    mode = "in-process (host allowance %s)" % (allow if allow is not None else "?") if inproc else "ring"
    detail, bad, unk = [], [], []
    vcpus = 0
    kdiff = []
    for ln in lines:
        m = VX.search(ln)
        if m:
            k, irq, sent, taken = m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4))
            vcpus += 1
            detail.append("  vCPU %s: irq batches %d kicks sent %d taken %d%s" % (
                k, irq, sent, taken, "" if sent == taken else "  <- sent - taken = %d" % (sent - taken)))
            if sent != taken:
                kdiff.append((k, sent - taken, taken, sent))
    if vcpus == 0:
        print("vcpucheck FAIL no vCPU exit summary; mode %s; hint: vcpuexit %s" % (mode, hint))
        return 1
    # host clock for the scorecard windows: epoch = mem.jsonl label time - stamped.log memmark offset
    pts, lab = host_series(d)
    ends, smarks = stamp_windows(d)
    base = None
    for k in ("idle", "end", "dock", "settle"):
        if k in lab and k in smarks:
            base = lab[k] - smarks[k]
            break
    hb = {}
    if base is not None:
        for off, it, load in ends:
            hb.setdefault((it, load), off + base)
    nsc = 0
    last_cov = None
    for ln in lines:
        m = SC.search(ln)
        if not m:
            continue
        nsc += 1
        it, s, load = m.group(1), float(m.group(2)), int(m.group(3))
        u, y, i, n = float(m.group(4)), float(m.group(5)), float(m.group(6)), int(m.group(7))
        cov = (u + y + i) / (s * n) if s > 0 and n > 0 else 0.0
        busy = (u + y) / s if s > 0 else 0.0
        last_cov = cov
        need = load >= n
        t1 = hb.get((it, load))
        hbusy = host_busy(pts, t1 - s, t1) if t1 is not None else None
        note = []
        if not inproc:
            if cov < COV_MIN:
                note.append("coverage < %.1f" % COV_MIN)
                bad.append("sc %s load %d coverage %.3f" % (it, load, cov))
            if need and busy < n - BUSY_SLACK:
                note.append("busy < %.1f" % (n - BUSY_SLACK))
                bad.append("sc %s load %d busy_cpus %.2f" % (it, load, busy))
        elif need:
            a = allow if allow is not None else n
            if hbusy is None:
                note.append("host busy unknown")
                unk.append("sc %s load %d host busy unknown" % (it, load))
            elif hbusy < a - BUSY_SLACK:
                note.append("host busy < %.1f" % (a - BUSY_SLACK))
                bad.append("sc %s load %d host busy %.2f" % (it, load, hbusy))
        detail.append("  sc %-10s load %d secs %5.2f %s busy_cpus %.2f host_busy %s%s%s" % (
            it, load, s, "coverage n/a" if inproc else "coverage %.3f" % cov, busy,
            "%.2f" % hbusy if hbusy is not None else "-", " (>= N runnable)" if need else "",
            ("  <- " + ", ".join(note)) if note else ""))
    # kicks (coordinator 15:5x): exactly one vCPU off by exactly 1 is "1 kick in flight at halt" only when that vCPU is
    # shown active in the last window before the halt: here, the last scorecard window's coverage >= 0.9 (every vCPU
    # took its clock ticks; ring mode only). In-process boots and boots without scorecard lines have no per-vCPU
    # evidence near the halt, so it stays FAIL. 2 or more, or more than one vCPU, or taken > sent: FAIL.
    inflight = ""
    if kdiff:
        k, dd, taken, sent = kdiff[0]
        last_ok = (not inproc) and last_cov is not None and last_cov >= COV_MIN
        if len(kdiff) == 1 and dd == 1 and last_ok:
            inflight = " (1 kick in flight at halt: vCPU %s sent %d taken %d, last window coverage %.3f)" % (
                k, sent, taken, last_cov)
        else:
            for k, dd, taken, sent in kdiff:
                why = ""
                if len(kdiff) == 1 and dd == 1:
                    why = " (off by 1, but vCPU %s not shown active before the halt%s)" % (
                        k, ": no per-vCPU evidence in-process" if inproc else
                        (": last window coverage %.3f" % last_cov if last_cov is not None else ": no scorecard window"))
                bad.insert(0, "vCPU %s kicks taken %d != sent %d%s" % (k, taken, sent, why))
    if bad:
        verdict, rc = "FAIL " + "; ".join(bad), 1
    elif nsc == 0:
        verdict, rc = "UNKNOWN coverage unknown (no guest CPU-time lines); kicks taken = sent on %d vCPUs" % vcpus, 2
    elif unk:
        verdict, rc = "UNKNOWN " + "; ".join(unk), 2
    elif inproc:
        verdict, rc = "OK kicks taken = sent on %d vCPUs, %d scorecard windows, host busy ok (coverage n/a)" % (
            vcpus, nsc), 0
    else:
        verdict, rc = "OK kicks taken = sent on %d vCPUs, %d scorecard windows coverage >= %.1f, busy ok" % (
            vcpus, nsc, COV_MIN), 0
    if rc == 0 and inflight:
        verdict = verdict.replace("OK kicks taken = sent on", "OK%s; kicks checked on" % inflight, 1)
    print("vcpucheck %s; mode %s; hint: vcpuexit %s" % (verdict, mode, hint))
    print("\n".join(detail))
    return rc


if __name__ == "__main__":
    sys.exit(main())
