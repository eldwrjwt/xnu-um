#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""kdtl.py: critical path of one app launch from a kdrec kdebug trace (tests/bench/kdrec.c, tests/bench/guest/lt.sh).

  python3 -I tools/bench/kdtl.py PREFIX [--json OUT] [--top N]

PREFIX is the kdrec output prefix (PREFIX.raw / .thr / .cthr / .hdr). The launch is appwin's window: marker 1 (t0,
just before fork + exec of open(1)) to marker 4 (the first on-screen layer-0 window of the app seen by appwin's 20 ms
poll). Steps:
  1. Per-thread state from the scheduler events: running (holds a vCPU: on xnu-um user code runs with the vCPU held),
     runnable (in XNU's run queue: waiting for a vCPU), blocked (with the waker from MACH_MAKE_RUNNABLE, or
     "interrupt" when the wakeup ran in interrupt context: timers and host-op completions).
  2. Backward walk from (app main thread, window time): a running stretch is on the path; a runnable stretch is vCPU
     queueing on the path; a blocked stretch jumps to the waker at the wake time (that thread's work is what the
     blocked thread waited for); an interrupt wake keeps the blocked time as "wait:intr" (timer / device / host op);
     a thread's start jumps to its creator. The walk ends at t0.
  3. Running stretches are split by what the thread was doing: BSD syscall / Mach trap by name, VM fault, interrupt,
     else "user" (user code, plus the crossing into and out of the kernel).
