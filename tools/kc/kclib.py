# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""Minimal read-only Mach-O / MH_FILESET kernelcache parser.

Reads an input kernelcache via mmap and returns plain Python data. Nothing from the
input binary is written anywhere except derived text (names, counts) by the callers.
"""
import mmap
import plistlib
import struct
import fnmatch
import os
import glob

MH_MAGIC_64 = 0xFEEDFACF
MH_FILESET = 12
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_UUID = 0x1B
LC_FUNCTION_STARTS = 0x26
LC_FILESET_ENTRY = 0x80000035
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_BUILD_VERSION = 0x32

N_STAB = 0xE0
N_TYPE = 0x0E
N_EXT = 0x01
N_UNDF = 0x0
N_SECT = 0xE

S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400


class Section:
    __slots__ = ("segname", "name", "addr", "size", "offset", "flags")

    def __init__(self, segname, name, addr, size, offset, flags):
        self.segname, self.name, self.addr, self.size = segname, name, addr, size
        self.offset, self.flags = offset, flags

    @property
    def is_code(self):
        return bool(self.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))


class Segment:
    __slots__ = ("name", "vmaddr", "vmsize", "fileoff", "filesize", "sections")

    def __init__(self, name, vmaddr, vmsize, fileoff, filesize):
        self.name, self.vmaddr, self.vmsize = name, vmaddr, vmsize
        self.fileoff, self.filesize = fileoff, filesize
        self.sections = []


class Image:
    """One Mach-O header inside the file (the fileset itself or one entry)."""

    def __init__(self, data, off, entry_id=None, entry_vmaddr=None):
        self.data = data
        self.off = off
        self.entry_id = entry_id
        self.entry_vmaddr = entry_vmaddr
        (magic, self.cputype, self.cpusubtype, self.filetype, self.ncmds,
         self.sizeofcmds, self.flags, _r) = struct.unpack_from("<IiIIIIII", data, off)
        if magic != MH_MAGIC_64:
            raise ValueError("not a 64-bit Mach-O at 0x%x" % off)
        self.segments = []
        self.fileset_entries = []  # (id, vmaddr, fileoff)
        self.symtab = None  # (symoff, nsyms, stroff, strsize)
        self.dysymtab = None  # dict
        self.uuid = None
        self.function_starts = None  # (dataoff, datasize)
        self.chained_fixups = None
        self._parse_cmds()

    def _parse_cmds(self):
        d = self.data
        o = self.off + 32
        for _ in range(self.ncmds):
            cmd, sz = struct.unpack_from("<II", d, o)
            if cmd == LC_SEGMENT_64:
                name = d[o + 8:o + 24].rstrip(b"\0").decode()
                vm, vs, fo, fs = struct.unpack_from("<QQQQ", d, o + 24)
                nsect = struct.unpack_from("<I", d, o + 64)[0]
                seg = Segment(name, vm, vs, fo, fs)
                for s in range(nsect):
                    so = o + 72 + 80 * s
                    sname = d[so:so + 16].rstrip(b"\0").decode()
                    segn = d[so + 16:so + 32].rstrip(b"\0").decode()
                    addr, size = struct.unpack_from("<QQ", d, so + 32)
                    offset = struct.unpack_from("<I", d, so + 48)[0]
                    flags = struct.unpack_from("<I", d, so + 64)[0]
                    seg.sections.append(Section(segn, sname, addr, size, offset, flags))
                self.segments.append(seg)
            elif cmd == LC_FILESET_ENTRY:
                vm, fo, eid = struct.unpack_from("<QQI", d, o + 8)
                name = bytes(d[o + eid:o + sz]).split(b"\0")[0].decode()
                self.fileset_entries.append((name, vm, fo))
            elif cmd == LC_SYMTAB:
                self.symtab = struct.unpack_from("<IIII", d, o + 8)
            elif cmd == LC_DYSYMTAB:
                v = struct.unpack_from("<18I", d, o + 8)
                self.dysymtab = dict(ilocalsym=v[0], nlocalsym=v[1], iextdefsym=v[2],
                                     nextdefsym=v[3], iundefsym=v[4], nundefsym=v[5],
                                     indirectsymoff=v[12], nindirectsyms=v[13])
            elif cmd == LC_UUID:
                self.uuid = bytes(d[o + 8:o + 24]).hex()
            elif cmd == LC_FUNCTION_STARTS:
                self.function_starts = struct.unpack_from("<II", d, o + 8)
            elif cmd == LC_DYLD_CHAINED_FIXUPS:
                self.chained_fixups = struct.unpack_from("<II", d, o + 8)
            o += sz

    # ---- helpers ----
    def seg(self, name):
        for s in self.segments:
            if s.name == name:
                return s
        return None

    def sections(self):
        for s in self.segments:
            for x in s.sections:
                yield x

    def code_sections(self):
        return [x for x in self.sections() if x.is_code and x.size and x.offset]

    def size_by_kind(self):
        """bytes of __TEXT (ro), __TEXT_EXEC (code), data segments (vmsize), excluding __LINKEDIT."""
        text = code = data = 0
        for s in self.segments:
            if s.name == "__LINKEDIT" or s.vmsize == 0:
                continue
            if "EXEC" in s.name or s.name in ("__KLD", "__KDP"):
                code += s.vmsize
            elif s.name.startswith("__TEXT"):
                text += s.vmsize
            else:
                data += s.vmsize
        return text, code, data

    def _strtab(self):
        symoff, nsyms, stroff, strsize = self.symtab
        return stroff

    def symbols(self):
        """yield (name, n_type, n_sect, n_desc, n_value)."""
        if not self.symtab:
            return
        symoff, nsyms, stroff, strsize = self.symtab
        d = self.data
        for i in range(nsyms):
            strx, ntype, nsect, ndesc, nval = struct.unpack_from("<IBBHQ", d, symoff + 16 * i)
            if ntype & N_STAB:
                continue
            e = d.find(b"\0", stroff + strx)
            name = bytes(d[stroff + strx:e]).decode("utf-8", "replace")
            yield name, ntype, nsect, ndesc, nval

    def defined_symbols(self):
        return [(n, v) for (n, t, s, dsc, v) in self.symbols() if (t & N_TYPE) == N_SECT]

    def exported_symbols(self):
        return {n: v for (n, t, s, dsc, v) in self.symbols()
                if (t & N_TYPE) == N_SECT and (t & N_EXT)}

    def undefined_symbols(self):
        return sorted({n for (n, t, s, dsc, v) in self.symbols()
                       if (t & N_TYPE) == N_UNDF and (t & N_EXT)})

    def function_start_addrs(self):
        """Absolute vmaddrs from LC_FUNCTION_STARTS (ULEB deltas from the image's mach header vmaddr)."""
        if not self.function_starts:
            return []
        off, size = self.function_starts
        d = self.data
        base = self.entry_vmaddr if self.entry_vmaddr is not None else self.segments[0].vmaddr
        out, addr, i, end = [], base, off, off + size
        while i < end:
            v = shift = 0
            while True:
                b = d[i]
                i += 1
                v |= (b & 0x7F) << shift
                shift += 7
                if not (b & 0x80):
                    break
            if v == 0:
                break
            addr += v
            out.append(addr)
        return out


class KernelCache:
    def __init__(self, path):
        self.path = path
        self._f = open(path, "rb")
        self.data = mmap.mmap(self._f.fileno(), 0, access=mmap.ACCESS_READ)
        self.top = Image(self.data, 0)
        if self.top.filetype != MH_FILESET:
            raise ValueError("expected MH_FILESET (12), got filetype %d" % self.top.filetype)
        self.entries = []
        for name, vm, fo in self.top.fileset_entries:
            self.entries.append(Image(self.data, fo, entry_id=name, entry_vmaddr=vm))
        self.by_id = {e.entry_id: e for e in self.entries}
        self.prelink = self._prelink_info()

    def _prelink_info(self):
        seg = self.top.seg("__PRELINK_INFO")
        if not seg:
            return {}
        raw = bytes(self.data[seg.fileoff:seg.fileoff + seg.filesize]).rstrip(b"\0")
        pl = plistlib.loads(raw)
        out = {}
        for ent in pl.get("_PrelinkInfoDictionary", []):
            bid = ent.get("CFBundleIdentifier")
            if bid:
                out[bid] = ent
        self.prelink_top = {k: v for k, v in pl.items() if k != "_PrelinkInfoDictionary"}
        return out

    def addr_to_entry(self, addr):
        for e in self.entries:
            for s in e.segments:
                if s.name != "__LINKEDIT" and s.vmaddr <= addr < s.vmaddr + s.vmsize:
                    return e
        return None


def load_xnu_exports(xnu_root, arch="arm64", platform="MacOSX"):
    """Return (exact_set, wildcard_patterns) of symbols exported by the open-source XNU KPI
    symbol sets (config/*.exports) for this arch/platform, plus a {symbol: symbolset} map."""
    cfg = os.path.join(xnu_root, "config")
    sets = ["BSDKernel", "IOKit", "Libkern", "Mach", "MACFramework", "Private", "Unsupported"]
    files = []
    for s in sets:
        for f in (s + ".exports", "%s.%s.exports" % (s, arch), "%s.%s.%s.exports" % (s, arch, platform)):
            p = os.path.join(cfg, f)
            if os.path.exists(p):
                files.append((s, p))
    for extra in ("Unused.exports", "Kasan_disabled.exports", "Kcov_disabled.exports"):
        p = os.path.join(cfg, extra)
        if os.path.exists(p):
            files.append((extra.split(".")[0], p))
    exact, pats = {}, []
    for setname, p in files:
        with open(p) as fh:
            for line in fh:
                line = line.split("#")[0].strip()
                if not line:
                    continue
                sym = line.split(":")[0].strip()
                if any(c in sym for c in "*?["):
                    pats.append((sym, setname))
                else:
                    exact.setdefault(sym, setname)
    return exact, pats


def xnu_export_set_of(sym, exports):
    exact, pats = exports
    if sym in exact:
        return exact[sym]
    for p, s in pats:
        if fnmatch.fnmatchcase(sym, p):
            return s
    return None
