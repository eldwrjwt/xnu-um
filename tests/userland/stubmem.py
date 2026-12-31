#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-side harness: the page-table and VMA cost of one xnu-um VM, split into the kernel process and its stubs.

    python3 -I tests/userland/stubmem.py (--container NAME | --pid PID) [--interval S] [--count N]
                                         [--top K] [--out FILE] [--shared BASE:SIZE]

Run on the host (not in the container) while a VM runs. It samples every --interval seconds (default 2) until the VM
ends or --count samples are taken, and prints one line per sample plus a summary with the peaks and the --top
(default 8) stubs by VmPTE at the sample where the stub VmPTE sum peaked. Read-only: it only reads /proc and the
container's cgroup files. --out also writes the summary as JSON.

Processes: the kernel process is the xnu-um process whose parent is not xnu-um (the --pid itself, or the oldest
in the container). Every xnu-um or skas-spawner process descended from it is counted as a stub (stubs are forked by
the spawner thread and carry its name): the zygote (a few pages) and
the pool's blank address spaces are included, so `stubs` is the live address-space count plus about 3.

Per stub, from /proc/PID/status and /proc/PID/maps:
  VmPTE      host page-table bytes (all levels) the kernel charges to the stub
  vmas       mapping count (vm.max_map_count applies per process; includes the stub window and [vdso]); of the
             guest mappings: ram_vmas (guest RAM memfd), file_vmas (DAX: hostfs files), anon_vmas, rw_vmas (writable)
  size class guest RAM VMAs by length: 4k, 8k-60k, 64k-2m (< 2 MiB), >=2m
  pmd2m      distinct 2 MiB VA regions holding guest mappings (any backing; the stub window --stub-win and [vdso]
             are left out): each needs one 4 KiB PTE page once any page in it is populated (Linux allocates
             PTE pages lazily), so pmd2m * 4 KiB is the most the stub's last-level page tables can need for
             them, not a floor (27 Dec: 90240 kB against a real VmPTE of 41612 kB). Merging small VMAs into
             chunks lowers `vmas` (VMA slab) but not this bound; only fewer regions or PMD mappings do.
  shared     the part of pmd2m inside the guest shared region (--shared, default x86_64 macOS
             0x7ff800000000:0x800000000, the dyld shared cache)
