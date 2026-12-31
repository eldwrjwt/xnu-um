#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""memmon.py: host memory of a running bench boot (memory gate, AGENTS.md), sampled periodically and on markers.

  python3 -I tools/bench/memmon.py --log LOG --container NAME --run-dir DIR [--every 15]

Follows the console log. Takes a sample every --every seconds (label "p") and on each "@@PERF memmark LABEL" line
(label LABEL), appending one JSON object per sample to DIR/mem.jsonl:
  t (host epoch), label,
  cg: the container cgroup's memory.current, memory.peak and memory.stat anon / shmem / file / kernel / kernel_stack /
      pagetables / slab / sock / percpu (bytes). anon + shmem is the gate's "host memory" (shared pages counted once).
  kinds: per process kind, summed over its processes: n, threads, fds, maps (VMA count), and from smaps_rollup
      rss, pss_anon, pss_shmem, pss_file, private_dirty (bytes). Kinds: kernel (the xnu-um process at the root of the
      VM's process tree), stubs (skas-spawner processes, plus any other xnu-um process), metald (xnu-um-metald),
      xlat (the shader translator, xnu-um-xlat / m2v), and other:NAME.
      Guest RAM is the shmem (memfd) the kernel maps: cg shmem counts it once; per-kind pss_shmem splits it.
Stops at the host's "EXIT=" line or DIR/driver.done. Read-only on the VM (reads /proc and cgroupfs only).
"""
import argparse, json, os, re, time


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


CGKEYS = ("anon", "shmem", "file", "kernel", "kernel_stack", "pagetables", "slab", "sock", "percpu")
SMAPS = {"Rss": "rss", "Pss_Anon": "pss_anon", "Pss_Shmem": "pss_shmem", "Pss_File": "pss_file",
         "Private_Dirty": "private_dirty"}


def status(p):
    st = readf(f"/proc/{p}/status") or ""
    return dict((l.split(":", 1)[0], l.split(":", 1)[1].strip()) for l in st.splitlines() if ":" in l)


STUB_NAMES = ("xnu-um", "skas-spawner")


def sample(cg, label):
    stat = {}
    for l in (readf(os.path.join(cg, "memory.stat")) or "").splitlines():
        k, _, v = l.partition(" ")
        if k in CGKEYS:
            stat[k] = int(v)
    for k, f in (("current", "memory.current"), ("peak", "memory.peak")):
        v = (readf(os.path.join(cg, f)) or "").strip()
        stat[k] = int(v) if v.isdigit() else None
    for l in (readf(os.path.join(cg, "cpu.stat")) or "").splitlines():   # cgroup CPU so far (login / launch CPU)
        if l.startswith("usage_usec "):
            stat["cpu_usec"] = int(l.split()[1])
        elif l.startswith("user_usec "):
            stat["user_usec"] = int(l.split()[1])
        elif l.startswith("system_usec "):   # includes exited stub processes (lksplit.py)
            stat["sys_usec"] = int(l.split()[1])
    pids = [int(p) for p in (readf(os.path.join(cg, "cgroup.procs")) or "").split()]
    info = {p: status(p) for p in pids}
    # stubs are forked by the host's spawner thread, so their Name is "skas-spawner" (or "xnu-um"): count both, but
    # only below the xnu-um kernel process (as tests/userland/stubmem.py, runtime 27 Dec)
    um = {p for p, d in info.items() if d.get("Name") in STUB_NAMES}
    roots = [p for p in um if info[p].get("Name") == "xnu-um" and int(info[p].get("PPid", "0")) not in um]
    kern = min(roots) if roots else None

    def below(p):
        seen = set()
        while p in info and p not in seen:
            seen.add(p)
            p = int(info[p].get("PPid", "0") or 0)
            if p == kern:
                return True
        return False
    stubs = {p for p in um if p != kern and kern is not None and below(p)}
    kinds = {}
    for p, d in info.items():
        n = d.get("Name", "?")
        kind = "kernel" if p == kern else "stubs" if p in stubs else "metald" if n == "xnu-um-metald" else \
            "xlat" if n in ("m2v", "xnu-um-xlat") else "other:" + n
        x = kinds.setdefault(kind, {"n": 0, "threads": 0, "fds": 0, "maps": 0, "rss": 0, "pss_anon": 0,
                                    "pss_shmem": 0, "pss_file": 0, "private_dirty": 0})
        x["n"] += 1
        x["threads"] += int(d.get("Threads", "0") or 0)
        try:
            x["fds"] += len(os.listdir(f"/proc/{p}/fd"))
        except OSError:
            pass
        m = readf(f"/proc/{p}/maps")
        x["maps"] += m.count("\n") if m else 0
        for l in (readf(f"/proc/{p}/smaps_rollup") or "").splitlines():
            k, _, v = l.partition(":")
            if k in SMAPS:
                x[SMAPS[k]] += int(v.split()[0]) * 1024
    r = {"t": round(time.time(), 2), "label": label, "cg": stat, "kinds": kinds}
    if KDETAIL and kern is not None and label != "p":
        r["kdetail"] = kdetail(kern)
    return r


KDETAIL = False
ARENA = 64 << 20   # glibc HEAP_MAX_SIZE on 64-bit: secondary-arena heaps are 64 MiB-aligned anon mappings


def kdetail(pid):
    """Anonymous bytes of the kernel process by mapping class (glibc host): heap (main arena, [heap]), arena:ADDR
    (each secondary-arena heap: rw anon mapping at a 64 MiB-aligned start), stack (rw anon mapping right after a
    PROT_NONE guard), anon-named:NAME ([anon:NAME]), anon (other private anon, e.g. large malloc mmaps), file, shmem;
    plus the count of mappings per class and the 8 largest "anon" mappings (start, size, Anonymous)."""
    out, cnt, big = {}, {}, []
    prev_end, prev_prot, cur = None, "", None
    for l in (readf(f"/proc/{pid}/smaps") or "").splitlines():
        f = l.split()
        if f and "-" in f[0] and len(f) >= 5 and not f[0].endswith(":"):
            try:
                s, e = (int(x, 16) for x in f[0].split("-"))
            except ValueError:
                continue
            prot, ino = f[1], f[4]
            name = " ".join(f[5:]) if len(f) > 5 else ""
            if name == "[heap]":
                c = "heap"
            elif name.startswith("[anon:"):
                c = "anon-named:" + name[6:-1]
            elif name.startswith("/memfd:") or "(deleted)" in name or name.startswith("/dev/shm") or name.startswith("/SYSV"):
                c = "shmem"
            elif name.startswith("[stack"):
                c = "stack"
            elif name and ino != "0":
                c = "file"
            elif name:
                c = "special:" + name
            elif "w" not in prot:
                c = "none"
            elif s % ARENA == 0:
                c = "arena:%x" % s
            elif prev_end == s and prev_prot.startswith("---"):
                c = "stack"
            else:
                c = "anon"
            cur = (c, s, e)
            cnt[c] = cnt.get(c, 0) + 1
            prev_end, prev_prot = e, prot
        elif f and f[0] == "Anonymous:" and cur is not None:
            v = int(f[1]) * 1024
            out[cur[0]] = out.get(cur[0], 0) + v
            if cur[0] == "anon" and v:
                big.append((v, "%x" % cur[1], cur[2] - cur[1]))
    big.sort(reverse=True)
    return {"anon_by_class": out, "maps_by_class": cnt, "top_anon": big[:8]}


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--log", required=True)
    a.add_argument("--container", required=True)
    a.add_argument("--run-dir", required=True)
    a.add_argument("--every", type=float, default=15)
    a.add_argument("--kdetail", action="store_true", help="per-mapping-class anon of the kernel process at markers")
    o = a.parse_args()
    global KDETAIL
    KDETAIL = o.kdetail
    out = os.path.join(o.run_dir, "mem.jsonl")
    done = os.path.join(o.run_dir, "driver.done")
    cg = None
    t0 = time.time()
    while cg is None:   # the boot may sit in the bootslot queue for a long time: wait for it, not a fixed hour
        if os.path.exists(done) or time.time() - t0 > 12 * 3600:
            print("memmon: container %s never appeared" % o.container, flush=True)
            return
        cg = cg_of(o.container)
        if cg is None:
            time.sleep(2)
    print("memmon: container up after %.0f s: %s" % (time.time() - t0, cg), flush=True)
    pos = 0
    tail = ""
    nxt = 0.0
    mark = re.compile(r"@@PERF memmark (\S+)")
    with open(out, "a") as w:
        while True:
            labels = []
            stop = False
            try:
                with open(o.log, errors="replace") as f:
                    f.seek(pos)
                    chunk = f.read()
                    pos = f.tell()
            except OSError:
                chunk = ""
            # complete lines only: a marker line read half-written would give a truncated label
            chunk = tail + chunk
            lines = chunk.split("\n")
            tail = lines.pop()
            for l in lines:
                m = mark.search(l)
                if m:
                    labels.append(m.group(1))
                if "EXIT=" in l:
                    stop = True
            now = time.time()
            if now >= nxt and not labels:
                labels.append("p")
                nxt = now + o.every
            for lab in labels:
                if not os.path.isdir(cg):
                    return
                w.write(json.dumps(sample(cg, lab)) + "\n")
                w.flush()
            if stop or os.path.exists(done) or not os.path.isdir(cg):
                return
            time.sleep(0.5)


if __name__ == "__main__":
    main()
