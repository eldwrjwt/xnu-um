#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""x86_kextscan.py: control-flow-following scan of x86_64 kexts (BootKernelExtensions.kc entries or
MH_KEXT_BUNDLE files), complementing tools/kc/kcinventory.py.

kcinventory sweeps each function linearly; x86_64 KC entries carry no LC_FUNCTION_STARTS and no
LC_DATA_IN_CODE, so inline jump tables / constants decode as one-byte cli/sti/in/out/hlt. This tool
disassembles by recursive descent from every defined code symbol (following direct branches, resolving
clang's `lea r,[rip+T]; movsxd x,[r+i*4]; add x,r; jmp x` jump tables), so it counts only reachable
instructions. It also masks capstone's sign-extended branch immediates to 64 bits before attributing
direct references (kcinventory's x86 direct_xrefs column is 'None' for that reason).

usage:
  x86_kextscan.py kc KC.kc --json OUT.json [--only REGEX] [--base BOOTKC.kc]
  x86_kextscan.py bundles ROOT --json OUT.json      (every */Contents/MacOS/* kext binary under ROOT)
  x86_kextscan.py fixups KC.kc --json OUT.json [--base BOOTKC.kc]   (chained-fixup targets by entry)
Output is derived text/JSON only (names, counts, addresses); no code bytes.
"""
import argparse, bisect, collections, json, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "kc"))
import kclib  # noqa: E402
import scan_x86_64 as sx  # noqa: E402
import capstone  # noqa: E402
from capstone import x86_const as X  # noqa: E402

M64 = (1 << 64) - 1
TERM = {"ret", "retf", "retfq", "jmp", "ud2", "ud1", "int3", "iretq", "iretd", "sysret", "sysretq", "hlt"}
# calls that do not return (clang emits no code after them; the next bytes belong to another function or data)
NORETURN = re.compile(r"panic|stack_chk_fail|abort|assert_rtn|os_crash|cxa_throw|terminate|Unwind_Resume|"
                      r"kalloc_.*_fail|__fatal|_fatal_|ptrauth_fail|os_log_fault_noreturn")
RELOC = {0: "UNSIGNED", 1: "SIGNED", 2: "BRANCH", 3: "GOT_LOAD", 4: "GOT", 5: "SUBTRACTOR", 6: "SIGNED_1",
         7: "SIGNED_2", 8: "SIGNED_4", 9: "TLV"}


class Code:  # code sections of one image
    def __init__(self, data, img):
        self.data = data
        self.secs = [(s.addr, s.addr + s.size, s.offset) for s in img.code_sections()]

    def off(self, a):
        for lo, hi, fo in self.secs:
            if lo <= a < hi:
                return fo + (a - lo), hi
        return None, None

    def contains(self, a):
        return any(lo <= a < hi for lo, hi, _ in self.secs)


def scan_image(data, img, md, sym_sorted, entry_of=None, ksyms=None, read_any=None):
    """Recursive descent over one image. Returns dict of findings.
    entry_of(addr) -> entry id or None (KC only); ksyms: (addrs, names) of the kernel (KC only)
    read_any(addr, n) -> bytes at vmaddr (for jump tables outside code sections), may return None."""
    code = Code(data, img)
    starts = sorted({v for _, v in img.defined_symbols() if code.contains(v)} |
                    {lo for lo, _, _ in code.secs})
    seen = set()
    covered = 0
    priv = collections.Counter()
    priv_sites = collections.defaultdict(list)
    priv_funcs = collections.defaultdict(set)
    xref = collections.Counter()          # target entry -> count (direct rel32 + rip-relative)
    kcalls = collections.Counter()        # kernel symbol -> count (direct call/jmp)
    kdata = collections.Counter()         # kernel symbol -> rip-relative data refs
    gs = 0
    jt = 0
    ud1 = 0
    jt_unbounded = 0
    noret = 0
    abs_imm = collections.Counter()
    sa = [a for a, _ in sym_sorted]

    symat = {a: n for a, n in sym_sorted}

    def fname(a):
        i = bisect.bisect_right(sa, a) - 1
        return sym_sorted[i][1] if i >= 0 else None

    def ksym(t):
        if not ksyms:
            return None
        i = bisect.bisect_right(ksyms[0], t) - 1
        return ksyms[1][i] if i >= 0 and t == ksyms[0][i] else (ksyms[1][i] + "+?" if i >= 0 else "?")

    work = list(reversed(starts))
    while work:
        a = work.pop()
        if a in seen:
            continue
        fo, hi = code.off(a)
        if fo is None:
            continue
        prev = []
        pos = a
        while pos < hi and pos not in seen:
            buf = bytes(data[code.off(pos)[0]:code.off(pos)[0] + min(16 * 64, hi - pos)])
            stop = False
            n_dec = 0
            for ins in md.disasm(buf, pos):
                n_dec += 1
                if ins.address in seen:
                    stop = True
                    break
                seen.add(ins.address)
                covered += ins.size
                m = ins.mnemonic
                if m == "ud1":
                    # LLVM trap `ud1l disp(%eax),%eax` (67 0f b9 /r): capstone 5.0.7 decodes it as 3 bytes,
                    # ignoring the ModRM/disp, which misaligns everything after it. Count it as a trap
                    # (noreturn, like ud2) and stop this path.
                    ud1 += 1
                    stop = True
                    break
                r = sx.classify(md, ins)
                if r:
                    kind, name, el0, grp = r
                    if kind == "percpu":
                        gs += 1
                    if name not in ("int3", "ud2"):
                        key = (name, el0, grp)
                        priv[key] += 1
                        if len(priv_sites[key]) < 6:
                            priv_sites[key].append("0x%x" % ins.address)
                        f = fname(ins.address)
                        if f:
                            priv_funcs[key].add(f)
                tgt = None
                ops = ins.operands
                if (m in ("call", "jmp") or (m.startswith("j") and m != "jmp")) and len(ops) == 1 and \
                        ops[0].type == X.X86_OP_IMM:
                    tgt = ops[0].imm & M64
                    tname = None
                    if code.contains(tgt):
                        work.append(tgt)
                        tname = symat.get(tgt)
                    elif entry_of:
                        te = entry_of(tgt)
                        xref[te] += 1
                        if te == "com.apple.kernel":
                            tname = ksym(tgt)
                            kcalls[tname] += 1
                    else:
                        xref["(unresolved: relocated at link time)"] += 1
                    if m == "call" and tname and NORETURN.search(tname):
                        noret += 1
                        stop = True
                        break
                for op in ops:
                    if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
                        t = (ins.address + ins.size + op.mem.disp) & M64
                        if entry_of and not code.contains(t):
                            te = entry_of(t)
                            if te != img.entry_id:
                                xref[te] += 1
                                if te == "com.apple.kernel":
                                    kdata[ksym(t)] += 1
                    elif op.type == X.X86_OP_IMM and op.size == 8 and ins.size >= 10:
                        v = op.imm & M64
                        if entry_of and entry_of(v):
                            abs_imm[entry_of(v)] += 1
                # jump table: jmp reg after movsxd [base+idx*4] with base from lea [rip+T]
                if m == "jmp" and len(ops) == 1 and ops[0].type == X.X86_OP_REG:
                    tbl = None
                    for p in reversed(prev[-8:]):
                        if p.mnemonic == "lea" and "rip" in p.op_str:
                            o2 = p.operands[1]
                            tbl = (p.address + p.size + o2.mem.disp) & M64
                            break
                    bound = None
                    if tbl is not None:
                        # clang guards a jump table with `cmp idx, N` + `ja default` (N+1 entries) or `jae`
                        # (N entries); without a recognised guard the table is not followed (counted).
                        for j in range(len(prev) - 1, max(len(prev) - 12, 0) - 1, -1):
                            pj = prev[j]
                            if pj.mnemonic in ("ja", "jae") and j > 0:
                                c = prev[j - 1]
                                if c.mnemonic == "cmp" and len(c.operands) == 2 and \
                                        c.operands[1].type == X.X86_OP_IMM:
                                    bound = (c.operands[1].imm & 0xffffffff) + (1 if pj.mnemonic == "ja" else 0)
                                break
                    if tbl is not None and bound is not None and 0 < bound <= 4096:
                        for k in range(bound):
                            b = read_any(tbl + 4 * k, 4) if read_any else None
                            if not b or len(b) < 4:
                                break
                            t = (tbl + struct.unpack("<i", b)[0]) & M64
                            if code.contains(t):
                                work.append(t)
                        jt += 1
                    elif tbl is not None:
                        jt_unbounded += 1
                prev.append(ins)
                if len(prev) > 16:
                    prev = prev[-16:]
                pos = ins.address + ins.size
                if m in TERM:
                    stop = True
                    break
            if stop or n_dec == 0:
                break
    total = sum(hi - lo for lo, hi, _ in code.secs)
    return dict(code_bytes=total, decoded_bytes=covered, jump_tables=jt, jump_tables_unbounded=jt_unbounded, ud1_traps=ud1, noreturn_calls=noret,
                priv=[dict(op=k[0], el0=k[1], group=k[2], count=c, sites=priv_sites[k],
                           functions=sorted(priv_funcs[k])[:10]) for k, c in priv.most_common()],
                gs_accesses=gs, xrefs=dict(xref), kernel_calls=dict(kcalls), kernel_data_refs=dict(kdata),
                abs_imm64=dict(abs_imm))


def kc_main(a):
    kc = kclib.KernelCache(a.input)
    md = sx.make_md()
    iv = []
    base = kclib.KernelCache(a.base) if a.base else None   # SystemKC entries link against the BootKC
    for e in kc.entries + (base.entries if base else []):
        for s in e.segments:
            if s.name != "__LINKEDIT" and s.vmsize:
                iv.append((s.vmaddr, s.vmaddr + s.vmsize, e.entry_id))
    iv.sort()
    ivs = [x[0] for x in iv]

    def entry_of(t):
        i = bisect.bisect_right(ivs, t) - 1
        return iv[i][2] if i >= 0 and t < iv[i][1] else None
    segs = []
    for s in kc.top.segments:
        if s.filesize:
            segs.append((s.vmaddr, s.vmaddr + s.filesize, s.fileoff))

    def read_any(addr, n):
        for lo, hi, fo in segs:
            if lo <= addr and addr + n <= hi:
                return bytes(kc.data[fo + addr - lo:fo + addr - lo + n])
        return None
    k = (kc.by_id.get("com.apple.kernel") or base.by_id["com.apple.kernel"])
    kd = sorted((v, n) for n, v in k.defined_symbols())
    ksyms = ([x[0] for x in kd], [x[1] for x in kd])
    out = {"input": os.path.abspath(a.input), "entries": {}}
    for e in kc.entries:
        if e.entry_id == "com.apple.kernel" or (a.only and not re.search(a.only, e.entry_id)):
            continue
        ss = sorted((v, n) for n, v in e.defined_symbols())
        r = scan_image(kc.data, e, md, ss, entry_of, ksyms, read_any)
        r["undefined"] = e.undefined_symbols()
        r["got_entries"] = (e.dysymtab or {}).get("nindirectsyms", 0)
        out["entries"][e.entry_id] = r
        print("%-66s code=%7d decoded=%7d jt=%4d priv=%d" % (e.entry_id, r["code_bytes"], r["decoded_bytes"],
              r["jump_tables"], sum(p["count"] for p in r["priv"] if p["el0"] == "trap")), file=sys.stderr)
    json.dump(out, open(a.json, "w"), indent=1)


def fixups_main(a):
    """Classify every chained fixup (DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE: target:30 = vm offset from the
    collection base, cacheLevel:2, ..., next:12) by the entry holding it and the entry it points to; for
    pointers into com.apple.kernel, check that the target is a defined kernel symbol."""
    sys.path.insert(0, os.path.join(HERE, "..", "kc"))
    import kcinventory
    kc = kclib.KernelCache(a.input)
    base = kclib.KernelCache(a.base) if a.base else None
    segs, fx = kcinventory.chained_fixups(kc.top, kc.data)
    for e in kc.entries:   # pageable/aux KCs carry one LC_DYLD_CHAINED_FIXUPS per entry
        if e.chained_fixups and e.chained_fixups != kc.top.chained_fixups:
            fx += kcinventory.chained_fixups(e, kc.data)[1]
    vmbase = min(s.vmaddr for s in kc.top.segments if s.vmsize and s.name != "__PAGEZERO")
    bbase = min(s.vmaddr for s in base.top.segments if s.vmsize and s.name != "__PAGEZERO") if base else None
    fiv = sorted((s.fileoff, s.fileoff + s.filesize, e.entry_id) for e in kc.entries for s in e.segments
                 if s.name != "__LINKEDIT" and s.filesize)
    viv = sorted((s.vmaddr, s.vmaddr + s.vmsize, e.entry_id) for e in kc.entries + (base.entries if base else [])
                 for s in e.segments if s.name != "__LINKEDIT" and s.vmsize)
    if base:  # own entries and the base KC's entries are both 0-based in a pageable KC: keep them apart
        viv = sorted((s.vmaddr, s.vmaddr + s.vmsize, e.entry_id) for e in kc.entries for s in e.segments
                     if s.name != "__LINKEDIT" and s.vmsize)
        bviv = sorted((s.vmaddr, s.vmaddr + s.vmsize, e.entry_id) for e in base.entries for s in e.segments
                      if s.name != "__LINKEDIT" and s.vmsize)
        bvs = [x[0] for x in bviv]
    fs, vs = [x[0] for x in fiv], [x[0] for x in viv]

    def find(iv, st, x):
        i = bisect.bisect_right(st, x) - 1
        return iv[i][2] if i >= 0 and x < iv[i][1] else None
    k = kc.by_id.get("com.apple.kernel") or base.by_id["com.apple.kernel"]
    ksym = {v: n for n, v in k.defined_symbols()}
    out = collections.Counter()
    per = collections.defaultdict(collections.Counter)
    off_sym = collections.Counter()
    levels = collections.Counter()
    for loc, auth in fx:
        v = struct.unpack_from("<Q", kc.data, loc)[0]
        lvl = (v >> 30) & 3
        levels[lvl] += 1
        # cacheLevel indexes the loaded collections: 0 = boot (primary), 1 = system (pageable), 2 = aux
        tgt = (v & 0x3FFFFFFF) + (vmbase if not base else (bbase if lvl == 0 else vmbase))
        src = find(fiv, fs, loc)
        dst = find(bviv, bvs, tgt) if base and lvl == 0 else find(viv, vs, tgt)
        cls = "self" if dst == src else ("kernel" if dst == "com.apple.kernel" else ("other" if dst else "none"))
        out[cls] += 1
        per[src][cls] += 1
        if cls == "kernel" and src != "com.apple.kernel":
            if tgt in ksym:
                off_sym["kernel symbol start"] += 1
            else:
                off_sym["kernel, not at a symbol"] += 1
    res = {"fixups": len(fx), "cache_levels": dict(levels), "by_target": dict(out), "kext_to_kernel": dict(off_sym),
           "per_entry": {e: dict(c) for e, c in per.items()}}
    json.dump(res, open(a.json, "w"), indent=1)
    print(json.dumps({k2: v2 for k2, v2 in res.items() if k2 != "per_entry"}))


def fat_slices(d):
    m = struct.unpack_from(">I", d, 0)[0]
    if m in (0xCAFEBABE, 0xCAFEBABF):
        n = struct.unpack_from(">I", d, 4)[0]
        res = []
        for i in range(n):
            if m == 0xCAFEBABE:
                ct, cs, off, size, al = struct.unpack_from(">IIIII", d, 8 + 20 * i)
            else:
                ct, cs, off, size, al, _ = struct.unpack_from(">IIQQII", d, 8 + 32 * i)
            res.append((ct, cs, off))
        return res
    if struct.unpack_from("<I", d, 0)[0] == 0xFEEDFACF:
        return [(struct.unpack_from("<I", d, 4)[0], struct.unpack_from("<I", d, 8)[0], 0)]
    return []


def relocs_of(d, img):
    """Return Counter of (where, type, extern, pcrel, length) for classic relocations."""
    c = collections.Counter()
    base = img.off
    o = base + 32
    chained = False
    for _ in range(img.ncmds):
        cmd, sz = struct.unpack_from("<II", d, o)
        if cmd == 0x80000034:
            chained = True
        if cmd == kclib.LC_SEGMENT_64:
            nsect = struct.unpack_from("<I", d, o + 64)[0]
            for s in range(nsect):
                so = o + 72 + 80 * s
                reloff, nreloc = struct.unpack_from("<II", d, so + 56)
                for k in range(nreloc):
                    addr, info = struct.unpack_from("<iI", d, base + reloff + 8 * k)
                    c[("section", RELOC.get(info >> 28, info >> 28), (info >> 27) & 1, (info >> 24) & 1,
                       (info >> 25) & 3)] += 1
        o += sz
    if img.dysymtab:
        v = None
        o = base + 32
        for _ in range(img.ncmds):
            cmd, sz = struct.unpack_from("<II", d, o)
            if cmd == 0xB:
                v = struct.unpack_from("<18I", d, o + 8)
            o += sz
        extreloff, nextrel, locreloff, nlocrel = v[14], v[15], v[16], v[17]
        for nm, off, n in (("extrel", extreloff, nextrel), ("locrel", locreloff, nlocrel)):
            for k in range(n):
                addr, info = struct.unpack_from("<iI", d, base + off + 8 * k)
                c[(nm, RELOC.get(info >> 28, info >> 28), (info >> 27) & 1, (info >> 24) & 1,
                   (info >> 25) & 3)] += 1
    return c, chained


def bundles_main(a):
    md = sx.make_md()
    out = {"root": os.path.abspath(a.input), "bundles": {}}
    for dp, dn, fn in os.walk(a.input):
        if not dp.endswith("/Contents/MacOS") or ".kext/" not in dp + "/":
            continue
        for f in fn:
            p = os.path.join(dp, f)
            if os.path.islink(p) or not os.path.isfile(p):
                continue
            d = open(p, "rb").read()
            if len(d) < 32:
                continue
            sl = fat_slices(d)
            archs = []
            rec = {"archs": archs}
            for ct, cs, off in sl:
                archs.append({0x01000007: "x86_64", 0x0100000C: "arm64e" if (cs & 0xFF) == 2 else "arm64"}
                             .get(ct, hex(ct)))
                if ct != 0x01000007:
                    continue
                img = kclib.Image(d, off)
                rec["filetype"] = img.filetype
                rc, chained = relocs_of(d, img)
                rec["relocs"] = {"%s:%s:ext=%d:pcrel=%d:len=%d" % k: v for k, v in sorted(rc.items())}
                rec["chained_fixups"] = chained
                rec["undefined"] = img.undefined_symbols()
                # code addresses in a bundle are file-relative to the slice: rebase data view
                sub = d[off:]
                img2 = kclib.Image(sub, 0)
                ss = sorted((v, n) for n, v in img2.defined_symbols())

                def read_any(addr, n, _img=img2, _d=sub):
                    for s in _img.segments:
                        if s.filesize and s.vmaddr <= addr and addr + n <= s.vmaddr + s.filesize:
                            return bytes(_d[s.fileoff + addr - s.vmaddr:s.fileoff + addr - s.vmaddr + n])
                    return None
                r = scan_image(sub, img2, md, ss, None, None, read_any)
                rec.update({k: r[k] for k in ("code_bytes", "decoded_bytes", "jump_tables", "jump_tables_unbounded",
                                          "ud1_traps", "noreturn_calls", "priv", "gs_accesses")})
            rel = os.path.relpath(p, a.input)
            out["bundles"][rel] = rec
    json.dump(out, open(a.json, "w"), indent=1)
    print("bundles: %d" % len(out["bundles"]), file=sys.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=("kc", "bundles", "fixups"))
    ap.add_argument("input")
    ap.add_argument("--json", required=True)
    ap.add_argument("--only")
    ap.add_argument("--base", help="kc mode: the BootKC a SystemKC/AuxKC links against (for xrefs)")
    a = ap.parse_args()
    {"kc": kc_main, "bundles": bundles_main, "fixups": fixups_main}[a.mode](a)


if __name__ == "__main__":
    main()
