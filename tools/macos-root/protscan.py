#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""protscan.py: find Mach-O x86_64 slices whose segments carry SG_PROTECTED_VERSION_1 (0x8), i.e. pages
the kernel must decrypt through the DSMOS page transformer (com.apple.Dont_Steal_Mac_OS_X), and those
with LC_ENCRYPTION_INFO_64 cryptid != 0.

usage: protscan.py [--otool PATH] [--json OUT] DIR...
Segment flags come from `otool -arch x86_64 -l` (cctools); candidates are pre-filtered by a header read.
Only names/flags/counts are reported.
"""
import argparse, json, os, re, struct, subprocess, sys


def x86_slice(p):
    try:
        with open(p, "rb") as f:
            h = f.read(4096)
    except OSError:
        return False
    if len(h) < 32:
        return False
    m = struct.unpack_from(">I", h, 0)[0]
    if m == 0xCAFEBABE:
        n = struct.unpack_from(">I", h, 4)[0]
        return n <= 8 and any(struct.unpack_from(">I", h, 8 + 20 * i)[0] == 0x01000007 for i in range(n))
    return struct.unpack_from("<II", h, 0) == (0xFEEDFACF, 0x01000007)


def scan(otool, p):
    r = subprocess.run([otool, "-arch", "x86_64", "-l", p], capture_output=True, text=True)
    segs, enc, cur, insec = [], [], None, False
    for line in r.stdout.splitlines():
        t = line.split()
        if not t:
            continue
        if t[0] == "cmd":
            cur = {"cmd": t[1]}
            insec = False
            if t[1] in ("LC_SEGMENT_64", "LC_ENCRYPTION_INFO_64"):
                (segs if t[1] == "LC_SEGMENT_64" else enc).append(cur)
        elif line.startswith("Section"):
            insec = True
        elif cur is not None and not insec and t[0] in ("segname", "flags", "cryptid", "cryptsize"):
            cur[t[0]] = t[1]
    prot = [s["segname"] for s in segs if int(s.get("flags", "0"), 16) & 0x8]
    crypt = [e for e in enc if e.get("cryptid", "0") != "0"]
    return prot, crypt, r.returncode


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--otool", default="otool")
    ap.add_argument("--json")
    ap.add_argument("--strip", default="", help="prefix to strip from reported paths")
    ap.add_argument("dirs", nargs="+")
    a = ap.parse_args()
    out = {"scanned": 0, "otool_errors": 0, "protected": {}, "encrypted": {}}
    for d in a.dirs:
        for dp, dn, fn in os.walk(d):
            for f in fn:
                p = os.path.join(dp, f)
                if os.path.islink(p) or not os.path.isfile(p) or not x86_slice(p):
                    continue
                out["scanned"] += 1
                prot, crypt, rc = scan(a.otool, p)
                rel = p[len(a.strip):] if a.strip and p.startswith(a.strip) else p
                if rc:
                    out["otool_errors"] += 1
                if prot:
                    out["protected"][rel] = prot
                if crypt:
                    out["encrypted"][rel] = crypt
    print("scanned=%d otool_errors=%d protected=%d encrypted=%d" % (out["scanned"], out["otool_errors"],
          len(out["protected"]), len(out["encrypted"])))
    for k, v in sorted(out["protected"].items()):
        print("  SG_PROTECTED_VERSION_1", k, ",".join(v))
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()
