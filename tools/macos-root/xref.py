#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""xref.py: where an x86_64 Mach-O references a C string, with disassembly around each use (static analysis only).
usage: xref.py BINARY STRING [--before N] [--after N]
       xref.py BINARY --at VMADDR [--before N] [--after N]     (disassemble around an address)
Finds STRING (exact, NUL-terminated) in the x86_64 slice, then every RIP-relative lea/mov in __TEXT,__text whose
target is that address (or a CFString in __cfstring pointing at it), and prints N instructions before / after.
Needs capstone (xnu-um-rootfs image). Parses only; runs nothing (python3 -I -B).
"""
import struct, sys
import capstone

FAT = (0xcafebabe, 0xcafebabf)


def x86_slice(data):
    m = struct.unpack_from(">I", data)[0]
    if m in FAT:
        n = struct.unpack_from(">I", data, 4)[0]
        for i in range(n):
            if m == 0xcafebabe:
                cpu, _, off, size, _ = struct.unpack_from(">iiIII", data, 8 + 20 * i)
            else:
                cpu, _, off, size, _, _ = struct.unpack_from(">iiQQII", data, 8 + 32 * i)
            if cpu == 0x01000007:
                return data[off:off + size]
        sys.exit("xref: no x86_64 slice")
    return data


def sections(mh):
    magic, cpu, _, _, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", mh)
    if magic != 0xfeedfacf:
        sys.exit("xref: not a 64-bit Mach-O")
    p, out = 32, {}
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", mh, p)
        if cmd == 0x19:
            nsect = struct.unpack_from("<I", mh, p + 64)[0]
            for i in range(nsect):
                s = p + 72 + 80 * i
                sect = mh[s:s + 16].split(b"\0")[0].decode()
                seg = mh[s + 16:s + 32].split(b"\0")[0].decode()
                addr, sz, off = struct.unpack_from("<QQI", mh, s + 32)
                out[(seg, sect)] = (addr, sz, off)
        p += size
    return out


def main():
    a = sys.argv[1:]
    before = int(a[a.index("--before") + 1]) if "--before" in a else 25
    after = int(a[a.index("--after") + 1]) if "--after" in a else 12
    mh = x86_slice(open(a[0], "rb").read())
    secs = sections(mh)
    taddr, tsz, toff = secs[("__TEXT", "__text")]
    code = mh[toff:toff + tsz]
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    insns = list(md.disasm(code, taddr))
    if a[1] == "--at":
        targets = {int(a[2], 0)}
        hits = [i for i, x in enumerate(insns) if x.address in targets]
    else:
        needle = a[1].encode() + b"\0"
        targets = set()
        for key in (("__TEXT", "__cstring"), ("__TEXT", "__oslogstring"), ("__TEXT", "__const")):
            if key not in secs:
                continue
            addr, sz, off = secs[key]
            blob, i = mh[off:off + sz], 0
            while True:
                i = blob.find(needle, i)
                if i < 0:
                    break
                if i == 0 or blob[i - 1] == 0:
                    targets.add(addr + i)
                i += 1
        if ("__DATA_CONST", "__cfstring") in secs or ("__DATA", "__cfstring") in secs:
            key = ("__DATA_CONST", "__cfstring") if ("__DATA_CONST", "__cfstring") in secs else ("__DATA", "__cfstring")
            addr, sz, off = secs[key]
            for j in range(0, sz, 32):
                ptr = struct.unpack_from("<Q", mh, off + j + 16)[0] & 0xfffffffff   # chained fixup: low bits = target
                if (ptr | 0x100000000) in targets or ptr in targets:
                    targets.add(addr + j)
        print("xref: string at %s" % ", ".join(hex(t) for t in sorted(targets)))
        hits = []
        for i, x in enumerate(insns):
            if "rip" in x.op_str and x.mnemonic in ("lea", "mov"):
                try:
                    disp = int(x.op_str.split("rip")[1].split("]")[0].replace(" ", ""), 0)
                except ValueError:
                    continue
                if x.address + x.size + disp in targets:
                    hits.append(i)
    for i in hits:
        print("---- use at %#x" % insns[i].address)
        for x in insns[max(0, i - before):i + after + 1]:
            print("%s%#x: %s %s" % ("=>" if x is insns[i] else "  ", x.address, x.mnemonic, x.op_str))


if __name__ == "__main__":
    main()