Output: phase marks, the critical path by process and category, the blocking edges (who waited on whom), the
window-wide totals (CPU, run-queue wait, idle vCPU time), and the longest dyld / app START-END intervals of the app.
Times are guest mach time (ns on xnu-um), relative to t0. Read-only on its inputs.
"""
import argparse, bisect, collections, json, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "..", "xnu", "src")

M_SCHED, M_HANDOFF, M_MKRUN, M_IDLE, M_BLOCK, M_WAIT = 0x01400000, 0x01400008, 0x01400018, 0x01400024, 0x0140003c, 0x01400040
INTR = 0x01050000
VMFAULT = 0x01300008
NEWTHREAD, EXEC_DATA = 0x07000004, 0x07000008
STR_NEWTHREAD, STR_EXEC, STR_EXIT = 0x07010004, 0x07010008, 0x0701000c
KMSG_INFO = 0x01200028
MARK = lambda n: (33 << 24) | (0xfe << 16) | (n << 2)


def names():
    bsd, mach = {}, {}
    try:
        for l in open(os.path.join(SRC, "bsd", "kern", "syscalls.master")):
            m = re.match(r"^(\d+)\s+\S+\s+\S+\s+\{\s*[^({]*?\b(\w+)\s*\(", l)
            if m:
                bsd[int(m.group(1))] = m.group(2)
    except OSError:
        pass
    try:
        for l in open(os.path.join(SRC, "osfmk", "kern", "syscall_sw.c")):
            m = re.match(r"^/\*\s*(\d+)\s*\*/\s*MACH_TRAP\((\w+)", l)
            if m:
                mach.setdefault(int(m.group(1)), m.group(2))
    except OSError:
        pass
    return bsd, mach


def load(prefix, lo_ep=None, hi_ep=None):
    """lo_ep / hi_ep: keep only events between these guest epoch seconds (None: all)"""
    hdr = {}
    for l in open(prefix + ".hdr"):
        k, v = l.split(None, 1)
        hdr[k] = v.strip()
    num, den = int(hdr["numer"]), int(hdr["denom"])
    thr = {}
    for suf in (".thr", ".cthr"):
        try:
            data = open(prefix + suf, "rb").read()
        except OSError:
            continue
        for i in range(0, len(data) - 31, 32):
            tid, pid, cmd = struct.unpack_from("<Qi20s", data, i)
            if tid:
                thr.setdefault(tid, (pid, cmd.split(b"\0")[0].decode("utf-8", "replace")))
    raw = open(prefix + ".raw", "rb").read()
    ev = []
    lo = hi = None
    if lo_ep is not None:
        abs0, tv0 = int(hdr["abs0"]) * num // den, float(hdr["tv0"])
        lo, hi = abs0 + int((lo_ep - tv0) * 1e9), abs0 + int((hi_ep - tv0) * 1e9)
    for ts, a1, a2, a3, a4, a5, did, cpu, _ in struct.iter_unpack("<QQQQQQIIQ", raw[:len(raw) // 64 * 64]):
        ts = ts * num // den
        if lo is not None and not (lo <= ts <= hi):
            continue
        ev.append((ts, a1, a2, a3, a4, a5, did, cpu))
    del raw
    ev.sort(key=lambda e: e[0])
    return hdr, thr, ev


def s32(a):
    return b"".join(struct.pack("<Q", x & 0xffffffffffffffff) for x in a).split(b"\0")[0].decode("utf-8", "replace")


class Thread:
    __slots__ = ("tid", "segs", "state", "since", "pending_wait", "waker", "wake_intr", "ksp", "kin", "first", "creator",
                 "ent", "flt")

    def __init__(self, tid):
        self.tid = tid
        self.segs = []          # (start, end, state, waker, intr)
        self.state = None       # 'run' | 'runq' | 'blk' | None (unknown)
        self.since = None
        self.pending_wait = False
        self.waker = None
        self.wake_intr = False
        self.ksp = []           # open kernel intervals: (kind, start)
        self.kin = []           # closed kernel intervals: (start, end, kind)
        self.first = None
        self.creator = None
        self.ent = []           # syscall / Mach trap entries (START times)
        self.flt = []           # user page-fault traps (UTRAP type 14 times)

    def go(self, t, st, waker=None, intr=False):
        if self.state is not None and self.since is not None:
            self.segs.append((self.since, t, self.state, self.waker, self.wake_intr))
        elif self.state is None and self.since is None and self.first is None:
            self.first = t
        self.state, self.since = st, t
        if st != "runq":
            self.waker, self.wake_intr = None, False


def build(ev, bsd, mach):
    T = {}
    th = lambda tid: T.get(tid) or T.setdefault(tid, Thread(tid))
    tstart = ev[0][0] if ev else 0
    global execs
    execs = []
    tid2pid, pidname = {}, collections.defaultdict(list)   # pid -> [(t, name)]
    intr_depth = collections.Counter()
    idle_tid, idle_ns = set(), collections.Counter()
    idle_open = {}
    marks = {}
    kmsg = []
    apps = collections.defaultdict(list)   # (tid, debugid) open starts for classes 31 / 33
    app_iv = []
    newthr = {}
    for ts, a1, a2, a3, a4, a5, did, cpu in ev:
        base, fn = did & ~3, did & 3
        cls = did >> 24
        if base == M_SCHED or base == M_HANDOFF:
            # switched out: "off" until either a MAKE_RUNNABLE names the thread (then the stretch was blocked, with
            # that waker) or it is switched in again without one (then it stayed runnable: preempted or yielded)
            old, new = th(a5), th(a2)
            if old.state == "run" or old.state is None:
                old.go(ts, "off")
            was_off = new.state == "off"
            new.go(ts, "run")
            if was_off and new.segs:
                s = new.segs[-1]
                new.segs[-1] = (s[0], s[1], "runq", None, False)
            new.pending_wait = False
        elif base == M_MKRUN:
            w = th(a1)
            intr = intr_depth[cpu] > 0 or a5 in idle_tid
            if w.state == "run":
                w.pending_wait = False
            elif w.state == "off":
                w.go(ts, "runq")
                s = w.segs[-1]
                w.segs[-1] = (s[0], s[1], "blk", a5, intr)
                w.waker, w.wake_intr = a5, intr
            elif w.state is None:
                # first sight of a thread blocked since before the trace: the wake still names its waker
                w.segs.append((tstart, ts, "blk", a5, intr))
                w.first = w.first if w.first is not None else tstart
                w.state, w.since = "runq", ts
                w.waker, w.wake_intr = a5, intr
            else:
                w.go(ts, "runq")
                w.waker, w.wake_intr = a5, intr
                # the wake closes the blocked stretch: store waker on that closed segment
                if w.segs and w.segs[-1][2] in ("blk", None):
                    s = w.segs[-1]
                    w.segs[-1] = (s[0], s[1], s[2], a5, intr)
        elif base == M_WAIT:
            th(a5).pending_wait = True
        elif base == M_IDLE:
            if fn == 1:
                idle_tid.add(a5)
                idle_open[cpu] = ts
            elif fn == 2 and cpu in idle_open:
                idle_ns[cpu] += ts - idle_open.pop(cpu)
        elif base == INTR or (did & 0xffff0000) == INTR:
            if fn == 1:
                intr_depth[cpu] += 1
                th(a5).ksp.append(("intr", ts))
            elif fn == 2:
                intr_depth[cpu] = max(0, intr_depth[cpu] - 1)
                _close(th(a5), "intr", ts)
        elif (did & 0xffff0000) == 0x040c0000 or (did & 0xffff0000) == 0x010c0000:
            code = (did >> 2) & 0x3fff
            k = ("bsd:" + bsd.get(code, str(code))) if cls == 4 else ("mach:" + mach.get(code, str(code)))
            t = th(a5)
            if fn == 1:
                t.ksp.append((k, ts))
                t.ent.append(ts)
            elif fn == 2:
                _close(t, k, ts)
        elif (did & ~3) == 0x01070038:   # user trap, type 14 (page fault)
            th(a5).flt.append(ts)
        elif base == VMFAULT or (did & ~3) == 0x01300008:
            t = th(a5)
            if fn == 1:
                t.ksp.append(("fault", ts))
            elif fn == 2:
                _close(t, "fault", ts)
        elif base == NEWTHREAD:
            tid2pid[a1] = a2
            newthr[a1] = (ts, a5, a3)
            n = th(a1)
            n.creator = (a5, ts)
        elif base == EXEC_DATA:
            tid2pid[a5] = a1
        elif base == STR_EXEC:
            pid = tid2pid.get(a5)
            if pid is not None:
                pidname[pid].append((ts, s32((a1, a2, a3, a4))))
                execs.append((ts, pid, s32((a1, a2, a3, a4))))
        elif base == KMSG_INFO and fn == 2:
            kmsg.append((ts, a5, a1 & 0xffffffff, a2 & 0xffffffff, (a3 >> 32) & 0xffffffff))
        elif cls == 33 and (did & 0x00ff0000) == 0x00fe0000:
            marks.setdefault((did >> 2) & 0x3fff, (ts, a1, a2, a3, a5))
        if cls in (31, 33) and fn in (1, 2) and (did & 0x00ff0000) != 0x00fe0000:
            key = (a5, base)
            if fn == 1:
                apps[key].append(ts)
            elif apps[key]:
                app_iv.append((apps[key].pop(), ts, a5, base))
    return T, tid2pid, pidname, idle_tid, idle_ns, marks, kmsg, app_iv, newthr


def _close(t, kind, ts):
    for i in range(len(t.ksp) - 1, -1, -1):
        if t.ksp[i][0] == kind:
            t.kin.append((t.ksp[i][1], ts, kind))
            del t.ksp[i]
            return


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("prefix")
    ap.add_argument("--json")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--proc", help="with --epoch: walk back from this process's main thread")
    ap.add_argument("--epoch", help="A:B guest epoch seconds: the window (instead of appwin markers 1 -> 4)")
    a = ap.parse_args()
    bsd, mach = names()
    ewin = [float(x) for x in a.epoch.split(":")] if a.epoch else None
    hdr, thr, ev = load(a.prefix, ewin[0] - 2.0, ewin[1] + 0.5) if ewin else load(a.prefix)
    T, tid2pid, pidname, idle_tid, idle_ns, marks, kmsg, app_iv, newthr = build(ev, bsd, mach)
    for tid, (pid, cmd) in thr.items():
        tid2pid.setdefault(tid, pid)
        pidname.setdefault(pid, []).insert(0, (0, cmd))
    for pid in pidname:
        pidname[pid].sort(key=lambda x: x[0])

    def pname(pid, t=None):
        lst = pidname.get(pid)
        if not lst:
            return "pid%s" % pid
        n = lst[0][1]
        for ts, nm in lst:
            if t is None or ts <= t:
                n = nm
        return n

    def tname(tid, t=None):
        if tid in idle_tid:
            return "idle"
        pid = tid2pid.get(tid)
        return "%s[%s]" % (pname(pid, t), pid) if pid is not None else "tid%x" % tid

    if ewin:
        num, den = int(hdr["numer"]), int(hdr["denom"])
        abs0, tv0 = int(hdr["abs0"]) * num // den, float(hdr["tv0"])
        t0, tend = abs0 + int((ewin[0] - tv0) * 1e9), abs0 + int((ewin[1] - tv0) * 1e9)
        cands = sorted(set(p for p, lst in pidname.items() if any(nm == a.proc for _, nm in lst)) |
                       set(p for p, c in thr.values() if c == a.proc))
        if not cands:
            sys.exit("kdtl: no process named %s" % a.proc)
        app_pid = cands[-1]
        marks[1] = (t0, app_pid, 0, 0, 0)
        marks[4] = (tend, app_pid, 0, 0, 0)
    if 1 not in marks or 4 not in marks:
        sys.exit("kdtl: markers missing (have %s); events %d" % (sorted(marks), len(ev)))
    t0, tend = marks[1][0], marks[4][0]
    app_pid = marks[4][1]
    # app main thread: the thread that exec'd into the app pid (TRACE_DATA_EXEC), else the earliest thread of the pid
    main_tid = None
    for ts, a1, a2, a3, a4, a5, did, cpu in ev:
        if (did & ~3) == EXEC_DATA and a1 == app_pid:
            main_tid = a5
    if main_tid is None:
        cands = [(T[t].first or 0, t) for t in T if tid2pid.get(t) == app_pid]
        main_tid = min(cands)[1] if cands else None
    R = lambda t: (t - t0) / 1e6
    out = {"prefix": a.prefix, "events": len(ev), "hdr": hdr, "window_ms": R(tend), "app_pid": app_pid,
           "main_tid": main_tid}
    print("kdtl %s: %d events, launch window %.1f ms (marker 1 -> 4), app %s, main thread %x" % (
        a.prefix, len(ev), R(tend), tname(main_tid, tend) if main_tid else "?", main_tid or 0))
    print("  marks: " + ", ".join("%d@%.1f" % (k, R(v[0])) for k, v in sorted(marks.items())))
    # phase marks: exec of the app pid, first thread of the app
    app_exec = None
    for ts, pid, nm in execs:
        if t0 <= ts <= tend:
            print("  exec pid %d -> %s at %.1f ms" % (pid, nm, R(ts)))
            if pid == app_pid:
                app_exec = ts
    # dyld launch (class 31, subclass 7, code 1: start of dyld to main) of the app pid
    dyld_end = None
    for s, e, tid, base in app_iv:
        if base == 0x1f070004 and tid2pid.get(tid) == app_pid and t0 <= s <= tend:
            print("  dyld launch of the app: %.1f -> %.1f ms (%.1f ms)" % (R(s), R(e), (e - s) / 1e6))
            dyld_end = e if dyld_end is None else max(dyld_end, e)
    out["phases"] = {"app_exec_ms": R(app_exec) if app_exec else None, "dyld_end_ms": R(dyld_end) if dyld_end else None}
    # close open states at tend
    for t in T.values():
        if t.state is not None and t.since is not None and t.since < tend:
            t.segs.append((t.since, max(tend, t.since), t.state, t.waker, t.wake_intr))

    starts = {}

    def seg_at(t, ts):
        st = starts.get(t.tid)
        if st is None:
            st = starts[t.tid] = [s[0] for s in t.segs]
        i = bisect.bisect_left(st, ts) - 1   # last segment starting before ts
        while i >= 0:
            s = t.segs[i]
            if s[0] < ts <= s[1]:
                return s
            if s[1] < ts:
                return None
            i -= 1
        return None

    flat = {}

    def flat_of(t):
        """disjoint (start, end, kind) stretches of kernel activity, innermost kind wins"""
        f = flat.get(t.tid)
        if f is not None:
            return f
        pts = []
        for i, (ks, ke, kind) in enumerate(t.kin):
            pts.append((ks, 1, i))
            pts.append((ke, 0, i))
        pts.sort()
        f, act, last = [], [], None
        for p, typ, i in pts:
            if act and last is not None and p > last:
                f.append((last, p, t.kin[act[-1]][2]))
            if typ == 1:
                act.append(i)
            elif i in act:
                act.remove(i)
            last = p
        flat[t.tid] = (f, [x[0] for x in f])
        return flat[t.tid]

    def kind_at(t, ts):
        """innermost kernel activity of thread t at time ts (what it was blocked in)"""
        f, fs = flat_of(t)
        i = bisect.bisect_right(fs, ts) - 1
        if 0 <= i < len(f) and f[i][0] <= ts <= f[i][1]:
            return f[i][2]
        return "?"

    # --- backward critical-path walk ---
    path = []   # (start, end, tid, cat, extra)
    edges = collections.Counter()
    edge_n = collections.Counter()
    edge_k = collections.Counter()   # (waiter, waker, blocked-in kind) -> ns
    cur, ts, guard = main_tid, tend, 0
    blame = "app"   # whom the app is waiting on while the walk is on other processes' threads
    is_app = lambda tid: tid2pid.get(tid) == app_pid
    # return points: (waiter tid, time it blocked, blame then); retmax[i] = index of the latest block time in [0..i]
    retstk, retmax = [], []

    def emit(lo, hi, tid, cat, b):
        """append [lo, hi] unless it crosses the latest return point; then clip there and return to that waiter"""
        if retstk:
            i = retmax[-1]
            rtid, retst, rbl = retstk[i]
            if retst > lo:
                if hi > retst:
                    path.append((retst, hi, tid, cat, b))
                del retstk[i:]
                del retmax[i:]
                return rtid, retst, rbl
        path.append((lo, hi, tid, cat, b))
        return None

    while cur is not None and ts > t0 and guard < 400000:
        guard += 1
        t = T.get(cur)
        s = seg_at(t, ts) if t else None
        if s is None:
            cr = t.creator if t else None
            if cr and cr[1] < ts:
                r = emit(max(cr[1], t0), ts, cur, "unknown", blame)
                if r:
                    cur, ts, blame = r
                    continue
                if is_app(cur) and not is_app(cr[0]):
                    blame = "spawn:" + tname(cr[0], cr[1]).rsplit("[", 1)[0]
                cur, ts = cr
                continue
            r = emit(t0, ts, cur, "unknown", blame)
            if r:
                cur, ts, blame = r
                continue
            break
        st, en, state, waker, intr = s[0], s[1], s[2], s[3], s[4]
        lo = max(st, t0)
        if state in ("blk", "off") and waker is not None and not intr and waker not in idle_tid and waker != cur \
                and en <= ts:
            edges[(tname(cur, ts), tname(waker, en))] += (ts - lo)
            edge_n[(tname(cur, ts), tname(waker, en))] += 1
            edge_k[(tname(cur, ts), tname(waker, en), kind_at(T[cur], st))] += (ts - lo)
            retstk.append((cur, st, blame))
            retmax.append(len(retstk) - 1 if len(retmax) == 0 or st > retstk[retmax[-1]][1] else retmax[-1])
            if is_app(waker):
                blame = "app"
            elif is_app(cur):
                blame = tname(waker, en).rsplit("[", 1)[0] + " <- " + kind_at(T[cur], st)
            cur, ts = waker, en
            continue
        if state == "run":
            cat = "run"
        elif state == "runq":
            cat = "runq"
        elif state in ("blk", "off"):
            # interrupt / idle wake, self wake, unknown waker, or arrived mid-stretch (the wake lies after ts:
            # jumping would walk forward in time)
            cat = "wait:intr" if (intr or waker in idle_tid) else "wait:self" if waker == cur else "wait:unknown"
        else:
            cat = "unknown"
        r = emit(lo, ts, cur, cat, blame)
        if r:
            cur, ts, blame = r
        else:
            ts = st
    # classify running stretches by kernel activity
    by = collections.Counter()
    byproc = collections.Counter()
    kcount = collections.Counter()
    nent = nflt = 0
    bounds = [t0] + [b for b in (app_exec, dyld_end) if b] + [tend]
    phase = collections.Counter()   # (phase index, category)

    def cat_of(k):
        return "runq" if k == "runq" else k if (k.startswith("wait") or k in ("unknown", "fault", "user+crossing",
                                                                               "intr")) else "syscall/trap"

    def add_phase(lo, hi, k):
        for i in range(len(bounds) - 1):
            ov = min(hi, bounds[i + 1]) - max(lo, bounds[i])
            if ov > 0:
                phase[(i, cat_of(k))] += ov

    for lo, hi, tid, cat, _ in path:
        p = tname(tid, hi).rsplit("[", 1)[0]
        if cat != "run":
            by[(p, cat)] += hi - lo
            byproc[p] += hi - lo
            add_phase(lo, hi, cat)
            continue
        t = T[tid]
        nent += bisect.bisect_left(t.ent, hi) - bisect.bisect_left(t.ent, lo)
        nflt += bisect.bisect_left(t.flt, hi) - bisect.bisect_left(t.flt, lo)
        f, fs = flat_of(T[tid])
        covered = 0
        i = max(0, bisect.bisect_left(fs, lo) - 1)
        while i < len(f) and f[i][0] < hi:
            ks, ke, kind = f[i]
            i += 1
            ov = min(ke, hi) - max(ks, lo)
            if ov > 0:
                by[(p, kind)] += ov
                covered += ov
                kcount[kind] += 1
                add_phase(max(ks, lo), min(ke, hi), kind)
        by[(p, "user+crossing")] += (hi - lo) - covered
        byproc[p] += hi - lo
        add_phase(lo, hi, "user+crossing")
    # the run stretch went to user+crossing whole: per phase, take the kernel stretches back out of it
    for i in range(len(bounds) - 1):
        k = sum(v for (j, c), v in phase.items() if j == i and c not in ("user+crossing", "runq", "unknown")
                and not c.startswith("wait"))
        phase[(i, "user+crossing")] -= k
    tot = sum(hi - lo for lo, hi, _, _, _ in path)
    print("\n  critical path %.1f ms (window %.1f ms), %d stretches, by process:" % (tot / 1e6, R(tend), len(path)))
    for p, v in byproc.most_common(a.top):
        print("    %-28s %8.1f ms" % (p, v / 1e6))
    print("\n  critical path by process and activity (top %d):" % a.top)
    for (p, k), v in by.most_common(a.top):
        print("    %-28s %-28s %8.1f ms%s" % (p, k, v / 1e6, ("  (%d entries)" % kcount[k]) if k in kcount else ""))
    cats = collections.Counter()
    for (p, k), v in by.items():
        c = "runq (vCPU wait)" if k == "runq" else k if k.startswith("wait") or k == "unknown" else \
            "fault" if k == "fault" else "user+crossing" if k == "user+crossing" else "intr" if k == "intr" else \
            "syscall/trap"
        cats[c] += v
    print("\n  critical path by category:")
    for c, v in cats.most_common():
        print("    %-28s %8.1f ms  %5.1f%%" % (c, v / 1e6, 100.0 * v / max(tot, 1)))
    names_ph = ["t0 -> app exec", "app exec -> dyld end", "dyld end -> window"] if len(bounds) == 4 else \
        ["phase %d" % i for i in range(len(bounds) - 1)]
    print("\n  critical path by phase (ms):")
    for i in range(len(bounds) - 1):
        row = {c: v for (j, c), v in phase.items() if j == i}
        print("    %-22s %7.1f-%7.1f: " % (names_ph[i], R(bounds[i]), R(bounds[i + 1])) + ", ".join(
            "%s %.1f" % (c, v / 1e6) for c, v in sorted(row.items(), key=lambda x: -x[1]) if v > 0))
    print("\n  kernel entries on the path: %d syscalls / Mach traps, %d user page-fault traps" % (nent, nflt))
    out["path_entries"] = {"sc": nent, "flt": nflt}
    # path time by the service the app waited on (the app's own threads: "app"; before the app exists: the launch
    # chain), with the run-queue part
    bl, blq = collections.Counter(), collections.Counter()
    for lo, hi, tid, cat, b in path:
        bl[b] += hi - lo
        if cat == "runq":
            blq[b] += hi - lo
    print("\n  critical path by what the app waited on (ms, of which run-queue wait):")
    for b, v in bl.most_common(a.top):
        print("    %-34s %8.1f  (runq %.1f)" % (b, v / 1e6, blq[b] / 1e6))
    out["blame"] = {b: [v / 1e6, blq[b] / 1e6] for b, v in bl.items()}
    # the path itself, oldest first: [start_ms, end_ms, tid (hex), thread name, category, blame]
    out["path"] = [[R(lo), R(hi), "%x" % tid, tname(tid, hi), cat, b] for lo, hi, tid, cat, b in reversed(path)]
    print("\n  blocking edges on the path (waiter -> waker; the waiter's whole blocked stretch, so these overlap):")
    for (w, k), v in edges.most_common(10):
        print("    %-30s -> %-30s %8.1f ms (%d)" % (w, k, v / 1e6, edge_n[(w, k)]))
    print("\n  blocking edges by what the waiter was blocked in (top 15):")
    for (w, k, kk), v in edge_k.most_common(15):
        print("    %-26s -> %-26s %-26s %8.1f ms" % (w, k, kk, v / 1e6))
    # window-wide totals
    run_ns, rq_ns = collections.Counter(), collections.Counter()
    for t in T.values():
        p = tname(t.tid, tend).rsplit("[", 1)[0]
        for s in t.segs:
            lo, hi = max(s[0], t0), min(s[1], tend)
            if hi <= lo:
                continue
            if s[2] == "run" and t.tid not in idle_tid:
                run_ns[p] += hi - lo
            elif s[2] == "runq" and t.tid not in idle_tid:
                rq_ns[p] += hi - lo
    W = max(tend - t0, 1)
    print("\n  window totals: guest CPU (threads running, all vCPUs) %.1f ms = %.2f vCPUs; run-queue wait %.1f ms "
          "(mean runnable-not-running %.2f threads); idle-thread time %.1f ms (whole trace)" % (
              sum(run_ns.values()) / 1e6, sum(run_ns.values()) / W, sum(rq_ns.values()) / 1e6,
              sum(rq_ns.values()) / W, sum(idle_ns.values()) / 1e6))
    print("  busiest processes in the window (CPU ms / run-queue ms):")
    for p, v in run_ns.most_common(12):
        print("    %-28s %8.1f / %8.1f" % (p, v / 1e6, rq_ns[p] / 1e6))
    # the same totals before t0 and after the window (to the end of the trace): work around versus for the window
    tlast = ev[-1][0]
    for lab, lo0, hi0 in (("before t0", ev[0][0], t0), ("after the window", tend, tlast)):
        rn, rq = collections.Counter(), collections.Counter()
        for t in T.values():
            if t.tid in idle_tid:
                continue
            p = tname(t.tid, min(hi0, tlast)).rsplit("[", 1)[0]
            segs = list(t.segs)
            if t.state is not None and t.since is not None and t.since < tlast:
                segs.append((max(t.since, tend), tlast, t.state))   # the open state, cut at tend above
            for s in segs:
                lo, hi = max(s[0], lo0), min(s[1], hi0)
                if hi <= lo:
                    continue
                if s[2] == "run":
                    rn[p] += hi - lo
                elif s[2] == "runq":
                    rq[p] += hi - lo
        Wb = max(hi0 - lo0, 1)
        print("\n  %s (%.1f ms): guest CPU %.1f ms = %.2f vCPUs; run-queue wait %.1f ms" % (
            lab, Wb / 1e6, sum(rn.values()) / 1e6, sum(rn.values()) / Wb, sum(rq.values()) / 1e6))
        print("    busiest: " + ", ".join("%s %.0f/%.0f" % (p, v / 1e6, rq[p] / 1e6) for p, v in rn.most_common(10)))
        out["%s_run_ms" % lab.split()[0]] = {k: v / 1e6 for k, v in rn.items()}
        out["%s_span_ms" % lab.split()[0]] = Wb / 1e6
    # app START/END intervals (dyld, AppKit, signposts) of the app pid
    iv = collections.Counter()
    ivn = collections.Counter()
    for s, e, tid, base in app_iv:
        if tid2pid.get(tid) == app_pid and t0 <= s <= tend:
            iv[base] += e - s
            ivn[base] += 1
    if iv:
        print("\n  app pid START/END intervals by debugid (classes 31 dyld, 33 apps):")
        for b, v in iv.most_common(12):
            print("    0x%08x %8.1f ms (%d)" % (b, v / 1e6, ivn[b]))
    # IPC from the app: destination pids by message count
    dst = collections.Counter()
    for ts, tid, sp, dp, mid in kmsg:
        if t0 <= ts <= tend and sp == app_pid:
            dst[pname(dp, ts)] += 1
    if dst:
        print("\n  app's Mach messages in the window by destination: " + ", ".join(
            "%s %d" % kv for kv in dst.most_common(12)))
    out.update({"path_ms": tot / 1e6, "by_proc": {k: v / 1e6 for k, v in byproc.items()},
                "by": {"%s|%s" % k: v / 1e6 for k, v in by.items()}, "cats": {k: v / 1e6 for k, v in cats.items()},
                "edges": {"%s -> %s" % k: v / 1e6 for k, v in edges.items()},
                "run_ms": {k: v / 1e6 for k, v in run_ns.items()}, "rq_ms": {k: v / 1e6 for k, v in rq_ns.items()},
                "entries": dict(kcount)})
    if a.json:
        with open(a.json, "w") as f:
            json.dump(out, f, indent=1)


if __name__ == "__main__":
    main()
