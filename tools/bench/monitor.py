#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""monitor.py: the host side of one tools/bench/bench.sh run (performance agent).

  python3 -I tools/bench/monitor.py guest --log LOG --container NAME --run-dir DIR --results FILE [--meta K=V ...]
  python3 -I tools/bench/monitor.py native --log LOG --results FILE [--meta K=V ...]

guest: started before the boot. It follows the console log as it grows and stamps every line with the host
CLOCK_BOOTTIME, finds the VM's processes in the container's cgroup (tests/userland/stubmem.py), and takes a full host
memory sample whenever the guest prints "@@PERF mem K" (tests/bench/guest/idle.sh). It stops when the log has the
host's "EXIT=" line or DIR/driver.done exists, then appends ONE JSON line to --results and writes DIR/record.json and
DIR/stamped.log (the console with "+SECONDS" stamps relative to the host process start).
native: parse a perfbench run on the Linux host (tools/bench/native.sh) into one JSON line.

Boot markers (seconds from the start of the host xnu-um process, /proc/PID/stat starttime, 10 ms resolution):
  kernel_entry  "um_kernel_entry (machine layer)"                host loader done, XNU entered
  init_done     "load_init_program: attempting to load /sbin/launchd"   kernel init done, bsd_init execs pid 1
  launchd       "hello, launchd UUID"                           launchd's first log line
  shell         "=== xnu-um-cmd BEGIN ==="                      root shell: the CMD job runs (launchd job, as root)
  quiet         "@@PERF mark quiet"                             IOKit platform expert device busy 0 (guest poll, 2 s)
  iokit_daemon  "IOKit: iokit daemon launched"                  kernel console, printed once (P-PERF6, k86+)
  iokit_quiet   "IOKit: registry quiet"                         kernel console, first of possibly several (P-PERF6)
  en0           "@@PERF mark en0"                               NET=1: en0 has an IPv4 address (guest poll, 2 s)
  cmd_end       "=== xnu-um-cmd END"                            host_exit  "EXIT="
