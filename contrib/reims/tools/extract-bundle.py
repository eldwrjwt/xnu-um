#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# extract-bundle.py RGFXGATE OUTDIR: writes the Metal bundle that reims-vgpu's prebuilt x86_64 RgfxGate kext carries
# (guest/prebuilt/RgfxGate.kext/Contents/MacOS/RgfxGate in reims-vgpu's tree) as OUTDIR/reims-graphics.bundle.
#
# The kext holds the bundle's files as a table of records, in upstream's guest/rgfxgate/tools/pack-payload.py's
# layout: { const char *rel; const uint8_t *data; uint32_t size; uint8_t is_exec; uint8_t is_marker; }, 24 bytes each
# on x86_64, rel a path below the bundle ("Contents/..."). In the kext file a pointer is the unslid address, so the
# file offset is found through the segment that holds it. The table is the longest run of such records.
#
# Reads only RGFXGATE; writes only below OUTDIR, which must not exist. Runs nothing. Prints each file with its
# size and sha256. Refuses a table without Contents/Info.plist and exactly one executable.
import hashlib
import os
import struct
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: extract-bundle.py RGFXGATE OUTDIR")
    kext, outdir = sys.argv[1], sys.argv[2]
    with open(kext, "rb") as f:
        d = f.read()
    if len(d) < 32 or struct.unpack_from("<I", d, 0)[0] != 0xFEEDFACF:
        sys.exit("extract-bundle.py: %s is not a thin 64-bit Mach-O" % kext)
    if struct.unpack_from("<I", d, 4)[0] != 0x01000007:
        sys.exit("extract-bundle.py: %s is not x86_64" % kext)
    ncmds = struct.unpack_from("<I", d, 16)[0]
    segs, at = [], 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, at)
        if cmd == 0x19:                                   # LC_SEGMENT_64
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", d, at + 24)
            if filesize:
                segs.append((vmaddr, fileoff, filesize))
        at += size

    base = min(s[0] for s in segs)

    def off_of(ptr):
        # the image offset in the stored value's low 30 bits (an x86_64 kext is far below 1 GiB), which is the
        # unslid address where the image starts at 0
        va = base + (ptr & 0x3FFFFFFF)
        for vmaddr, fileoff, filesize in segs:
            if vmaddr <= va < vmaddr + filesize:
                return fileoff + (va - vmaddr)
        return None

    def cstr(fo):
        end = d.find(b"\0", fo, fo + 1024)
        return None if end < 0 else d[fo:end]

    best = []
    for start in range(0, len(d) - 24, 8):
        run, p = [], start
        while p + 24 <= len(d):
            rp, dp = struct.unpack_from("<QQ", d, p)
            size, ex, mk = struct.unpack_from("<IBB", d, p + 16)
            ro, do = off_of(rp), off_of(dp)
            if ro is None or do is None or ex > 1 or mk > 1 or do + size > len(d):
                break
            rel = cstr(ro)
            if rel is None or not rel.startswith(b"Contents/"):
                break
            run.append((rel.decode("utf-8"), do, size, ex, mk))
            p += 24
        if len(run) > len(best):
            best = run
    rels = [r[0] for r in best]
    if "Contents/Info.plist" not in rels or sum(r[3] for r in best) != 1:
        sys.exit("extract-bundle.py: no bundle table in %s (files: %s)" % (kext, rels))
    root = os.path.join(outdir, "reims-graphics.bundle")
    os.makedirs(outdir)                                   # refuses an OUTDIR that exists
    for rel, do, size, ex, mk in best:
        parts = rel.split("/")
        if rel.startswith("/") or ".." in parts or "" in parts:
            sys.exit("extract-bundle.py: refused path " + rel)
        path = os.path.join(root, *parts)
        os.makedirs(os.path.dirname(path), mode=0o755, exist_ok=True)
        data = d[do:do + size]
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o755 if ex else 0o644)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        print("%-56s %9d %s%s sha256 %s" % (rel, size, "exec " if ex else "", "marker " if mk else "",
                                             hashlib.sha256(data).hexdigest()))


main()
