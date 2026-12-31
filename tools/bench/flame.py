#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""flame.py: one self-contained flame graph HTML page (zoom, search, table) from a perfrec recording or folded stacks.

  python3 -I tools/bench/flame.py RUN_DIR T0 T1 OUT.html [TITLE [NOTE | @NOTEFILE]]   perf-all.data cut to CLOCK_MONOTONIC s (marks.tsv)
  python3 -I tools/bench/flame.py --folded FILE UNIT OUT.html [TITLE]
      FILE has "frame;frame;frame NUMBER" lines, root first; UNIT names the number (e.g. "wait-ms"). A frame may start
      with "xnu:", "host:", "guest:" or "linux:" for its colour. Use this for waits (off-CPU), faults, switches, any count.
  python3 -I tools/bench/flame.py --compare A.folded B.folded UNIT OUT.html [TITLE [NOTE | @NOTEFILE]]
      two folded files (e.g. the OUT.html.folded of two recordings: main line A, fast mode B). Width = the larger of the
      two, colour = growth (B above A, red) or shrinkage (B below A, blue); the table lists the largest changes.

CPU mode: width = CPU time in user mode (samples / 999 Hz). perf runs with --all-user here, so Linux kernel time has no
stacks: it is drawn as its own "Linux kernel (no stacks)" box per thread class, from the per-thread counters in
cpu-all.json, scaled to the window when the window is shorter than the recording (labelled so). Guest frames are named
by image: the program of a stub thread comes from the executable its stub process mapped (perf MMAP2 events), the dyld
shared cache is split by dylib through the cache's own image table (read-only, from the guest root the stub mapped),
and the stub's own code (the ring signal handler and the mm thread) is split by its labels in the host binary.
The page has symbol and image names only, no addresses; it is written 0600 and loads nothing from the network.
"""
import bisect, collections, glob, html, json, os, re, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
K = os.path.dirname(R)
HZ = 999.0
STUB_BASE = 0x7fffffe02000          # host/user/skas/x86_64/stub_layout.h: the code memfd page 0 starts with um_skas_stub_start

# stub code labels (host/user/skas/x86_64/stub.S) -> what that code does. The signal frame itself (all registers, XSAVE)
# is written and read back by the Linux kernel on delivery and rt_sigreturn: that is in the Linux kernel box.
STUB_KIND = {
    "um_skas_stub_sig": "signal entry, save fs/gs bases", "sysrw_hook_back": "signal entry, save fs/gs bases",
    "ring_repost": "post the event, futex wake", "sysrw_post": "post the event, futex wake",
    "sysrw_posted": "post the event, futex wake", "um_skas_stub_ring_wake_syscall": "post the event, futex wake",
    "ring_wait": "spin for the resume",
    "ring_sleep": "futex wait for the resume", "um_skas_stub_ring_wait_syscall": "futex wait for the resume",
    "ring_awake": "futex wait for the resume",
    "ring_go": "wait for the mm batch", "um_skas_stub_ring_mwait_syscall": "wait for the mm batch",
    "sysrw_cont_end": "restore fs/gs bases, return", "sig_ret": "restore fs/gs bases, return",
    "sig_not_ring": "non-ring signal",
    "um_skas_stub_ring_restorer": "rt_sigreturn", "um_skas_stub_ring_sigret_syscall": "rt_sigreturn",
    "um_skas_stub_mm_wait": "mm thread: wait for a batch", "mm_block_t": "mm thread: wait for a batch",
    "mm_block": "mm thread: wait for a batch",
    "mm_have": "mm thread: host map ops", "mm_op": "mm thread: host map ops",
    "um_skas_stub_mm_syscall": "mm thread: host map ops", "mm_done": "mm thread: report the batch",
}


def stub_labels(hostbin):
    """(offsets, names) of the stub blob's labels, relative to um_skas_stub_start, from the host binary's symbols"""
    if not hostbin or not os.path.exists(hostbin):
        return [], []
    out = subprocess.run(["nm", "-n", hostbin], capture_output=True, text=True).stdout
    syms = [(int(p[0], 16), p[2]) for p in (l.split() for l in out.splitlines()) if len(p) == 3]
    base = next((a for a, n in syms if n == "um_skas_stub_start"), None)
    end = next((a for a, n in syms if n == "um_skas_stub_end"), None)
    if base is None or end is None:
        return [], []
    lab = sorted((a - base, n) for a, n in syms if base <= a < end)
    return [a for a, _ in lab], [n for _, n in lab]


def stub_kind(name):
    if name in STUB_KIND:
        return STUB_KIND[name]
    if name.startswith("sysrw") or name.startswith("um_sysrw"):
        return "syscall rewrite trampoline"
    return name.replace("um_skas_stub_", "")


class Cache:
    """dyld shared cache image table, read-only from the cache files the stubs mapped: unslid address -> dylib"""

    def __init__(self, main):
        self.ok = False
        files = [main] + sorted(f for f in glob.glob(main + ".*") if f[len(main) + 1:].isdigit())
        self.maps = []                              # (file basename, addr, size, fileoff)
        try:
            for f in files:
                with open(f, "rb") as fh:
                    h = fh.read(0x200)
                    mo, mc = struct.unpack_from("<II", h, 0x10)
                    fh.seek(mo)
                    b = fh.read(32 * mc)
                for i in range(mc):
                    a, s, fo, _, _ = struct.unpack_from("<QQQII", b, 32 * i)
                    self.maps.append((os.path.basename(f), a, s, fo, f))
            d = open(main, "rb").read(0x400)
            io, ic = struct.unpack_from("<II", d, 0x1c0)
            if ic == 0:
                io, ic = struct.unpack_from("<II", d, 0x18)
            imgs = []
            with open(main, "rb") as fh:
                fh.seek(io)
                ib = fh.read(32 * ic)
                for i in range(ic):
                    a, _, _, po, _ = struct.unpack_from("<QQQII", ib, 32 * i)
                    fh.seek(po)
                    p = fh.read(512).split(b"\0", 1)[0].decode("latin1")
                    imgs.append((a, self.text_end(a), os.path.basename(p)))
            imgs.sort()
            self.lo = [a for a, _, _ in imgs]
            self.hi = [e for _, e, _ in imgs]
            self.nm = [n for _, _, n in imgs]
            self.ok = bool(imgs)
        except (OSError, struct.error):
            self.ok = False

    def rd(self, addr, n):
        for _, a, s, fo, f in self.maps:
            if a <= addr < a + s:
                with open(f, "rb") as fh:
                    fh.seek(fo + addr - a)
                    return fh.read(n)
        return None

    def text_end(self, a):
        hd = self.rd(a, 32)
        if not hd:
            return a + 0x1000
        nc, sc = struct.unpack_from("<II", hd, 16)
        lc = self.rd(a + 32, sc) or b""
        q = 0
        for _ in range(nc):
            if q + 8 > len(lc):
                break
            cmd, csz = struct.unpack_from("<II", lc, q)
            if cmd == 0x19 and lc[q + 8:q + 24].split(b"\0", 1)[0] == b"__TEXT":
                va, vs = struct.unpack_from("<QQ", lc, q + 24)
                return va + vs
            if csz == 0:
                break
            q += csz
        return a + 0x1000

    def unslid(self, fname, fileoff):
        for b, a, s, fo, _ in self.maps:
            if b == fname and fo <= fileoff < fo + s:
                return a + fileoff - fo
        return None

    def image(self, addr):
        i = bisect.bisect_right(self.lo, addr) - 1
        return self.nm[i] if i >= 0 and addr < self.hi[i] else None


def host_path(p):
    return K + p[2:] if p.startswith("/k/") else p


def is_exe(path):
    """the stub mapped its program's main executable (not a library, dyld, a plugin or the shared cache)"""
    b = os.path.basename(path)
    if "/macos26/" not in path and not ("/run/" in path and "/upper/" in path):
        return False
    if "/Contents/MacOS/" in path and ".bundle/" not in path and ".plugin/" not in path and ".appex/" not in path:
        return True
    if b.startswith("dyld") or b.endswith(".dylib") or "." in b and not b.endswith(".app"):
        return False
    return not any(x in path for x in ("/Frameworks/", "/PrivateFrameworks/", "/usr/lib/", ".bundle/", ".plugin/"))