Read-only on /proc and the cgroup; never signals or touches the VM.
"""
import argparse, hashlib, importlib.util, json, os, re, subprocess, sys, time
sys.dont_write_bytecode = True   # no __pycache__ next to stubmem.py or here

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
K = os.path.dirname(R)
spec = importlib.util.spec_from_file_location("stubmem", os.path.join(R, "tests", "userland", "stubmem.py"))
stubmem = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stubmem)

MARKS = [
    ("kernel_entry", "um_kernel_entry (machine layer)"),
    ("init_done", "load_init_program: attempting to load /sbin/launchd"),
    ("launchd", "hello, launchd UUID"),
    ("shell", "=== xnu-um-cmd BEGIN ==="),
    ("quiet", "@@PERF mark quiet "),
    ("quiet_never", "@@PERF mark quiet-never"),
    ("iokit_daemon", "IOKit: iokit daemon launched"),
    ("iokit_quiet", "IOKit: registry quiet"),
    ("en0", "@@PERF mark en0 "),
    ("en0_never", "@@PERF mark en0-never"),
    ("cmd_end", "=== xnu-um-cmd END"),
    ("host_exit", "EXIT="),
    ("panic", "panic("),
    ("fatal", "fatal signal"),
]
RE_B = re.compile(r"@@PERF b (\S+) (\S+) (\S+) n=(\d+) min=(\S+) max=(\S+)(?: note=(.*))?$")
RE_E = re.compile(r"@@PERF e (\S+) (.*)$")
RE_VM = re.compile(r"@@PERF vm (\d+) (.*)$")
RE_PROCS = re.compile(r"@@PERF procs (\d+) +(\d+)")
RE_MEM = re.compile(r"@@PERF mem (\d+)\s*$")
RE_SYSCTL = re.compile(r"@@PERF sysctl (\d+) ([\w.]+): (-?\d+)\s*$")
RE_T = re.compile(r"\bt=(\d+)")
CLK_TCK = os.sysconf("SC_CLK_TCK")


def boottime():
    return time.clock_gettime(time.CLOCK_BOOTTIME)


def readf(p):
    try:
        with open(p) as f:
            return f.read()
    except OSError:
        return None


def sha256_file(p):
    h = hashlib.sha256()
    try:
        with open(p, "rb") as f:
            for b in iter(lambda: f.read(1 << 20), b""):
                h.update(b)
    except OSError as e:
        return "error:%s" % e.strerror
    return h.hexdigest()


def proc_start(pid):
    s = readf(f"/proc/{pid}/stat")
    if not s:
        return None
    return int(s[s.rindex(")") + 2:].split()[19]) / CLK_TCK


def rollup(pid):
    s = readf(f"/proc/{pid}/smaps_rollup")
    if not s:
        return {}
    d = {}
    for line in s.splitlines()[1:]:
        k, _, v = line.partition(":")
        v = v.split()
        if v and v[0].isdigit():
            d[k] = int(v[0])
    return d


MEMSTAT_KEEP = ("anon", "file", "shmem", "file_mapped", "file_dirty", "kernel", "kernel_stack", "pagetables",
                "sec_pagetables", "slab_reclaimable", "slab_unreclaimable", "sock", "percpu", "active_file",
                "inactive_file", "unevictable")


def cg_full(cg):
    out = {}
    for f in ("memory.current", "memory.peak"):
        v = readf(os.path.join(cg, f))
        if v and v.strip().isdigit():
            out[f.split(".")[1] + "_kb"] = int(v) // 1024
    for line in (readf(os.path.join(cg, "cpu.stat")) or "").splitlines():
        k, _, v = line.partition(" ")
        if k in ("usage_usec", "user_usec", "system_usec") and v.strip().isdigit():
            out["cpu_" + k] = int(v)
    s = readf(os.path.join(cg, "memory.stat")) or ""
    keep = ("anon", "file", "shmem", "file_mapped", "kernel", "kernel_stack", "pagetables", "sec_pagetables", "slab",
            "slab_reclaimable", "slab_unreclaimable", "sock", "percpu")
    for line in s.splitlines():
        k, _, v = line.partition(" ")
        if k in keep and v.strip().isdigit():
            out[k + "_kb"] = int(v) // 1024
    return out


class SArgs:
    pid = None
    shared = (0x7ff800000000, 0x7ff800000000 + 0x800000000)
    stub_win = (0x7fffffe02000, 0x7ffffffff000)

    def __init__(self, t0):
        self.t0 = t0


RAM_BYTES = None      # guest RAM size (meta mem=): splits the memfd into guest RAM and the windows after it


def mib_of(v):
    m = re.fullmatch(r"(\d+)([GgMm]?)", v or "")
    if not m:
        return None
    return int(m.group(1)) * (1024 if m.group(2) in ("G", "g") else 1)


def memfd_split(pid, split):
    """allocated kB of the RAM memfd below split (guest RAM) and from split on (P-S9 slide window etc.), by walking
    SEEK_DATA/SEEK_HOLE on /proc/pid/fd/N (read-only; nothing is changed)"""
    try:
        fds = os.listdir(f"/proc/{pid}/fd")
    except OSError:
        return None
    for fd in fds:
        path = f"/proc/{pid}/fd/{fd}"
        try:
            if not os.readlink(path).startswith(stubmem.RAM):
                continue
            f = os.open(path, os.O_RDONLY)
        except OSError:
            continue
        try:
            size, lo, hi, off = os.fstat(f).st_size, 0, 0, 0
            while off < size:
                try:
                    d = os.lseek(f, off, os.SEEK_DATA)
                except OSError:
                    break
                h = os.lseek(f, d, os.SEEK_HOLE)
                if d < split:
                    lo += min(h, split) - d
                if h > split:
                    hi += h - max(d, split)
                off = h
            return {"ram_kb": lo // 1024, "after_ram_kb": hi // 1024}
        finally:
            os.close(f)
    return None


def mem_sample(cg, t0):
    """one full host memory sample of the VM in cgroup cg"""
    t = time.time()
    s = stubmem.sample(SArgs(t0), cg)
    if s is None:
        return None
    kp = s["kernel_pid"]
    ks = stubmem.status(kp) or {}
    kr = rollup(kp)
    stub = {"Rss": 0, "Pss": 0, "Pss_Anon": 0, "Pss_File": 0, "Pss_Shmem": 0, "Anonymous": 0}
    for r in s["rows"]:
        ro = rollup(r["pid"])
        for k in stub:
            stub[k] += ro.get(k, 0)
    top = sorted(s["rows"], key=lambda r: -r["VmPTE"])[:5]
    return {
        "sample_s": round(time.time() - t, 2),
        "cgroup": cg_full(cg),
        "memfd_alloc_kb": s["memfd_alloc_kb"], "memfd_size_kb": s["memfd_size_kb"],
        "memfd_split": memfd_split(kp, RAM_BYTES) if RAM_BYTES else None,
        "host_loadavg": (stubmem.read("/proc/loadavg") or "").split()[:3],
        "kernel": {"pid": kp, "VmRSS": stubmem.kb(ks, "VmRSS"), "RssAnon": stubmem.kb(ks, "RssAnon"),
                   "RssFile": stubmem.kb(ks, "RssFile"), "RssShmem": stubmem.kb(ks, "RssShmem"),
                   "VmPTE": stubmem.kb(ks, "VmPTE"), "vmas": s["kernel"]["vmas"],
                   "Pss": kr.get("Pss", 0), "Pss_Anon": kr.get("Pss_Anon", 0), "Pss_File": kr.get("Pss_File", 0),
                   "Pss_Shmem": kr.get("Pss_Shmem", 0)},
        "stubs": dict(count=s["stubs"], VmPTE=s["stub"]["VmPTE"], VmPTE_max=s["stub_max_VmPTE"], vmas=s["stub"]["vmas"],
                      ram_vmas=s["stub"]["ram_vmas"], file_vmas=s["stub"]["file_vmas"], anon_vmas=s["stub"]["anon_vmas"],
                      pmd2m=s["stub"]["pmd2m"], pmd2m_shared=s["stub"]["shared"], **stub),
        "top_stubs_by_VmPTE": [{k: r[k] for k in ("pid", "VmPTE", "vmas", "ram_vmas", "file_vmas", "pmd2m", "VmRSS")}
                               for r in top],
    }


def parse_vm(lines):
    d = {}
    for l in lines:
        k, _, v = l.rpartition(":")
        v = v.strip().rstrip(".")
        if v.isdigit():
            d[k.strip().strip('"').replace(" ", "_").replace('"', "")] = int(v)
        m = re.search(r"page size of (\d+) bytes", l)
        if m:
            d["page_size"] = int(m.group(1))
    return d


class Parser:
    def __init__(self):
        self.micro, self.errors, self.vm, self.procs, self.marks, self.notes = {}, [], {}, {}, {}, {}
        self.sysctl = {}

    def line(self, l, ts):
        for key, pat in MARKS:
            if pat in l and key not in self.marks:
                self.marks[key] = ts
                if key in ("quiet", "en0", "quiet_never", "en0_never"):
                    m = RE_T.search(l)
                    self.notes[key] = {"guest_t": int(m.group(1)) if m else None, "line": l[l.find("@@PERF"):][:300]}
        i = l.find("@@PERF ")
        if i < 0:
            return None
        p = l[i:]
        m = RE_B.match(p)
        if m:
            self.micro[m.group(1)] = {"v": float(m.group(2)), "unit": m.group(3), "n": int(m.group(4)),
                                      "min": float(m.group(5)), "max": float(m.group(6)),
                                      **({"note": m.group(7)} if m.group(7) else {})}
            return None
        m = RE_E.match(p)
        if m:
            self.errors.append({"name": m.group(1), "text": m.group(2)[:300]})
            return None
        m = RE_VM.match(p)
        if m:
            self.vm.setdefault(m.group(1), []).append(m.group(2))
            return None
        m = RE_SYSCTL.match(p)
        if m:
            self.sysctl.setdefault(m.group(1), {})[m.group(2)] = int(m.group(3))
            return None
        m = RE_PROCS.match(p)
        if m:
            self.procs[m.group(1)] = int(m.group(2))
            return None
        m = RE_MEM.match(p)
        if m:
            return m.group(1)
        return None


def container_cg(name):
    cid = os.popen(f"docker inspect -f '{{{{.Id}}}}' {name} 2>/dev/null").read().strip()
    if cid and os.path.isdir(f"/sys/fs/cgroup/system.slice/docker-{cid}.scope"):
        return f"/sys/fs/cgroup/system.slice/docker-{cid}.scope"
    return None


def image_info(kpid):
    """sha256 of the exact host binary and kernel image the VM runs (its /proc maps), not of the current files"""
    out = {}
    exe = os.readlink(f"/proc/{kpid}/exe") if os.path.exists(f"/proc/{kpid}/exe") else None
    out["host"] = {"path": exe, "sha256": sha256_file(f"/proc/{kpid}/exe")}
    maps = readf(f"/proc/{kpid}/maps") or ""
    kpath = None
    for line in maps.splitlines():
        f = line.split(None, 5)
        if len(f) > 5 and ("kernel" in os.path.basename(f[5])) and f[5].startswith("/k/"):
            kpath = f[5]
            break
    if kpath:
        hp = K + kpath[2:] if kpath.startswith("/k/") else kpath
        out["kernel"] = {"path": kpath, "sha256": sha256_file(hp)}
    return out


def append_record(path, rec):
    data = (json.dumps(rec, sort_keys=True) + "\n").encode()
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)


def meta_dict(items):
    d = {}
    for it in items or []:
        k, _, v = it.partition("=")
        d[k] = v
    return d


def contention_now(own):
    """host contention at this moment: 1-min load average and the other xnu-um VM containers that are up"""
    import subprocess
    out = {"load1": None, "other_vms": None, "other_perf_vms": None}
    la = (stubmem.read("/proc/loadavg") or "").split()
    if la:
        out["load1"] = float(la[0])
    try:
        names = subprocess.run(["docker", "ps", "--format", "{{.Names}}"], capture_output=True, text=True,
                               timeout=10).stdout.split()
        vms = [n for n in names if n.startswith("xnu-um") and n != own and
               not any(x in n for x in ("-build-", "-inst-", "-native-", "-rec-"))]
        out["other_vms"] = len(vms)
        out["other_perf_vms"] = len([n for n in vms if n.startswith("xnu-um-perf-")])
    except (OSError, subprocess.SubprocessError):
        pass
    return out


def guest(a):
    rd = a.run_dir
    done_flag = os.path.join(rd, "driver.done")
    p = Parser()
    stamped = []
    mem = {}
    t_mon0 = boottime()
    cg = None
    kpid = None
    t0 = None
    first_line_t = None
    images = {}
    buf = b""
    pos = 0
    last_growth = boottime()
    cont, next_cont = [], 0.0
    memser, next_mem = [], 0.0   # VM memory.current every 5 s (cap kills: EXIT=137)
    memstat = []                 # [t, {memory.stat key: MiB}] every 5 s, with memser
    # the cgroup is gone once a cap-killed container exits, so its memory.events oom_kill cannot be read afterwards:
    # docker's own "oom" event for this container (read-only API) tells a cap kill from another SIGKILL
    try:
        oomev = subprocess.Popen(["docker", "events", "--filter", "container=" + a.container, "--filter", "event=oom",
                                  "--format", "{{.Time}}"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                 text=True) if a.container else None
    except OSError:
        oomev = None
    while True:
        now = boottime()
        if kpid is not None and now >= next_cont:
            c = contention_now(a.container)
            c["t_host"] = now
            if cg:   # VM memory every 30 s: cap kills (EXIT=137) leave no other trace once the container is gone
                for f, k in (("memory.current", "mem_mb"), ("memory.peak", "mem_peak_mb")):
                    v = (readf(os.path.join(cg, f)) or "").strip()
                    if v.isdigit():
                        c[k] = int(v) >> 20
                for line in (readf(os.path.join(cg, "memory.events")) or "").splitlines():
                    k, _, v = line.partition(" ")
                    if k in ("max", "oom", "oom_kill") and v.strip().isdigit():
                        c["mem_" + k] = int(v)
            cont.append(c)
            next_cont = now + 30
        if cg and kpid is not None and now >= next_mem:
            v = (readf(os.path.join(cg, "memory.current")) or "").strip()
            ev = dict(l.partition(" ")[::2] for l in (readf(os.path.join(cg, "memory.events")) or "").splitlines())
            if v.isdigit():   # [t, MiB, oom_kill count]: tells a cap kill from an outside SIGKILL
                memser.append([now, int(v) >> 20, int(ev.get("oom_kill", "-1").strip() or -1)])
            # P-PERF20 follow-up (SMC): what the cgroup holds at each sample, MiB (cap kills leave nothing after)
            ms = {}
            for line in (readf(os.path.join(cg, "memory.stat")) or "").splitlines():
                k, _, x = line.partition(" ")
                if k in MEMSTAT_KEEP and x.strip().isdigit():
                    ms[k] = round(int(x) / 1048576.0, 1)
            if ms:
                memstat.append([now, ms])
            next_mem = now + 5
        if cg is None:
            cg = container_cg(a.container)
        if cg and kpid is None:
            s = stubmem.sample(SArgs(time.time()), cg)
            if s:
                kpid = s["kernel_pid"]
                t0 = proc_start(kpid)
        if kpid is not None and "kernel" not in images and "kernel_entry" in p.marks:
            try:
                images = image_info(kpid)       # after the loader mapped the kernel image
            except OSError as e:
                images = {"error": str(e), "kernel": None}
        try:
            with open(a.log, "rb") as f:
                f.seek(pos)
                chunk = f.read()
        except OSError:
            chunk = b""
        if chunk:
            now = boottime()                    # stamp when read (not before the cgroup lookups above)
            pos += len(chunk)
            last_growth = now
            buf += chunk
            *lines, buf = buf.split(b"\n")
            for raw in lines:
                l = raw.decode("utf-8", "replace").replace("\r", "")
                if first_line_t is None:
                    first_line_t = now
                stamped.append((now, l))
                k = p.line(l, now)
                if k and cg:
                    ms = mem_sample(cg, time.time())
                    if ms:
                        ms["t_host"] = now
                        mem[k] = ms
        if "host_exit" in p.marks or (os.path.exists(done_flag) and now - last_growth > 2):
            break
        if now - t_mon0 > a.max_seconds:
            p.errors.append({"name": "monitor", "text": "gave up after %d s" % a.max_seconds})
            break
        time.sleep(0.1)
    base = t0 if t0 is not None else first_line_t
    if base is None:
        base = t_mon0
    with open(os.path.join(rd, "stamped.log"), "w") as f:
        for ts, l in stamped:
            f.write("+%8.2f %s\n" % (ts - base, l))
    drv = readf(os.path.join(rd, "driver.log")) or ""
    bootargs, rmline, waited = None, None, None
    for l in drv.splitlines():
        if l.startswith("run-macos: root"):
            rmline = l
            i = l.find("boot-args: ")
            if i >= 0:
                bootargs = l[i + 11:]
        m = re.search(r"bootslot: slot \d+ acquired .*waited (\d+)s", l)
        if m:
            waited = int(m.group(1))
    for k, ms in mem.items():
        ms["t"] = round(ms.pop("t_host") - base, 2)
    for c in cont:
        c["t"] = round(c.pop("t_host") - base, 1)
    memser = [[round(e[0] - base, 1)] + e[1:] for e in memser]
    docker_oom = None
    if oomev is not None:
        oomev.terminate()
        try:
            out, _ = oomev.communicate(timeout=5)
            docker_oom = [int(x) for x in out.split() if x.isdigit()]
        except (subprocess.TimeoutExpired, ValueError):
            docker_oom = None
    rec = {
        "type": "guest", "schema": 1,
        "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "meta": meta_dict(a.meta),
        "images": images,
        "bootargs": bootargs, "run_macos": rmline, "bootslot_waited_s": waited,
        "t0_source": "proc_starttime" if t0 is not None else "first_log_line",
        "first_line_s": round(first_line_t - base, 2) if first_line_t else None,
        "boot": {k: round(v - base, 2) for k, v in p.marks.items()},
        "boot_notes": p.notes,
        "contention": cont,
        "mem_series_mb": memser,
        "mem_stat_series_mb": memstat,
        "docker_oom_events": docker_oom,   # epoch s of each docker "oom" event of the container ([] = none)
        "mem": mem,
        "guest_vm_stat": {k: parse_vm(v) for k, v in p.vm.items()},
        "guest_procs": p.procs,
        "guest_sysctl": p.sysctl,
        "micro": p.micro,
        "errors": p.errors,
    }
    rec["ok"] = "cmd_end" in p.marks and "panic" not in p.marks and "fatal" not in p.marks
    with open(os.path.join(rd, "record.json"), "w") as f:
        json.dump(rec, f, indent=1, sort_keys=True)
    append_record(a.results, rec)
    b = rec["boot"]
    print("monitor: %s ok=%s boot %s micro=%d mem=%s errors=%d" % (
        rec["meta"].get("id"), rec["ok"], " ".join("%s=%s" % (k, b[k]) for k in
        ("kernel_entry", "init_done", "launchd", "iokit_daemon", "iokit_quiet", "shell", "quiet", "en0", "cmd_end")
        if k in b),
        len(p.micro), ",".join(sorted(mem)), len(p.errors)))


def native(a):
    p = Parser()
    with open(a.log, errors="replace") as f:
        for l in f:
            p.line(l.rstrip("\n"), 0)
    rec = {"type": "native", "schema": 1, "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
           "meta": meta_dict(a.meta), "micro": p.micro, "errors": p.errors, "ok": bool(p.micro)}
    append_record(a.results, rec)
    print("monitor: native %s micro=%d errors=%d" % (rec["meta"].get("id"), len(p.micro), len(p.errors)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=("guest", "native"))
    ap.add_argument("--log", required=True)
    ap.add_argument("--container")
    ap.add_argument("--run-dir")
    ap.add_argument("--results", required=True)
    ap.add_argument("--meta", action="append")
    ap.add_argument("--max-seconds", type=int, default=3600)
    a = ap.parse_args()
    global RAM_BYTES
    mib = mib_of(meta_dict(a.meta).get("mem"))
    RAM_BYTES = mib << 20 if mib else None
    if a.what == "guest":
        if not a.container or not a.run_dir:
            sys.exit("monitor: guest needs --container and --run-dir")
        guest(a)
    else:
        native(a)


if __name__ == "__main__":
    main()
