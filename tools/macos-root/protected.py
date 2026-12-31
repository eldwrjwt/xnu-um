#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""protected.py: list the Mach-O files whose x86_64 slice has an Apple-protected segment (SG_PROTECTED_VERSION_1).
usage: protected.py ROOT [PATH...]     (PATHs relative to ROOT; default: a set of GUI session binaries)
       protected.py ROOT --scan DIR... (every regular file under ROOT/DIR)
The kernel decrypts such pages through the DSMOS hook (osfmk/kern/page_decrypt.c); without it, the first page-in
of a protected page blocks in "Waiting for DSMOS...". Parses only; runs nothing (python3 -I -B).
"""
import os, struct, sys

SG_PROTECTED_VERSION_1 = 0x8
LC_SEGMENT_64 = 0x19
FAT_MAGIC, FAT_MAGIC_64 = 0xcafebabe, 0xcafebabf
MH_MAGIC_64 = 0xfeedfacf
CPU_TYPE_X86_64 = 0x01000007
DEFAULT = [
    "System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow",
    "System/Library/CoreServices/Dock.app/Contents/MacOS/Dock",
    "System/Library/CoreServices/Finder.app/Contents/MacOS/Finder",
    "System/Library/CoreServices/SystemUIServer.app/Contents/MacOS/SystemUIServer",
    "System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter",
    "System/Library/CoreServices/WindowManager.app/Contents/MacOS/WindowManager",
    "System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer",
    "System/Library/CoreServices/logind",
    "usr/libexec/cryptexd",
]


def slices(f):
    """(offset) of each x86_64 Mach-O slice in f"""
    f.seek(0)
    hdr = f.read(8)
    if len(hdr) < 8:
        return []
    magic_be = struct.unpack(">I", hdr[:4])[0]
    if magic_be in (FAT_MAGIC, FAT_MAGIC_64):
        n = struct.unpack(">I", hdr[4:8])[0]
        out = []
        for i in range(min(n, 32)):
            if magic_be == FAT_MAGIC:
                cpu, _, off, _, _ = struct.unpack(">iiIII", f.read(20))
            else:
                cpu, _, off, _, _, _ = struct.unpack(">iiQQII", f.read(32))
            if cpu == CPU_TYPE_X86_64:
                out.append(off)
        return out
    if struct.unpack("<I", hdr[:4])[0] == MH_MAGIC_64:
        return [0]
    return []


def protected_segments(f, off):
    f.seek(off)
    h = f.read(32)
    magic, cpu, _, _, ncmds, sizeofcmds, _, _ = struct.unpack("<IiiIIIII", h)
    if magic != MH_MAGIC_64 or cpu != CPU_TYPE_X86_64:
        return None
    cmds = f.read(min(sizeofcmds, 1 << 20))
    p, out = 0, []
    for _ in range(ncmds):
        if p + 8 > len(cmds):
            break
        cmd, size = struct.unpack_from("<II", cmds, p)
        if cmd == LC_SEGMENT_64 and p + 72 <= len(cmds):
            name = cmds[p + 8:p + 24].split(b"\0", 1)[0].decode("ascii", "replace")
            flags = struct.unpack_from("<I", cmds, p + 68)[0]
            if flags & SG_PROTECTED_VERSION_1:
                out.append(name)
        if size < 8:
            break
        p += size
    return out


def check(root, rel):
    path = os.path.join(root, rel.lstrip("/"))
    try:
        if os.path.islink(path) or not os.path.isfile(path):
            return None
        with open(path, "rb") as f:
            res = []
            for off in slices(f):
                segs = protected_segments(f, off)
                if segs is not None:
                    res.append(segs)
            return res
    except OSError:
        return None


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    root, args = sys.argv[1], sys.argv[2:]
    if args and args[0] == "--scan":
        n = 0
        for d in args[1:]:
            for dp, _, fs in os.walk(os.path.join(root, d.lstrip("/"))):
                for fn in fs:
                    rel = os.path.relpath(os.path.join(dp, fn), root)
                    r = check(root, rel)
                    if r and any(r):
                        n += 1
                        print("PROTECTED %s %s" % (rel, ",".join(sorted({s for x in r for s in x}))))
        print("protected.py: %d protected x86_64 Mach-O file(s)" % n)
        return
    for rel in args or DEFAULT:
        r = check(root, rel)
        if r is None:
            print("absent    %s" % rel)
        elif not r:
            print("no-x86_64 %s" % rel)
        elif any(r):
            print("PROTECTED %s %s" % (rel, ",".join(sorted({s for x in r for s in x}))))
        else:
            print("plain     %s" % rel)


if __name__ == "__main__":
    main()
