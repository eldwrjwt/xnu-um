#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""rwmarks.py [-n] UPPER LOWER...: keep an overlay upper from hiding the lowers' writable marks (run by tools/run-macos.sh
before the overlay is mounted).

The sealed hostfs export allows writes only below a directory with the host xattr user.xnu-um.rw (docs/hostfs.md,
"writable mark"). In a merged overlay a directory's xattrs come from the topmost layer that has it, so an upper
directory made by hand (not by overlayfs copy-up, which copies the xattrs) without the mark makes the whole subtree
read-only, e.g. an upper/Library: /Library read-only, iconservicesd's store writes fail (metal agent, 23 Dec).
For each upper directory without user.xnu-um.rw whose topmost lower directory has it, the mark is added, and the
lower's user.xnu-um.meta too if the upper's has none. Nothing else is changed; nothing is deleted. Prints one line
per repair, or nothing. -n: report only.
"""
import os, sys

RW, META = "user.xnu-um.rw", "user.xnu-um.meta"
MAXDEPTH = 4   # mklayout.py: /usr/share/firmlinks targets, System/Volumes/*, Preboot/com.apple.security.cryptexd


def xa(p):
    try:
        return set(os.listxattr(p, follow_symlinks=False))
    except OSError:
        return set()


def main():
    a = sys.argv[1:]
    dry = a[:1] == ["-n"]
    a = a[1:] if dry else a
    if len(a) < 2:
        sys.exit(__doc__.split("\n\n")[0])
    upper, lowers = a[0], a[1:]
    fixed = 0
    for dp, dn, fn in os.walk(upper):
        rel = os.path.relpath(dp, upper)
        if rel == ".":
            continue
        if rel.count("/") >= MAXDEPTH - 1:
            dn[:] = []          # marks sit on firmlink targets and System/Volumes/*, at most MAXDEPTH deep
        have = xa(dp)
        if RW in have:
            continue
        src = next((os.path.join(l, rel) for l in lowers if os.path.lexists(os.path.join(l, rel))), None)
        if src is None or not os.path.isdir(src) or os.path.islink(src):
            dn[:] = [] if src is None else dn     # nothing below exists in a lower either
            continue
        lx = xa(src)
        if RW not in lx:
            continue
        fixed += 1
        if dry:
            print("rwmarks: %s: hides the writable mark of %s" % (rel, src))
            continue
        os.setxattr(dp, RW, os.getxattr(src, RW, follow_symlinks=False), follow_symlinks=False)
        if META not in have and META in lx:
            os.setxattr(dp, META, os.getxattr(src, META, follow_symlinks=False), follow_symlinks=False)
        print("rwmarks: %s: added the writable mark of %s (the upper directory hid it)" % (rel, src))
    return fixed


if __name__ == "__main__":
    main()
