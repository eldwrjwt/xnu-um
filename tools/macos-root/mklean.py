#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""mklean.py: the LEAN=1 overlay layer, which hides the paths in a list with overlayfs whiteouts (P-PERF12).

usage: mklean.py [--empty FILES] LIST LAYER LOWER...   (LOWER: the layers it goes over, topmost first, ending with
                                                         the export)

For each path in LIST (tools/macos-root/lean-hide.txt; one per line, '#' comments) that exists in some LOWER,
LAYER gets a whiteout (a 0/0 character device, which an unprivileged user may create) at that path. tools/run-macos.sh
stacks LAYER under the auto-login layer and over warm (lowerdir=[autologin:]LAYER:warm:xnu-um:root) when LEAN=1, so the
guest no longer sees those files. No file in any LOWER is changed and nothing is deleted. LEAN=0 boots without LAYER.

overlayfs takes a merged directory's attributes and xattrs from the topmost layer that has it, so each directory
on the way to a whiteout is a copy of the topmost LOWER's directory: same user.* xattrs (hostfs metadata
user.xnu-um.meta, the sealed=1 writable marks user.xnu-um.rw, and Darwin xattrs user.xnu-um.x.*), mode and times.
The layer is therefore made on one LOWER stack (mkroot.sh writes LAYER.base, which run-macos.sh checks). Re-running
on an existing LAYER adds missing whiteouts and leaves existing ones.

--empty FILES (tools/macos-root/lean-empty.txt; same format): each path gets an empty regular file (root:wheel 0644,
hostfs metadata user.xnu-um.meta), for stock cookie files such as /var/db/.spindump_disable_symbolication. Its
directory must exist in the lowers; an existing empty file in LAYER is left alone.
"""
import os, stat, sys

DIR_SKIP_XATTRS = ("security.", "trusted.", "user.overlay.")


def copy_dir_attrs(src, dst):
    st = os.lstat(src)
    for k in os.listxattr(src, follow_symlinks=False):
        if not k.startswith(DIR_SKIP_XATTRS):
            os.setxattr(dst, k, os.getxattr(src, k, follow_symlinks=False), follow_symlinks=False)
    os.chmod(dst, stat.S_IMODE(st.st_mode))
    os.utime(dst, ns=(st.st_atime_ns, st.st_mtime_ns), follow_symlinks=False)


def top(lowers, rel):
    """the topmost LOWER entry for rel, as overlayfs would see it (None if hidden or absent)"""
    for lo in lowers:
        p = os.path.join(lo, rel) if rel else lo
        if os.path.lexists(p):
            st = os.lstat(p)
            if stat.S_ISCHR(st.st_mode) and st.st_rdev == 0:
                return None              # a whiteout in a lower layer
            return p
    return None


def is_dir(p):
    return p is not None and os.path.isdir(p) and not os.path.islink(p)


def read_list(lst):
    rels = []
    with open(lst) as f:
        for ln in f:
            ln = ln.split("#", 1)[0].strip()
            if not ln:
                continue
            rel = os.path.normpath(ln).lstrip("/")
            if rel.startswith("..") or rel in ("", "."):
                sys.exit("mklean: %s: bad path %r" % (lst, ln))
            rels.append(rel)
    return rels


def parents(lay, lowers, rel):
    """the directories on the way to rel in LAYER, as copies of the topmost LOWER's"""
    cur = ""
    for part in rel.split("/")[:-1]:
        cur = os.path.join(cur, part)
        src = top(lowers, cur)
        if not is_dir(src):
            sys.exit("mklean: %s: %s is not a directory in the lower layers" % (rel, cur))
        dst = os.path.join(lay, cur)
        if not os.path.isdir(dst):
            os.mkdir(dst, 0o755)
            copy_dir_attrs(src, dst)


def main():
    argv = sys.argv[1:]
    empty = None
    if argv[:1] == ["--empty"] and len(argv) > 1:
        empty, argv = argv[1], argv[2:]
    if len(argv) < 3:
        sys.exit(__doc__.split("\n\n")[1])
    lst, lay, lowers = argv[0], os.path.abspath(argv[1]), [os.path.abspath(p) for p in argv[2:]]
    if not os.path.isfile(os.path.join(lowers[-1], "sbin/launchd")):
        sys.exit("mklean: the last LOWER %s is not a macOS root export" % lowers[-1])
    for lo in lowers:
        if lay == lo or lay.startswith(lo + os.sep) or lo.startswith(lay + os.sep):
            sys.exit("mklean: the layer must be outside every LOWER (%s)" % lo)
    rels = read_list(lst)
    erels = read_list(empty) if empty else []
    os.makedirs(lay, 0o755, exist_ok=True)
    copy_dir_attrs(lowers[0] if is_dir(lowers[0]) else lowers[-1], lay)   # the merged root's attributes
    n_new = n_old = n_absent = 0
    for rel in rels:
        if top(lowers, rel) is None:
            print("mklean: %s: not in any lower layer, skipped" % rel)
            n_absent += 1
            continue
        parents(lay, lowers, rel)
        dst = os.path.join(lay, rel)
        if os.path.lexists(dst):
            st = os.lstat(dst)
            if not (stat.S_ISCHR(st.st_mode) and st.st_rdev == 0):
                sys.exit("mklean: %s exists and is not a whiteout; check it" % dst)
            n_old += 1
            continue
        os.mknod(dst, stat.S_IFCHR | 0o000, os.makedev(0, 0))
        n_new += 1
    n_files = 0
    for rel in erels:
        parents(lay, lowers, rel)
        dst = os.path.join(lay, rel)
        if os.path.lexists(dst):
            st = os.lstat(dst)
            if not (stat.S_ISREG(st.st_mode) and st.st_size == 0):
                sys.exit("mklean: %s exists and is not an empty file; check it" % dst)
            continue
        tmp = dst + ".xnu-um-new"
        with open(tmp, "wb"):
            pass
        os.chmod(tmp, 0o644)
        os.setxattr(tmp, "user.xnu-um.meta", b"v1 mode=0100644 uid=0 gid=0 flags=0x0", follow_symlinks=False)
        os.replace(tmp, dst)
        n_files += 1
    # parent directories got their copied mtimes before the whiteouts went in: set them again
    for rel in rels + erels:
        cur = ""
        for part in rel.split("/")[:-1]:
            cur = os.path.join(cur, part)
            src, dst = top(lowers, cur), os.path.join(lay, cur)
            if is_dir(src) and os.path.isdir(dst):
                st = os.lstat(src)
                os.utime(dst, ns=(st.st_atime_ns, st.st_mtime_ns), follow_symlinks=False)
    print("mklean: %s: %d whiteouts new, %d already there, %d paths not in the lowers; %d empty files new"
          % (lay, n_new, n_old, n_absent, n_files))


if __name__ == "__main__":
    main()