Container mode also reports the cgroup's memory.stat pagetables and slab_unreclaimable (VMA and maple-tree slab is
in slab_unreclaimable) and the guest RAM memfd's allocated bytes.
"""
import argparse
import json
import os
import sys
import time

RAM = "/memfd:xnu-um-ram"
PMD = 1 << 21


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


def status(pid):
    s = read(f"/proc/{pid}/status")
    if s is None:
        return None
    d = {}
    for line in s.splitlines():
        k, _, v = line.partition(":")
        d[k] = v.strip()
    return d


def kb(d, k):
    v = d.get(k, "0 kB").split()
    return int(v[0]) if v else 0


# Stubs are forked by the host's spawner thread, so their Name is that thread's ("skas-spawner"), not "xnu-um"
# (27 Dec: matching "xnu-um" alone counted 0 stubs).
STUB_NAMES = ("xnu-um", "skas-spawner")


def xnu_procs(pids):
    """pid -> (ppid, status) for the xnu-um kernel and stub processes among pids"""
    out = {}
    for p in pids:
        st = status(p)
        if st and st.get("Name") in STUB_NAMES:
            out[p] = (int(st.get("PPid", "0")), st)
    return out


def container_pids(cg):
    s = read(os.path.join(cg, "cgroup.procs"))
    return [int(x) for x in s.split()] if s else []


def all_pids():
    return [int(x) for x in os.listdir("/proc") if x.isdigit()]


def maps_stats(pid, shared, stub_win):
    s = read(f"/proc/{pid}/maps")
    if s is None:
        return None
    vmas = ram = filev = anon = rw = 0
    cls = [0, 0, 0, 0]
    regions = set()
    sh_lo, sh_hi = shared
    w_lo, w_hi = stub_win
    for line in s.splitlines():
        vmas += 1
        f = line.split(None, 5)
        lo, _, hi = f[0].partition("-")
        lo, hi = int(lo, 16), int(hi, 16)
        path = f[5] if len(f) > 5 else ""
        if path.startswith("[") or (lo >= w_lo and hi <= w_hi):
            continue  # [vdso]/[vvar]/[vsyscall], the stub window
        if path.startswith(RAM):
            ram += 1
            n = hi - lo
            cls[0 if n <= 4096 else 1 if n < 65536 else 2 if n < PMD else 3] += 1
        elif path:
            filev += 1  # DAX (hostfs files) or another host file
        else:
            anon += 1
        if "w" in f[1]:
            rw += 1
        for r in range(lo // PMD, (hi - 1) // PMD + 1):
            regions.add(r)
    sh = sum(1 for r in regions if sh_lo <= r * PMD < sh_hi)
    return {"vmas": vmas, "ram_vmas": ram, "file_vmas": filev, "anon_vmas": anon, "rw_vmas": rw, "c4k": cls[0],
            "c60k": cls[1], "c2m": cls[2], "cbig": cls[3], "pmd2m": len(regions), "shared": sh}


def memfd_alloc(pid):
    try:
        for fd in os.listdir(f"/proc/{pid}/fd"):
            p = f"/proc/{pid}/fd/{fd}"
            try:
                if os.readlink(p).startswith(RAM):
                    st = os.stat(p)
                    return st.st_blocks * 512 // 1024, st.st_size // 1024
            except OSError:
                continue
    except OSError:
        pass
    return None, None


def cg_stat(cg):
    s = read(os.path.join(cg, "memory.stat")) if cg else None
    if not s:
        return {}
    d = dict(line.split() for line in s.splitlines() if line.count(" ") == 1)
    return {k: int(d[k]) // 1024 for k in ("pagetables", "slab_unreclaimable", "shmem", "anon") if k in d}


def sample(args, cg):
    procs = xnu_procs(container_pids(cg) if cg else all_pids())
    if args.pid:
        if args.pid not in procs:
            return None
        root = args.pid
    else:
        roots = [p for p, (pp, st) in procs.items() if pp not in procs and st.get("Name") == "xnu-um"]
        if not roots:
            return None
        root = min(roots)  # oldest; one VM per container
    # descendants of root
    kids = {}
    for p, (pp, _) in procs.items():
        kids.setdefault(pp, []).append(p)
    stubs, todo = [], list(kids.get(root, []))
    while todo:
        p = todo.pop()
        stubs.append(p)
        todo.extend(kids.get(p, []))
    kst = procs[root][1]
    km = maps_stats(root, args.shared, (0, 0)) or {}
    rows = []
    for p in stubs:
        st = procs[p][1]
        m = maps_stats(p, args.shared, args.stub_win)
        if m is None:
            continue
        m.update(pid=p, VmPTE=kb(st, "VmPTE"), VmRSS=kb(st, "VmRSS"))
        rows.append(m)
    alloc, size = memfd_alloc(root)
    tot = {k: sum(r[k] for r in rows) for k in ("VmPTE", "vmas", "ram_vmas", "file_vmas", "anon_vmas",
                                                 "rw_vmas", "c4k", "c60k", "c2m", "cbig", "pmd2m", "shared")}
    return {"t": round(time.time() - args.t0, 1), "kernel_pid": root, "stubs": len(rows),
            "stub": tot, "stub_max_VmPTE": max((r["VmPTE"] for r in rows), default=0),
            "kernel": {"VmPTE": kb(kst, "VmPTE"), "VmRSS": kb(kst, "VmRSS"), "vmas": km.get("vmas", 0),
                       "ram_vmas": km.get("ram_vmas", 0)},
            "memfd_alloc_kb": alloc, "memfd_size_kb": size, "cgroup_kb": cg_stat(cg), "rows": rows}


def line(s):
    st, k, c = s["stub"], s["kernel"], s["cgroup_kb"]
    out = (f"t={s['t']} stubs={s['stubs']} stub_VmPTE={st['VmPTE']}kB (max {s['stub_max_VmPTE']}) "
           f"stub_vmas={st['vmas']} (rw {st['rw_vmas']}) file_vmas={st['file_vmas']} anon_vmas={st['anon_vmas']} "
           f"ram_vmas={st['ram_vmas']} [4k {st['c4k']} <64k {st['c60k']} <2m {st['c2m']} "
           f">=2m {st['cbig']}] pmd2m={st['pmd2m']} (at most {st['pmd2m'] * 4}kB PTE, shared {st['shared']}) "
           f"kernel_VmPTE={k['VmPTE']}kB kernel_vmas={k['vmas']}")
    if s["memfd_alloc_kb"] is not None:
        out += f" memfd={s['memfd_alloc_kb']}/{s['memfd_size_kb']}kB"
    if c:
        out += f" cg_pagetables={c.get('pagetables', 0)}kB cg_slab_unrecl={c.get('slab_unreclaimable', 0)}kB"
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--container")
    g.add_argument("--pid", type=int)
    ap.add_argument("--interval", type=float, default=2.0)
    ap.add_argument("--count", type=int, default=0)
    ap.add_argument("--top", type=int, default=8)
    ap.add_argument("--wait", type=float, default=600, help="seconds to wait for the VM to appear")
    ap.add_argument("--out")
    ap.add_argument("--shared", default="0x7ff800000000:0x800000000")
    ap.add_argument("--stub-win", default="0x7fffffe02000:0x7ffffffff000",
                    help="stub window LO:HI (host/user/skas/x86_64/stub_layout.h); not counted as guest mappings")
    args = ap.parse_args()
    b, _, n = args.shared.partition(":")
    args.shared = (int(b, 0), int(b, 0) + int(n, 0))
    lo, _, hi = args.stub_win.partition(":")
    args.stub_win = (int(lo, 0), int(hi, 0))
    args.t0 = time.time()
    cg = None
    if args.container:
        deadline = time.time() + args.wait
        while True:
            try:
                cid = os.popen(f"docker inspect -f '{{{{.Id}}}}' {args.container} 2>/dev/null").read().strip()
            except OSError:
                cid = ""
            if cid and os.path.isdir(f"/sys/fs/cgroup/system.slice/docker-{cid}.scope"):
                cg = f"/sys/fs/cgroup/system.slice/docker-{cid}.scope"
                break
            if time.time() > deadline:
                sys.exit(f"stubmem: container {args.container} did not appear in {args.wait:.0f} s")
            time.sleep(0.5)
    peak, best, n, seen = {}, None, 0, False
    while True:
        s = sample(args, cg)
        if s is None:
            if seen or not args.container or time.time() - args.t0 > args.wait:
                break
            time.sleep(args.interval)
            continue
        seen = True
        n += 1
        print(line(s), flush=True)
        for key, v in (("stub_VmPTE", s["stub"]["VmPTE"]), ("stub_vmas", s["stub"]["vmas"]),
                       ("stubs", s["stubs"]), ("stub_pmd2m", s["stub"]["pmd2m"]),
                       ("kernel_VmPTE", s["kernel"]["VmPTE"]), ("kernel_vmas", s["kernel"]["vmas"]),
                       ("cg_pagetables", s["cgroup_kb"].get("pagetables", 0)),
                       ("cg_slab_unrecl", s["cgroup_kb"].get("slab_unreclaimable", 0))):
            peak[key] = max(peak.get(key, 0), v)
        if best is None or s["stub"]["VmPTE"] >= best["stub"]["VmPTE"]:
            best = s
        if args.count and n >= args.count:
            break
        time.sleep(args.interval)
    if best is None:
        sys.exit("stubmem: no xnu-um VM found")
    print("stubmem: peaks " + " ".join(f"{k}={v}" for k, v in peak.items()))
    print(f"stubmem: at the stub-VmPTE peak (t={best['t']}): {line(best)}")
    print(f"stubmem: top {args.top} stubs by VmPTE:  pid VmPTE_kB vmas ram_vmas file_vmas 4k <64k <2m >=2m pmd2m shared VmRSS_kB")
    for r in sorted(best["rows"], key=lambda r: -r["VmPTE"])[:args.top]:
        print(f"  {r['pid']} {r['VmPTE']} {r['vmas']} {r['ram_vmas']} {r['file_vmas']} {r['c4k']} {r['c60k']} {r['c2m']} {r['cbig']} "
              f"{r['pmd2m']} {r['shared']} {r['VmRSS']}")
    if args.out:
        with open(args.out + ".tmp", "w") as f:
            json.dump({"peaks": peak, "at_peak": best}, f, indent=1)
        os.replace(args.out + ".tmp", args.out)


if __name__ == "__main__":
    main()