RE_MMAP = re.compile(r"PERF_RECORD_MMAP2? (\d+)/\d+: \[0x([0-9a-f]+)\(0x([0-9a-f]+)\) @ (0x[0-9a-f]+|0) .*?\]: (\S+) (.*)$")


def from_perf(d, t0, t1):
    sys.path.insert(0, HERE)
    import perfsym
    with open(os.path.join(d, "record.json")) as f:
        rec = json.load(f)
    addrs, names = perfsym.kernel_syms(rec)
    lo, hi = (addrs[0], addrs[-1] + 0x100000) if addrs else (0, 0)
    hi_ = (rec.get("images") or {}).get("host") or {}
    hb = host_path(hi_["path"]) if hi_.get("path") else (rec.get("meta") or {}).get("hostbin_arg")
    slo, sname = [], []
    if hb and os.path.exists(hb):                   # only the exact host image the VM ran (sha in record.json)
        import hashlib
        if not hi_.get("sha256") or hashlib.sha256(open(hb, "rb").read()).hexdigest() == hi_["sha256"]:
            slo, sname = stub_labels(hb)
    data = "/k" + os.path.join(os.path.abspath(d), "perf-all.data")[len(K):]
    p = subprocess.Popen(["bash", os.path.join(R, "tools", "drun.sh"), "--pull", "never", "--network", "none", "--memory=1024m",
                          "--cpuset-cpus=6,7,14,15", "--name", "xnu-um-perf-rec-flame-%d" % os.getpid(),
                          "-u", "%d:%d" % (os.getuid(), os.getgid()), "-v", K + "/scratch:/k/scratch:ro", "-v", R + ":/k/" + os.path.basename(R) + ":ro",
                          "xnu-um-skas-perf:latest", "perf", "script", "-i", data, "--ns", "--show-mmap-events",
                          "-F", "comm,pid,tid,time,ip,sym,dso",
                          "--time", "%.6f,%.6f" % (t0, t1)], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
    out = collections.Counter()
    exe = {}                                        # host pid -> guest program (first main executable it mapped)
    cache = {"obj": None, "slide": None, "file": None}
    st = collections.Counter()                      # naming coverage
    comm, pid, stack = None, None, []

    def cache_frame(ip, dso):
        c = cache["obj"]
        if c is None or not c.ok or cache["slide"] is None:
            return "guest:system libraries (shared cache)"
        n = c.image(ip - cache["slide"])
        st["cache_named" if n else "cache_unnamed"] += 1
        return "guest:" + n if n else "guest:system libraries (shared cache, no image)"

    def frame(ip, s, dso):
        if lo <= ip < hi:
            i = bisect.bisect_right(addrs, ip) - 1
            return "xnu:" + (names[i].lstrip("_") if i >= 0 else "?")
        if "um-skas-stub" in dso and slo and STUB_BASE <= ip < STUB_BASE + 0x2000:
            i = bisect.bisect_right(slo, ip - STUB_BASE) - 1
            return "host:stub " + (stub_kind(sname[i]) if i >= 0 else "?")
        base = os.path.basename(dso.strip("() ").replace(" (deleted)", ""))
        if "/macos26/" in dso or "dyld_shared_cache" in dso or "/run/" in dso and "/upper/" in dso:
            return cache_frame(ip, dso) if base.startswith("dyld_shared_cache") else "guest:" + base
        if s and s != "[unknown]":
            return "host:" + s
        if 0xff00000000 <= ip < 0x10000000000:
            return "xnu:[kext region]"
        return ("host:[%s]" % base) if base and base != "[unknown]" else None

    def flush():
        if comm is None:
            return
        fr = []
        for f in reversed(stack):
            if f and (not fr or fr[-1] != f):
                fr.append(f)
        kinds = {f.split(":", 1)[0] for f in fr}
        if comm.startswith("vcpu"):
            root = "vCPU threads"
        elif "guest" in kinds or comm.startswith("skas-spawn"):
            name = exe.get(pid)
            if name is None:
                ex = [f for f in fr if f.startswith("guest:") and "shared cache" not in f and f != "guest:dyld"
                      and not f.endswith(".dylib") and f[6:] not in cache_names]
                name = ex[0][6:] if ex else None
            st["prog_named" if name else "prog_unnamed"] += 1
            root = "Guest programs"
            fr = ["guest:program " + (name or "(name not in stack)")] + fr
        elif comm.startswith("perf"):
            return
        else:
            root = "Host threads"
            fr = ["host:thread " + comm] + fr
        out[";".join([root] + (fr or ["[no stack]"]))] += 1

    cache_names = set()
    for line in p.stdout:
        if "PERF_RECORD_MMAP" in line:
            m = RE_MMAP.search(line)
            if m:
                mp, addr, pg, prot, path = int(m.group(1)), int(m.group(2), 16), int(m.group(4), 16), m.group(5), m.group(6).strip()
                if "x" in prot and mp not in exe and is_exe(path):
                    exe[mp] = os.path.basename(path)
                if cache["slide"] is None and os.path.basename(path).startswith("dyld_shared_cache") and "x" in prot:
                    hp = host_path(path)
                    mainf = re.sub(r"\.\d+$", "", hp)
                    if cache["obj"] is None:
                        cache["obj"] = Cache(mainf)
                        cache_names.update(cache["obj"].nm if cache["obj"].ok else [])
                    u = cache["obj"].unslid(os.path.basename(hp), pg) if cache["obj"].ok else None
                    if u is not None:
                        cache["slide"] = addr - u
            continue
        if not line.strip():
            flush()
            comm, pid, stack = None, None, []
        elif line[0] not in " \t" or comm is None:
            parts = line.split()
            comm, stack = parts[0], []
            pid = int(parts[1].split("/")[0]) if len(parts) > 1 and "/" in parts[1] and parts[1].split("/")[0].isdigit() else None
        else:
            m = re.match(r"\s+([0-9a-f]+)\s+(.*?)\s*(\(.*\))?$", line)
            if m:
                stack.append(frame(int(m.group(1), 16), m.group(2), m.group(3) or ""))
    flush()
    if p.wait() or not out:
        sys.exit("flame: perf script failed or no samples in the window (rc %s)" % p.returncode)
    us = sum(out.values()) / HZ
    st_cpu = {k: n / HZ for k, n in out.items()}
    note = "%d samples at %d Hz over %.1f s of wall time." % (sum(out.values()), HZ, t1 - t0)
    pn, pu = st["prog_named"], st["prog_unnamed"]
    if pn + pu:
        note += " Guest program named for %.1f%% of guest samples (from the executable each stub mapped)." % (100.0 * pn / (pn + pu))
    cn, cu = st["cache_named"], st["cache_unnamed"]
    if cn + cu:
        note += " Shared cache frames split by dylib: %.1f%% named." % (100.0 * cn / (cn + cu))
    cj = os.path.join(d, "cpu-all.json")
    if os.path.exists(cj):
        c = json.load(open(cj))
        a0, a1 = c.get("t0_mono") or t0, c.get("t1_mono") or t1
        wall = max(c.get("wall_s") or (a1 - a0), 1e-9)
        frac = max(0.0, min(t1, a1) - max(t0, a0)) / wall
        lk = 0.0
        for k, v in (c.get("cpu") or {}).items():
            sv = v.get("sys_s", 0) * frac
            if sv <= 0:
                continue
            grp = ("guest threads (stubs)" if k.startswith("stubs") else "vCPU threads" if k.startswith("kernel:vcpu")
                   else "host thread " + k.split(":", 1)[-1])
            key = "Linux kernel (no stacks);linux:" + grp
            st_cpu[key] = st_cpu.get(key, 0) + sv
            lk += sv
        scaled = "" if frac > 0.999 else (" scaled to the window (%.0f%% of the %.0f s recording; the counters cover the "
                                          "whole recording, so this part is inferred)" % (100 * frac, wall))
        note += (" Linux kernel time has no stacks (perf --all-user); its box is %.1f CPU-s from the per-thread counters%s, "
                 "against %.1f CPU-s sampled in user mode." % (lk, scaled, us))
    return st_cpu, note


def tree(st, sb=None):
    """packed [name, value, children?, other?]; with sb (compare mode) value = max(a, b) and other = [a, b]"""
    root = ["all", 0.0, {}, [0.0, 0.0]]
    keys = set(st) | set(sb or {})
    for k in keys:
        a, b = st.get(k, 0.0), (sb or {}).get(k, 0.0)
        n = root
        n[3][0] += a; n[3][1] += b
        for f in k.split(";"):
            n = n[2].setdefault(f, [f, 0.0, {}, [0.0, 0.0]])
            n[3][0] += a; n[3][1] += b
    def setv(n):
        n[1] = max(n[3]) if sb is not None else n[3][0]
        for c in n[2].values():
            setv(c)
    setv(root)
    cut = root[1] * 0.0002                                  # frames under 0.02% are left out; their parent keeps the time

    def pack(n):
        ch = [pack(c) for c in sorted(n[2].values(), key=lambda c: -c[1]) if c[1] >= cut]
        r = [n[0], round(n[1], 4), ch]
        if sb is not None:
            r.append([round(n[3][0], 4), round(n[3][1], 4)])
        elif not ch:
            r.pop()
        return r
    return pack(root)


PAGE = r"""<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width"><title>@T@</title><style>
:root{color-scheme:light dark;--bg:#f9f9f9;--s:#fff;--ink:#191919;--ink2:#5c5c5c;--line:#767676;--guest:#257de0;--xnu:#f47230;--host:#00b894;--linux:#a77bca;--grp:#b5b5b5;--up:#d64545;--dn:#2f6fd6;--eq:#c9c9c9}
@media(prefers-color-scheme:dark){:root{--bg:#0b0b0b;--s:#191919;--ink:#efefef;--ink2:#a8a8a8;--line:#8a8a8a;--guest:#338ced;--xnu:#e76624;--host:#00a888;--linux:#9a6fc0;--grp:#8f8f8f;--up:#e05a5a;--dn:#4a85e8;--eq:#6f6f6f}}
body{margin:0;background:var(--bg);color:var(--ink);font:14px/1.45 system-ui,sans-serif}main{padding:16px 20px}h1{font-size:20px;margin:0 0 4px}h2{font-size:16px;margin:24px 0 8px}
p{margin:4px 0;color:var(--ink2);max-width:110ch}.bar{display:flex;flex-wrap:wrap;gap:12px;align-items:center;margin:12px 0}
input,.b{font:inherit;min-height:28px;border:1px solid var(--line);border-radius:4px;background:var(--s);color:var(--ink);padding:2px 8px}
.k{display:inline-flex;align-items:center;gap:6px}.k i{width:14px;height:14px;border-radius:3px}
#g{position:relative;background:var(--s);overflow:hidden}
.f{position:absolute;height:20px;box-sizing:border-box;border:1px solid var(--s);border-width:0 1px 1px 0;border-radius:3px;padding:0 4px;margin:0;font:12px/18px system-ui,sans-serif;color:#0b0b0b;text-align:left;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;cursor:pointer}
.f:focus-visible,input:focus-visible,.b:focus-visible{outline:3px solid var(--ink);outline-offset:-3px;z-index:2}
.dim{opacity:.25}#d{min-height:3em;margin:8px 0;color:var(--ink);overflow-wrap:anywhere}
table{border-collapse:collapse;font-variant-numeric:tabular-nums}th,td{text-align:right;padding:3px 12px;border-bottom:1px solid var(--grp)}th:last-child,td:last-child{text-align:left}
</style></head><body><main><h1>@T@</h1><p>Width is @U@. Each row was called by the row above it. Boxes run widest first, not in time order. Click a box to zoom in; arrow keys move between boxes.</p><p>@N@</p>
<div class="bar"><label>Search <input id="q" type="search" placeholder="function or program"></label><button class="b" id="r" type="button">Reset zoom</button><span id="m" role="status"></span></div>
<div class="bar" id="lg"></div>
<div id="d">Point at a box, or tab to it, for its numbers.</div><div id="g" role="group" aria-label="Flame graph; the table below has the largest entries as text"></div>
<h2 id="th"></h2><p id="tp"></p><table><thead><tr id="tr"></tr></thead><tbody id="t"></tbody></table></main>
<script>
const D=@D@,U=@UJ@,CMP=@C@,g=document.getElementById('g'),q=document.getElementById('q'),d=document.getElementById('d'),m=document.getElementById('m');
(function link(n,p){n.p=p;n.dep=p?p.dep+1:0;(n[2]||[]).forEach(c=>link(c,n))})(D,null);let z=D,pos=[];
const val=v=>v.toFixed(Math.abs(v)<10?2:1)+' '+U,pc=v=>(100*v/D[1]).toFixed(1)+'%',hit=n=>q.value&&n[0].toLowerCase().includes(q.value.toLowerCase());
const kind=s=>s.startsWith('guest:')||s=='Guest programs'?'guest':s.startsWith('xnu:')?'xnu':s.startsWith('host:')?'host':s.startsWith('linux:')||s.startsWith('Linux kernel')?'linux':'grp';
const col=n=>{if(!CMP)return'var(--'+kind(n[0])+')';const a=n[3][0],b=n[3][1],r=(b-a)/Math.max(a,b,1e-9);if(Math.abs(r)<0.05)return'var(--eq)';const t=Math.min(1,Math.abs(r));return'color-mix(in srgb,var(--'+(r>0?'up':'dn')+') '+Math.round(35+65*t)+'%,var(--eq))'};
const lg=document.getElementById('lg');(CMP?[['up','B larger than A'],['eq','within 5%'],['dn','B smaller than A']]:[['guest','Guest program (guest:)'],['xnu','XNU kernel (xnu:)'],['host','Host program (host:)'],['linux','Linux kernel, no stacks (linux:)'],['grp','Group']]).forEach(([c,t])=>{const s=document.createElement('span');s.className='k';const i=document.createElement('i');i.style.background='var(--'+c+')';s.append(i,t);lg.append(s)});
function show(n){const c=[];for(let x=n;x;x=x.p)c.unshift(x[0]);const s=n[1]-(n[2]||[]).reduce((a,b)=>a+b[1],0);d.textContent=n[0]+(CMP?' — A '+val(n[3][0])+', B '+val(n[3][1])+', change '+val(n[3][1]-n[3][0]):' — total '+val(n[1])+' ('+pc(n[1])+'), self '+val(s))+'. Path: '+c.join(' > ')}
function draw(){const W=g.clientWidth;g.textContent='';pos=[];let max=0;const anc=[];for(let x=z.p;x;x=x.p)anc.unshift(x);
const put=(n,x,w,y)=>{if(w<1.5)return;const e=document.createElement('button');e.type='button';e.className='f'+(q.value&&!hit(n)?' dim':'');e.style.cssText='left:'+x+'px;width:'+w+'px;top:'+y*21+'px;background:'+col(n);e.textContent=w>24?n[0]:'';e.setAttribute('aria-label',n[0]+', '+(CMP?'A '+val(n[3][0])+', B '+val(n[3][1]):val(n[1])+', '+pc(n[1])));e.tabIndex=n===z?0:-1;e.onmouseenter=e.onfocus=()=>show(n);e.onclick=()=>{z=n;draw();const f=pos.find(o=>o.n===n);f&&f.e.focus()};pos.push({n,e,y,x,w});e.onkeydown=k=>nav(k,n);g.append(e);max=Math.max(max,y)};
anc.forEach((n,i)=>put(n,0,W,i));(function rec(n,x,w,y){put(n,x,w,y);if(w<1.5)return;let cx=x;(n[2]||[]).forEach(c=>{const cw=w*c[1]/n[1];rec(c,cx,cw,y+1);cx+=cw})})(z,0,W,anc.length);g.style.height=(max+1)*21+'px'}
function nav(k,n){let t;const s=n.p?n.p[2]:[n],i=s.indexOf(n);if(k.key=='ArrowUp')t=n.p;else if(k.key=='ArrowDown')t=(n[2]||[])[0];else if(k.key=='ArrowLeft')t=s[i-1];else if(k.key=='ArrowRight')t=s[i+1];else if(k.key=='Escape'){z=D;draw();return}else return;k.preventDefault();const o=t&&pos.find(o=>o.n===t);o&&o.e.focus()}
function search(){draw();if(!q.value){m.textContent='';return}let t=0;(function w(n){if(hit(n)){t+=n[1];return}(n[2]||[]).forEach(w)})(D);m.textContent='Matches: '+val(t)+', '+pc(t)+' of the total'}
let tm;q.oninput=()=>{clearTimeout(tm);tm=setTimeout(search,150)};document.getElementById('r').onclick=()=>{z=D;draw()};onresize=draw;
const row=xs=>{const r=document.createElement('tr');xs.forEach(x=>{const c=document.createElement('td');c.textContent=x;r.append(c)});document.getElementById('t').append(r)};
const hd=xs=>xs.forEach(x=>{const c=document.createElement('th');c.scope='col';c.textContent=x;document.getElementById('tr').append(c)});
if(CMP){document.getElementById('th').textContent='Largest changes';document.getElementById('tp').textContent='Self time per name in A and in B (time in the function itself, summed over every place it appears). Top 60 by size of the change.';hd(['A self','B self','Change','Change %','Function']);
const SA={},SB={};(function w(n){const ca=(n[2]||[]).reduce((a,b)=>a+b[3][0],0),cb=(n[2]||[]).reduce((a,b)=>a+b[3][1],0);SA[n[0]]=(SA[n[0]]||0)+n[3][0]-ca;SB[n[0]]=(SB[n[0]]||0)+n[3][1]-cb;(n[2]||[]).forEach(w)})(D);
Object.keys(SA).sort((a,b)=>Math.abs(SB[b]-SA[b])-Math.abs(SB[a]-SA[a])).slice(0,60).forEach(k=>row([val(SA[k]),val(SB[k]),val(SB[k]-SA[k]),SA[k]>0?(100*(SB[k]-SA[k])/SA[k]).toFixed(0)+'%':'new',k]))}
else{document.getElementById('th').textContent='Where the time is spent';document.getElementById('tp').textContent='Self is time in the function itself; total includes everything it called. Top 60 by self.';hd(['Self','Self %','Total','Function']);
const S={},T={};(function w(n,on){const c=(n[2]||[]).reduce((a,b)=>a+b[1],0);S[n[0]]=(S[n[0]]||0)+n[1]-c;const nw=!on.has(n[0]);if(nw){T[n[0]]=(T[n[0]]||0)+n[1];on.add(n[0])}(n[2]||[]).forEach(c=>w(c,on));if(nw)on.delete(n[0])})(D,new Set());
Object.keys(S).sort((a,b)=>S[b]-S[a]).slice(0,60).forEach(k=>row([val(S[k]),pc(S[k]),val(T[k]),k]))}
draw();
</script></body></html>"""


def folded(path):
    st = {}
    for l in open(path):
        k, _, v = l.rstrip("\n").rpartition(" ")
        if k:
            st[k] = st.get(k, 0) + float(v)
    return st


def main():
    a = sys.argv[1:]
    sb = None
    if len(a) >= 5 and a[0] == "--compare":
        st, sb, unit, out = folded(a[1]), folded(a[2]), a[3], a[4]
        title = a[5] if len(a) > 5 else "%s vs %s" % (os.path.basename(a[1]), os.path.basename(a[2]))
        width = unit + ", the larger of A (%s, %.1f) and B (%s, %.1f)" % (os.path.basename(a[1]), sum(st.values()),
                                                                        os.path.basename(a[2]), sum(sb.values()))
        note = "Red: B uses more than A; blue: B uses less; grey: within 5%. Each box is as wide as the larger of the two."
        if len(a) > 6:                              # NOTE: text, or @FILE with the text
            note += " " + (open(a[6][1:]).read().strip() if a[6].startswith("@") else a[6])
    elif len(a) >= 4 and a[0] == "--folded":
        st, unit, out, title = folded(a[1]), a[2], a[3], a[4] if len(a) > 4 else os.path.basename(a[1])
        note, width = "", unit
    elif len(a) >= 4:
        st, note = from_perf(a[0], float(a[1]), float(a[2]))
        unit, out, title = "CPU-s", a[3], a[4] if len(a) > 4 else os.path.basename(a[0])
        width = "CPU time (user mode sampled; Linux kernel from counters)"
        if len(a) > 5:                              # NOTE: text, or @FILE with the text
            note += " " + (open(a[5][1:]).read().strip() if a[5].startswith("@") else a[5])
    else:
        sys.exit(__doc__)
    if not sum(st.values()) and not (sb and sum(sb.values())):
        sys.exit("flame: nothing to draw")
    js = lambda o: json.dumps(o, ensure_ascii=False, separators=(",", ":")).replace("<", "\\u003c")
    page = re.sub(r"@(T|U|N|D|UJ|C)@", lambda m: {"T": html.escape(title), "U": html.escape(width), "N": html.escape(note),
                                                  "D": js(tree(st, sb)), "UJ": js(unit), "C": js(sb is not None)}[m.group(1)], PAGE)
    fd = os.open(out + ".tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(page)
    os.replace(out + ".tmp", out)
    if sb is None:
        with os.fdopen(os.open(out + ".folded.tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
            f.writelines("%s %.4f\n" % kv for kv in sorted(st.items(), key=lambda kv: -kv[1]))
        os.replace(out + ".folded.tmp", out + ".folded")
    tot = sum(st.values()) if sb is None else sum(sb.values())
    print("flame: %s (%.1f %s, %d stacks). %s" % (out, tot, unit, len(st), note))


if __name__ == "__main__":
    main()
