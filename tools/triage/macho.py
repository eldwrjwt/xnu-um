#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""macho.py: small x86_64 Mach-O helper for crash triage (parses files; never executes them).

    macho.py info BIN                         segments, sections, dylibs, entry, codesign page size
    macho.py slide BIN RIP [FRAME...]         candidate ASLR slides: __TEXT addresses whose page offset matches RIP
                                              (and whose frames land just after a call), best first
    macho.py dis BIN ADDR [-n N] [-b BEFORE]  disassemble around an unslid address (capstone), with symbols
    macho.py sym BIN ADDR...                  nearest symbol / function start for unslid addresses
    macho.py xref BIN STRING                  __cstring address of STRING and the code that loads it (lea rip+)
    macho.py strings BIN [REGEX]              C strings of __TEXT,__cstring (and __oslogstring)

BIN may be a fat file; the x86_64 (or x86_64h) slice is used. Needs python3-capstone for dis/slide/xref.
"""
import bisect
import re
import struct
import sys

LC_SEGMENT_64, LC_SYMTAB, LC_LOAD_DYLIB, LC_MAIN, LC_FUNCTION_STARTS, LC_CODE_SIGNATURE = 0x19, 0x2, 0xc, \
    0x80000028, 0x26, 0x1d
LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB = 0x80000018, 0x8000001f
LC_DYLD_CHAINED_FIXUPS = 0x80000034


class MachO:
    def __init__(self, path):
        with open(path, 'rb') as f:
            data = f.read()
        self.path = path
        off = 0
        magic = struct.unpack_from('>I', data, 0)[0]
        if magic in (0xcafebabe, 0xcafebabf):
            n = struct.unpack_from('>I', data, 4)[0]
            wide = magic == 0xcafebabf
            for i in range(n):
                if wide:
                    ct, cs, o, sz = struct.unpack_from('>iiQQ', data, 8 + i * 32)[:4]
                else:
                    ct, cs, o, sz = struct.unpack_from('>iiII', data, 8 + i * 20)[:4]
                if ct == 0x01000007:
                    off = o
                    break
            else:
                raise SystemExit('%s: no x86_64 slice' % path)
        self.d = data
        self.base = off
        magic, cpu, sub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IiiIIIII', data, off)
        if magic != 0xfeedfacf:
            raise SystemExit('%s: not a 64-bit Mach-O (magic %#x)' % (path, magic))
        self.cpu, self.ftype, self.flags = cpu, ftype, flags
        self.segs, self.sects, self.dylibs = [], [], []
        self.entry = None
        self.syms = []
        self.fstarts = []
        self.cs = None
        self.cfix = None
        self.binds = {}           # GOT / pointer slot address -> imported symbol
        p = off + 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from('<II', data, p)
            if cmd == LC_SEGMENT_64:
                name = data[p + 8:p + 24].rstrip(b'\0').decode()
                vmaddr, vmsize, fileoff, filesize, maxp, initp, nsects, sflags = struct.unpack_from('<QQQQiiII', data,
                                                                                                    p + 24)
                self.segs.append((name, vmaddr, vmsize, fileoff, filesize, initp))
                q = p + 72
                for _ in range(nsects):
                    sn = data[q:q + 16].rstrip(b'\0').decode()
                    gn = data[q + 16:q + 32].rstrip(b'\0').decode()
                    addr, size, so = struct.unpack_from('<QQI', data, q + 32)
                    self.sects.append((gn, sn, addr, size, so))
                    q += 80
            elif cmd in (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB):
                no = struct.unpack_from('<I', data, p + 8)[0]
                self.dylibs.append(data[p + no:p + cmdsize].split(b'\0')[0].decode())
            elif cmd == LC_MAIN:
                self.entry = struct.unpack_from('<Q', data, p + 8)[0]
            elif cmd == LC_SYMTAB:
                symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', data, p + 8)
                for i in range(nsyms):
                    strx, ntype, nsect, ndesc, nvalue = struct.unpack_from('<IBBHQ', data, off + symoff + i * 16)
                    if ntype & 0xe0 or nsect == 0 or nvalue == 0:
                        continue
                    s = data[off + stroff + strx:off + stroff + strx + 256].split(b'\0')[0].decode('latin1')
                    self.syms.append((nvalue, s))
            elif cmd == LC_FUNCTION_STARTS:
                doff, dsize = struct.unpack_from('<II', data, p + 8)
                addr = self.text_vmaddr()
                q, end = off + doff, off + doff + dsize
                while q < end:
                    v, shift = 0, 0
                    while True:
                        b = data[q]
                        q += 1
                        v |= (b & 0x7f) << shift
                        shift += 7
                        if not b & 0x80:
                            break
                    if v == 0:
                        break
                    addr += v
                    self.fstarts.append(addr)
            elif cmd == LC_DYLD_CHAINED_FIXUPS:
                self.cfix = struct.unpack_from('<II', data, p + 8)
            elif cmd == LC_CODE_SIGNATURE:
                self.cs = struct.unpack_from('<II', data, p + 8)
            p += cmdsize
        if self.cfix:
            try:
                self._chained_binds()
            except Exception as e:          # best effort: names only
                print('chained fixups: %s' % e, file=sys.stderr)
        self.stubs = {}
        st = self.sect('__TEXT', '__stubs')
        if st:                              # x86_64 stubs: jmp qword ptr [rip + disp32], 6 bytes each
            raw = self.read(st[2], st[3])
            for i in range(0, len(raw) - 5, 6):
                if raw[i:i + 2] == b'\xff\x25':
                    slot = st[2] + i + 6 + struct.unpack_from('<i', raw, i + 2)[0]
                    if slot in self.binds:
                        self.stubs[st[2] + i] = self.binds[slot]
        for a, n in self.stubs.items():
            self.syms.append((a, 'stub:' + n))
        self.syms.sort()
        self.symaddrs = [a for a, _ in self.syms]

    def _chained_binds(self):
        d, o = self.d, self.base + self.cfix[0]
        ver, starts_off, imports_off, syms_off, count, fmt, symfmt = struct.unpack_from('<IIIIIII', d, o)
        names = []
        for i in range(count):
            if fmt == 1:
                v = struct.unpack_from('<I', d, o + imports_off + i * 4)[0]
                no = v >> 9
            elif fmt == 2:
                v = struct.unpack_from('<I', d, o + imports_off + i * 8)[0]
                no = v >> 9
            else:
                v = struct.unpack_from('<Q', d, o + imports_off + i * 16)[0]
                no = v >> 32
            names.append(d[o + syms_off + no:o + syms_off + no + 200].split(b'\0')[0].decode('latin1'))
        so = o + starts_off
        nseg = struct.unpack_from('<I', d, so)[0]
        for si in range(nseg):
            segoff = struct.unpack_from('<I', d, so + 4 + si * 4)[0]
            if segoff == 0 or si >= len(self.segs):
                continue
            q = so + segoff
            size, page_size, pfmt, _, seg_off, _, page_count = struct.unpack_from('<IHHQIIH', d, q)
            seg = self.segs[si]
            for pi in range(page_count):
                ps = struct.unpack_from('<H', d, q + 22 + pi * 2)[0]
                if ps == 0xffff:
                    continue
                off = ps
                while True:
                    addr = seg[1] + pi * page_size + off
                    fo = self.base + seg[3] + pi * page_size + off
                    v = struct.unpack_from('<Q', d, fo)[0]
                    if pfmt in (2, 6):     # DYLD_CHAINED_PTR_64 / 64_OFFSET
                        bind = v >> 63
                        nxt = (v >> 51) & 0xfff
                        if bind:
                            self.binds[addr] = names[v & 0xffffff]
                        stride = 4
                    else:
                        break
                    if nxt == 0:
                        break
                    off += nxt * stride

    def text_vmaddr(self):
        for s in self.segs:
            if s[0] == '__TEXT':
                return s[1]
        return 0

    def sect(self, seg, name):
        for s in self.sects:
            if s[0] == seg and s[1] == name:
                return s
        return None

    def read(self, addr, n):
        for name, vm, vs, fo, fs, _ in self.segs:
            if vm <= addr < vm + fs:
                o = self.base + fo + (addr - vm)
                return self.d[o:o + min(n, vm + fs - addr)]
        return b''

    def symbolize(self, addr):
        i = bisect.bisect_right(self.symaddrs, addr) - 1
        best = None
        if i >= 0:
            best = (self.syms[i][1], addr - self.syms[i][0])
        j = bisect.bisect_right(self.fstarts, addr) - 1
        if j >= 0 and (best is None or addr - self.fstarts[j] < best[1]):
            fs = self.fstarts[j]
            name = 'func_%x' % fs
            if i >= 0 and self.syms[i][0] == fs:
                name = self.syms[i][1]
            best = (name, addr - fs)
        return '%s+%#x' % best if best else '?'

    def codesign_pageshift(self):
        if not self.cs:
            return None
        o = self.base + self.cs[0]
        magic, length, count = struct.unpack_from('>III', self.d, o)
        shifts = []
        for i in range(count):
            typ, so = struct.unpack_from('>II', self.d, o + 12 + i * 8)
            m = struct.unpack_from('>I', self.d, o + so)[0]
            if m == 0xfade0c02:          # CodeDirectory
                shifts.append(self.d[o + so + 39])
        return shifts

    def cstrings(self, regex=None):
        out = []
        for seg, name in (('__TEXT', '__cstring'), ('__TEXT', '__oslogstring')):
            s = self.sect(seg, name)
            if not s:
                continue
            raw = self.read(s[2], s[3])
            a = s[2]
            for part in raw.split(b'\0'):
                t = part.decode('utf-8', 'replace')
                if t and (regex is None or re.search(regex, t)):
                    out.append((a, t))
                a += len(part) + 1
        return out


def cs_md():
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = False
    return md


def dis(m, addr, n=40, before=0x40):
    md = cs_md()
    text = m.sect('__TEXT', '__text')
    start = m.fstarts[bisect.bisect_right(m.fstarts, addr) - 1] if m.fstarts and before < 0 else max(text[2], addr - before)
    # resync: start from the function start when it is close
    j = bisect.bisect_right(m.fstarts, addr) - 1
    if j >= 0 and addr - m.fstarts[j] <= max(before, 0x400):
        start = m.fstarts[j] if addr - m.fstarts[j] <= before else start
    code = m.read(start, before + n * 8 + 16)
    strs = dict(m.cstrings())
    lines = 0
    for ins in md.disasm(code, start):
        if ins.address > addr + n * 6 and lines > n:
            break
        mark = '=>' if ins.address == addr else '  '
        note = ''
        mm = re.search(r'\[rip ([+-]) (0x[0-9a-f]+)\]', ins.op_str)
        if mm:
            tgt = ins.address + ins.size + (int(mm.group(2), 16) * (1 if mm.group(1) == '+' else -1))
            note = ' ; %#x' % tgt + ((' "%s"' % strs[tgt][:80]) if tgt in strs else ' ' + m.symbolize(tgt))
        elif ins.mnemonic in ('call', 'jmp') and ins.op_str.startswith('0x'):
            note = ' ; ' + m.symbolize(int(ins.op_str, 16))
        if ins.address in m.fstarts:
            print('%s:' % m.symbolize(ins.address))
        print('%s %#x: %-8s %s%s' % (mark, ins.address, ins.mnemonic, ins.op_str, note))
        lines += 1


def slide(m, rip, frames):
    md = cs_md()
    text = m.sect('__TEXT', '__text')
    stubs = m.sect('__TEXT', '__stubs')
    lo, hi = text[2], text[2] + text[3]
    cands = []
    page = 0x1000
    a = lo + ((rip - lo) % page)
    while a < hi:
        s = rip - a
        if s >= 0 and s % page == 0:
            score = 0
            ins = next(md.disasm(m.read(a, 16), a), None)
            if ins is not None and ins.mnemonic in ('ud2', 'int3', 'ud1'):
                score += 4
            for fr in frames:
                u = fr - s
                if lo <= u < hi:
                    # a return address follows a call
                    for back in (5, 6, 2, 3, 7):
                        pi = next(md.disasm(m.read(u - back, back), u - back), None)
                        if pi is not None and pi.size == back and pi.mnemonic == 'call':
                            score += 1
                            break
            cands.append((score, s, a, ins.mnemonic + ' ' + ins.op_str if ins else '?'))
        a += page
    cands.sort(reverse=True)
    for score, s, a, txt in cands[:8]:
        print('slide %#x -> rip %#x %s (%s)  score %d' % (s, a, m.symbolize(a), txt, score))
        for fr in frames:
            u = fr - s
            print('    frame %#x -> %#x %s' % (fr, u, m.symbolize(u) if lo <= u < hi else '(outside __text)'))
        if score == cands[0][0] and len(cands) > 1 and cands[1][0] < score:
            break


def xref(m, needle):
    md = cs_md()
    hits = [(a, t) for a, t in m.cstrings() if needle in t]
    text = m.sect('__TEXT', '__text')
    code = m.read(text[2], text[3])
    targets = {a: t for a, t in hits}
    for a, t in hits:
        print('string %#x: %r' % (a, t[:120]))
    # scan for lea/mov rip-relative with disp to any target (7-byte lea r64,[rip+disp32])
    for i in range(len(code) - 7):
        if code[i] in (0x48, 0x4c) and code[i + 1] == 0x8d and (code[i + 2] & 0xc7) == 0x05:
            disp = struct.unpack_from('<i', code, i + 3)[0]
            tgt = text[2] + i + 7 + disp
            if tgt in targets:
                print('  lea at %#x (%s) -> %r' % (text[2] + i, m.symbolize(text[2] + i), targets[tgt][:80]))


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    op, path = sys.argv[1], sys.argv[2]
    m = MachO(path)
    args = sys.argv[3:]
    if op == 'info':
        print('%s: filetype %d flags %#x entry %s' % (path, m.ftype, m.flags, hex(m.entry) if m.entry else '-'))
        for s in m.segs:
            print('  seg %-16s vm %#x+%#x file %#x+%#x prot %d' % s)
        for s in m.sects:
            print('  sect %s,%s %#x+%#x' % s[:4])
        print('  dylibs: ' + ', '.join(m.dylibs))
        print('  symbols %d, function starts %d, codesign page shift %s' % (len(m.syms), len(m.fstarts),
                                                                             m.codesign_pageshift()))
    elif op == 'slide':
        slide(m, int(args[0], 16), [int(x, 16) for x in args[1:]])
    elif op == 'dis':
        n, b = 40, 0x40
        if '-n' in args:
            n = int(args[args.index('-n') + 1])
        if '-b' in args:
            b = int(args[args.index('-b') + 1], 0)
        dis(m, int(args[0], 16), n, b)
    elif op == 'sym':
        for a in args:
            print('%s %s' % (a, m.symbolize(int(a, 16))))
    elif op == 'xref':
        xref(m, args[0])
    elif op == 'strings':
        for a, t in m.cstrings(args[0] if args else None):
            print('%#x %s' % (a, t))
    else:
        print(__doc__)
        sys.exit(1)


if __name__ == '__main__':
    main()
