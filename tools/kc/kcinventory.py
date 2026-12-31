#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""kcinventory: text inventory of a kernel collection (MH_FILESET kernelcache / BootKernelExtensions.kc)
or of a single Mach-O (kernel, kext, test object), for arm64/arm64e and x86_64.

Reports, per fileset entry: bundle id/version, sizes, OSBundleLibraries, IOKit personality
providers, imported (undefined) symbols and who provides them (kernel / other kext / nobody),
whether kernel-provided imports are in the open-source XNU KPI export lists and source tree, chained
fixup counts, and a scan of privileged / non-EL0 / non-CPL3 instructions classified by register.

Input is opened read-only; output is derived text only (no code bytes are emitted).

usage: kcinventory.py KC [--xnu XNU_SRC] [--md OUT.md] [--json OUT.json] [--focus REGEX] [--sites N]
"""
import argparse
import bisect
import collections
import json
import os
import re
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kclib  # noqa: E402

CPU_TYPE_ARM64 = 0x0100000C
CPU_TYPE_X86_64 = 0x01000007

PTR_FORMATS = {1: "ARM64E", 2: "64", 3: "32", 4: "32_CACHE", 5: "32_FIRMWARE", 6: "64_OFFSET",
               7: "ARM64E_KERNEL", 8: "64_KERNEL_CACHE", 9: "ARM64E_USERLAND", 10: "ARM64E_FIRMWARE",
               11: "X86_64_KERNEL_CACHE", 12: "ARM64E_USERLAND24", 13: "ARM64E_SHARED_CACHE",
               14: "ARM64E_SEGMENTED"}

FOCUS_IDS = [
    "kernel", "kec.", "security.", "kext.CoreTrust", "kext.AppleMatch", "kext.triggers",
    "driver.AppleMobileFileIntegrity", "driver.AppleSystemPolicy", "driver.AppleCredentialManager",
    "driver.AppleKeyStore", "driver.AppleSEPKeyStore", "driver.AppleFDEKeyStore", "driver.AppleEffaceableStorage",
    "driver.FairPlayIOKit", "driver.AppleImage4", "driver.DiskImages", "driver.AppleDiskImages2",
    "driver.AppleARMPlatform", "driver.ApplePMGR", "driver.AppleSMC", "driver.AppleSEPManager",
    "driver.IOSlaveProcessor", "driver.AppleACPIPlatform", "driver.AppleIntelCPUPowerManagement",
    "driver.AppleRTC", "driver.AppleAPIC", "driver.AppleHPET", "driver.AppleSMBIOS", "driver.AppleEFIRuntime",
    "driver.AppleEFINVRAM", "driver.AppleKeyStore", "driver.AppleMobileApNonce", "driver.driverkit.serial",
    "filesystems.apfs", "filesystems.hfs", "filesystems.lifs", "filesystems.bindfs", "filesystems.nullfs",
    "iokit.IOSurface", "iokit.IOGPUFamily", "iokit.IOHIDFamily", "iokit.IOGraphicsFamily",
    "iokit.IOAcceleratorFamily2", "iokit.IOMobileGraphicsFamily", "iokit.IOStorageFamily",
    "iokit.IOCryptoAcceleratorFamily", "iokit.IOPlatformPluginFamily", "iokit.IOAccessoryManager",
    "iokit.EndpointSecurity", "iokit.IOTimeSyncFamily", "iokit.IONetworkingFamily", "iokit.IOReportFamily",
    "iokit.IOAVFamily", "iokit.IOUserEthernet", "iokit.IOPCIFamily", "iokit.IOSkywalkFamily",
    "iokit.CoreAnalyticsFamily", "AppleFSCompression.",
]
DEFAULT_FOCUS = r"^com\.apple\.(" + "|".join(re.escape(x) for x in FOCUS_IDS) + ")"


# ---------------------------------------------------------------- symbols / source index
def build_source_identifiers(xnu_root):
    ids = set()
    rx = re.compile(r"[A-Za-z_][A-Za-z0-9_]{2,}")
    for top in ("osfmk", "bsd", "iokit", "libkern", "libsa", "pexpert", "security", "san", "EXTERNAL_HEADERS"):
        for dp, dn, fn in os.walk(os.path.join(xnu_root, top)):
            for f in fn:
                if f.endswith((".c", ".h", ".cpp", ".s", ".S", ".hpp", ".iig", ".defs", ".exports", ".modulemap")):
                    try:
                        with open(os.path.join(dp, f), errors="replace") as fh:
                            ids.update(rx.findall(fh.read()))
                    except OSError:
                        pass
    return ids


def demangle_many(names):
    if not names:
        return {}
    for tool in ("llvm-cxxfilt-19", "llvm-cxxfilt", "c++filt"):
        try:
            p = subprocess.run([tool, "-_"], input="\n".join(names), capture_output=True, text=True, check=True)
            out = p.stdout.split("\n")
            return {n: (out[i] if i < len(out) else n) for i, n in enumerate(names)}
        except (OSError, subprocess.CalledProcessError):
            continue
    return {n: n for n in names}


def in_source(sym, dem, ids):
    if sym.startswith("__Z"):
        d = dem.get(sym, sym)
        base = d.split("(")[0]
        parts = [p for p in re.split(r"::|\s", base) if p]
        if not parts:
            return False
        last = parts[-1].lstrip("~")
        cls = parts[-2] if len(parts) >= 2 else None
        if last.startswith("operator") or "vtable" in d or "typeinfo" in d or "guard variable" in d:
            last = None
        ok = True
        if cls and re.match(r"^[A-Za-z_]\w*$", cls):
            ok = cls in ids
        if last and re.match(r"^[A-Za-z_]\w*$", last):
            ok = ok and last in ids
        if "vtable for" in d or "metaclass" in d.lower():
            nm = d.split()[-1].split("::")[0]
            return nm in ids
        return ok
    s = sym[1:] if sym.startswith("_") else sym
    return s in ids


# ---------------------------------------------------------------- chained fixups
def chained_fixups(kc_img, data):
    """Return (list of per-segment dicts, iterator of fixup file offsets with auth flag)."""
    if not kc_img.chained_fixups:
        return [], []
    off, size = kc_img.chained_fixups
    (ver, starts_off, imports_off, symbols_off, nimports, imp_fmt, sym_fmt) = struct.unpack_from("<IIIIIII", data, off)
    si = off + starts_off
    seg_count = struct.unpack_from("<I", data, si)[0]
    segs, fixups = [], []
    base_seg = kc_img.segments[0]
    for i in range(seg_count):
        so = struct.unpack_from("<I", data, si + 4 + 4 * i)[0]
        if not so:
            continue
        p = si + so
        ssize, page_size, pfmt, seg_offset, max_valid, page_count = struct.unpack_from("<IHHQIH", data, p)
        page_starts = struct.unpack_from("<%dH" % page_count, data, p + 22)
        seg = kc_img.segments[i] if i < len(kc_img.segments) else None
        stride = {1: 8, 9: 8, 12: 8, 11: 1}.get(pfmt, 4)
        n = nauth = 0
        # file offset of the segment start: map vm offset -> file offset via the segment
        seg_fileoff = seg.fileoff if seg else seg_offset
        for pg, ps in enumerate(page_starts):
            if ps == 0xFFFF:
                continue
            if ps & 0x8000:  # DYLD_CHAINED_PTR_START_MULTI (32-bit formats only)
                continue
            loc = seg_fileoff + pg * page_size + ps
            while True:
                v = struct.unpack_from("<Q", data, loc)[0]
                if pfmt in (8, 11):
                    nxt = (v >> 51) & 0xFFF
                    auth = (v >> 63) & 1
                elif pfmt in (1, 7, 9, 12):
                    nxt = (v >> 51) & 0x7FF
                    auth = (v >> 63) & 1
                else:
                    nxt = (v >> 51) & 0xFFF
                    auth = 0
                n += 1
                nauth += auth
                fixups.append((loc, auth))
                if not nxt:
                    break
                loc += nxt * stride
        segs.append(dict(segment=seg.name if seg else str(i), pointer_format=PTR_FORMATS.get(pfmt, str(pfmt)),
                         page_size=page_size, pages=page_count, fixups=n, auth=nauth))
    return segs, fixups


# ---------------------------------------------------------------- privileged scan
class SymIndex:
    def __init__(self, syms):
        syms = sorted((v, n) for n, v in syms)
        self.addrs = [a for a, _ in syms]
        self.names = [n for _, n in syms]

    def lookup(self, addr):
        i = bisect.bisect_right(self.addrs, addr) - 1
        if i < 0:
            return None
        return self.names[i]


class EntryMap:
    """vmaddr -> entry id for cross-entry reference accounting."""
    def __init__(self, entries):
        iv = []
        for e in entries:
            for s in e.segments:
                if s.name != "__LINKEDIT" and s.vmsize:
                    iv.append((s.vmaddr, s.vmaddr + s.vmsize, e.entry_id))
        iv.sort()
        self.iv = iv
        self.starts = [x[0] for x in iv]

    def lookup(self, a):
        i = bisect.bisect_right(self.starts, a) - 1
        if i >= 0 and a < self.iv[i][1]:
            return self.iv[i][2]
        return None


def scan_arm64(img, data, symidx, max_sites, emap=None):
    import scan_arm64 as sa
    xref = collections.Counter()
    agg = collections.Counter()
    funcs = collections.defaultdict(set)
    sites = collections.defaultdict(list)
    brk = collections.Counter()
    for sec in img.code_sections():
        buf = data[sec.offset:sec.offset + sec.size]
        base = sec.addr
        for i, (w,) in enumerate(struct.iter_unpack("<I", buf[:len(buf) & ~3])):
            # fast pre-filter: only the encodings scan_arm64.classify can return non-None for
            if emap is not None and (w & 0x7C000000) == 0x14000000:  # B / BL imm26
                off = w & 0x3FFFFFF
                if off & 0x2000000:
                    off -= 0x4000000
                tgt = emap.lookup(base + 4 * i + 4 * off)
                if tgt != img.entry_id:
                    xref[tgt] += 1
                continue
            t = w & 0xFF000000
            if t not in (0xD5000000, 0xD4000000, 0xD6000000, 0x00000000):
                continue
            if t == 0x00000000 and (w & 0xFFFF0000) != 0x00200000:
                continue
            r = sa.classify(w)
            if not r:
                continue
            kind, name, acc, el0, grp = r
            if kind == "brk":
                brk[name] += 1
                continue
            key = (kind, name, acc, el0, grp)
            agg[key] += 1
            fn = symidx.lookup(base + 4 * i) if symidx else None
            if fn:
                funcs[key].add(fn)
            if len(sites[key]) < max_sites:
                sites[key].append((base + 4 * i, fn))
    return agg, funcs, sites, brk, xref


def scan_x86_64(img, data, symidx, max_sites, emap=None):
    import scan_x86_64 as sx
    md = sx.make_md()
    agg = collections.Counter()
    funcs = collections.defaultdict(set)
    sites = collections.defaultdict(list)
    absk = collections.Counter()
    abs_sites = []
    brk = collections.Counter()
    xref = collections.Counter()
    from capstone import x86_const as X
    starts = set(img.function_start_addrs())
    code = img.code_sections()
    for n, v in (symidx and zip(symidx.names, symidx.addrs) or []):
        starts.add(v)
    for sec in code:
        lo, hi = sec.addr, sec.addr + sec.size
        st = sorted(a for a in starts if lo <= a < hi)
        if not st or st[0] != lo:
            st = [lo] + st
        for j, a in enumerate(st):
            end = st[j + 1] if j + 1 < len(st) else hi
            fo = sec.offset + (a - lo)
            buf = bytes(data[fo:fo + (end - a)])
            pos = 0
            prev = []
            while pos < len(buf):
                got = False
                for ins in md.disasm(buf[pos:], a + pos):
                    got = True
                    pos += ins.size
                    r = sx.classify(md, ins)
                    if r:
                        kind, name, el0, grp = r
                        if name in ("int3", "ud2"):
                            brk[name] += 1
                        else:
                            if name in ("rdmsr", "wrmsr"):
                                h = sx.rdmsr_index_hint(prev)
                                if h:
                                    name = "%s ecx=%s" % (name, h)
                            key = (kind, name, "x", el0, grp)
                            agg[key] += 1
                            fn = symidx.lookup(ins.address) if symidx else None
                            if fn:
                                funcs[key].add(fn)
                            if len(sites[key]) < max_sites:
                                sites[key].append((ins.address, fn))
                    if emap is not None:
                        tgt = None
                        if ins.mnemonic in ("call", "jmp") or ins.mnemonic.startswith("j"):
                            ops = ins.operands
                            if len(ops) == 1 and ops[0].type == X.X86_OP_IMM:
                                tgt = ops[0].imm
                        if tgt is None and "rip" in ins.op_str:
                            for op in ins.operands:
                                if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
                                    tgt = ins.address + ins.size + op.mem.disp
                        if tgt is not None:
                            te = emap.lookup(tgt)
                            if te != img.entry_id:
                                xref[te] += 1
                    ak = sx.abs_kernel_operand(ins)
                    if ak:
                        absk[ak.split(" ")[0]] += 1
                        if len(abs_sites) < max_sites:
                            abs_sites.append((ins.address, "%s %s" % (ins.mnemonic, ins.op_str)))
                    prev.append(ins)
                    if len(prev) > 8:
                        prev.pop(0)
                if not got:
                    pos += 1  # undecodable byte (padding/data): skip
    return agg, funcs, sites, brk, absk, abs_sites, xref


# ---------------------------------------------------------------- main
def thin(data, want):
    """Return the slice bytes of a fat (universal) Mach-O for arch 'x86_64' | 'arm64' | 'arm64e'."""
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic not in (0xCAFEBABE, 0xCAFEBABF):
        return data
    n = struct.unpack_from(">I", data, 4)[0]
    is64 = magic == 0xCAFEBABF
    slices = []
    for i in range(n):
        if is64:
            ct, cst, off, size = struct.unpack_from(">iIQQ", data, 8 + 32 * i)
        else:
            ct, cst, off, size = struct.unpack_from(">iIII", data, 8 + 20 * i)
        name = {CPU_TYPE_X86_64: "x86_64", CPU_TYPE_ARM64: "arm64e" if (cst & 0xFF) == 2 else "arm64"}.get(ct, hex(ct))
        slices.append((name, off, size))
    for name, off, size in slices:
        if name == want or (want == "arm64" and name.startswith("arm64")):
            return bytes(data[off:off + size])
    raise SystemExit("fat file has slices %s, not %s (use --arch)" % ([x[0] for x in slices], want))


def entry_list(path, want_arch="x86_64"):
    kcobj = None
    data_f = open(path, "rb")
    import mmap
    data = mmap.mmap(data_f.fileno(), 0, access=mmap.ACCESS_READ)
    data = thin(data, want_arch)
    top = kclib.Image(data, 0)
    if top.filetype == kclib.MH_FILESET and not isinstance(data, bytes):
        kcobj = kclib.KernelCache(path)
        return kcobj, kcobj.data, kcobj.top, kcobj.entries, kcobj.prelink
    name = os.path.basename(path)
    return None, data, top, [kclib.Image(data, 0, entry_id=name, entry_vmaddr=top.segments[0].vmaddr if top.segments else 0)], {}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("kc")
    ap.add_argument("--xnu", help="XNU source root (config/*.exports and source identifiers)")
    ap.add_argument("--md", help="markdown report path")
    ap.add_argument("--json", help="machine readable dump path")
    ap.add_argument("--focus", default=DEFAULT_FOCUS, help="regex of bundle ids that get a detailed section")
    ap.add_argument("--sites", type=int, default=4, help="example sites per (kext, register) in details")
    ap.add_argument("--arch", default="x86_64", help="slice to use for fat (universal) inputs")
    ap.add_argument("--only", help="regex: restrict scan to these bundle ids (debugging)")
    a = ap.parse_args()
    t0 = time.time()

    kcobj, data, top, entries, prelink = entry_list(a.kc, a.arch)
    arch = {CPU_TYPE_ARM64: "arm64", CPU_TYPE_X86_64: "x86_64"}.get(top.cputype, hex(top.cputype))
    if arch == "arm64" and (top.cpusubtype & 0xFF) == 2:
        arch = "arm64e"
    if a.only:
        entries = [e for e in entries if re.search(a.only, e.entry_id)]

    exports = kclib.load_xnu_exports(a.xnu, "arm64" if arch.startswith("arm64") else "x86_64",
                                     "MacOSX") if a.xnu else None
    src_ids = build_source_identifiers(a.xnu) if a.xnu else None

    # symbol tables
    exp_by_entry = {}
    provider = {}
    for e in entries:
        ex = e.exported_symbols()
        exp_by_entry[e.entry_id] = ex
        for n in ex:
            provider.setdefault(n, e.entry_id)
    kernel_id = "com.apple.kernel" if "com.apple.kernel" in exp_by_entry else None

    # fixups by entry
    segs_fx, fixups = chained_fixups(top, data)
    intervals = []
    for e in entries:
        for s in e.segments:
            if s.name != "__LINKEDIT" and s.filesize:
                intervals.append((s.fileoff, s.fileoff + s.filesize, e.entry_id))
    intervals.sort()
    starts_iv = [iv[0] for iv in intervals]
    fx_count = collections.Counter()
    fx_auth = collections.Counter()
    for loc, auth in fixups:
        i = bisect.bisect_right(starts_iv, loc) - 1
        if i >= 0 and loc < intervals[i][1]:
            fx_count[intervals[i][2]] += 1
            fx_auth[intervals[i][2]] += auth

    emap = EntryMap(entries) if len(entries) > 1 else None
    results = []
    all_kernel_imports = collections.defaultdict(set)
    for e in entries:
        bid = e.entry_id
        info = prelink.get(bid, {})
        undef = e.undefined_symbols()
        prov = collections.Counter()
        unresolved = []
        kern_imports = []
        for s in undef:
            p = provider.get(s)
            if p is None:
                unresolved.append(s)
            elif p == bid:
                continue
            else:
                prov[p] += 1
                if p == kernel_id:
                    kern_imports.append(s)
                    all_kernel_imports[s].add(bid)
        symidx = SymIndex(e.defined_symbols())
        if arch.startswith("arm64"):
            agg, funcs, sites, brk, xref = scan_arm64(e, data, symidx, a.sites, emap)
            absk, abs_sites = collections.Counter(), []
        else:
            agg, funcs, sites, brk, absk, abs_sites, xref = scan_x86_64(e, data, symidx, a.sites, emap)
        ptext, pcode, pdata = e.size_by_kind()
        pers = info.get("IOKitPersonalities", {}) or {}
        providers = collections.Counter()
        for pn, pd in pers.items():
            if isinstance(pd, dict):
                providers[str(pd.get("IOProviderClass", "?"))] += 1
        results.append(dict(
            id=bid, version=info.get("CFBundleVersion"), required=info.get("OSBundleRequired"),
            path=info.get("_PrelinkBundlePath"), text=ptext, code=pcode, data=pdata,
            deps=sorted((info.get("OSBundleLibraries") or {}).keys()),
            personalities=len(pers), providers=dict(providers),
            nimports=len(undef), import_providers=dict(prov), unresolved=unresolved,
            kernel_imports=kern_imports, fixups=fx_count.get(bid, 0), auth_fixups=fx_auth.get(bid, 0),
            priv=[dict(kind=k[0], name=k[1], access=k[2], el0=k[3], group=k[4], count=c,
                       functions=sorted(funcs.get(k, ()))[:12], nfunctions=len(funcs.get(k, ())),
                       sites=[("0x%x" % ad, fn) for ad, fn in sites.get(k, [])])
                  for k, c in sorted(agg.items(), key=lambda kv: -kv[1])],
            brk=dict(brk.most_common(6)), abs_kernel=dict(absk), abs_sites=[("0x%x" % x, s) for x, s in abs_sites],
            exports=len(exp_by_entry.get(bid, {})),
            direct_xrefs={str(k): v for k, v in xref.most_common()},
        ))
        print("scanned %-70s %6d priv sites %5d imports" % (bid, sum(agg.values()), len(undef)), file=sys.stderr)

    # kernel import classification vs open-source XNU
    ksyms = sorted(all_kernel_imports)
    dem = demangle_many([s for s in ksyms if s.startswith("__Z")])
    kclass = {}
    for s in ksyms:
        kpi = kclib.xnu_export_set_of(s, exports) if exports else None
        src = in_source(s, dem, src_ids) if src_ids is not None else None
        kclass[s] = (kpi, src)

    out = dict(input=os.path.abspath(a.kc), arch=arch, filetype=top.filetype, ncmds=top.ncmds,
               segments=[dict(name=s.name, vmaddr="0x%x" % s.vmaddr, vmsize=s.vmsize, fileoff=s.fileoff)
                         for s in top.segments],
               chained_fixups=segs_fx, nfixups=len(fixups), entries=results,
               prelink_top=getattr(kcobj, "prelink_top", {}) if kcobj else {},
               kernel_import_class={s: dict(kpi=v[0], in_source=v[1], importers=sorted(all_kernel_imports[s]),
                                            demangled=dem.get(s, s)) for s, v in kclass.items()},
               elapsed=round(time.time() - t0, 1))
    if a.json:
        with open(a.json, "w") as fh:
            json.dump(out, fh, indent=1, default=str)
    if a.md:
        import kcreport
        with open(a.md, "w") as fh:
            fh.write(kcreport.render(out, a))
    print("done: %d entries, %d fixups, %.1fs" % (len(results), len(fixups), time.time() - t0), file=sys.stderr)


if __name__ == "__main__":
    main()
