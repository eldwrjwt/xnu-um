#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""mklayer27.py: our own overlay layer for a macOS 27 root (tools/run-macos.sh OS27=1, docs/macos27.md).

usage: mklayer27.py M --a64run FILE --launchd-um FILE --mount-hostfs FILE [--info-plist FILE] [--layers "a b"]
                      [--name xnu-um] [--no-switch] [--check]

M is the macOS 27 folder (M/root, M/layer). Builds M/layer/NAME-<stamp> and then points the symlink M/layer/NAME at it.
The layer lies on top of --layers (the same names in the same order as OS27_LAYERS of run-macos.sh) and M/root. It holds
only files of ours, no file of Apple's:
  usr/libexec/xnu-um/a64run               the translator, copied byte for byte
  usr/appleinternal/sbin/launchd.um       the first program (tools/macos-root/launchd-um), copied byte for byte
  Library/Filesystems/hostfs.fs           mount_hostfs, Info.plist: run-macos.sh asks for it, macOS 27 cannot run it
  Library/Preferences/com.apple.WindowServer.plist   no deep framebuffer, no surface compression: our display has none
  links to the OS cryptex: System/Library/dyld, System/Cryptexes/OS, and each path only the cryptex has
  folders with user.xnu-um.rw             what lies on a writable volume on a real Mac; the rest stays sealed
  cores                                   hidden (an overlayfs whiteout), so that no program's memory is written there
A folder that a lower layer has too is a copy of the topmost one there (attributes, mode, times), because overlayfs
takes these from the top. Every check comes before the first write. The layer is built under a hidden name and renamed
when it is complete. An existing layer is never changed, and nothing is deleted. --check stops before the first write.
"""
import argparse, hashlib, os, plistlib, stat, struct, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import mklayout  # noqa: E402
from mklayer import copy_dir_attrs  # noqa: E402

LAYERS = "data27 sec27 lang27 desk27 cx27e cx27d cx27 full27"
CRYPTEX_LINK = ("System/Cryptexes/OS", "../Volumes/Preboot/Cryptexes/OS")
WINDOWSERVER = "Library/Preferences/com.apple.WindowServer.plist"
HOSTFS = "Library/Filesystems/hostfs.fs/Contents/"
INFO = os.path.join(HERE, "../../drivers/UMHostFS/tools/mount_hostfs/Info.plist")


def stop(msg):
    sys.exit("mklayer27: " + msg)


def whiteout(p):
    """overlayfs's mark for "not here", a character device 0:0"""
    s = os.lstat(p)
    return stat.S_ISCHR(s.st_mode) and s.st_rdev == 0


class Stack:
    """the merged view of folders, topmost first, as overlayfs shows it"""
    def __init__(self, dirs):
        self.dirs = dirs

    def find(self, rel):
        """the topmost object at rel, or None. A non-folder on the way hides what lies below it"""
        dirs = self.dirs
        parts = [p for p in rel.split("/") if p]
        for i in range(1, len(parts) + 1):
            left = []
            for d in dirs:
                p = os.path.join(d, *parts[:i])
                if not os.path.lexists(p):
                    continue
                if os.path.isdir(p) and not os.path.islink(p):
                    left.append(d)
                    continue
                if i == len(parts) and not left:
                    return None if whiteout(p) else p
                break
            dirs = left
            if not dirs:
                return None
        return os.path.join(dirs[0], *parts)

    def isdir(self, rel):
        p = self.find(rel)
        return p is not None and os.path.isdir(p) and not os.path.islink(p)

    def list(self, rel):
        names = set()
        for d in self.dirs:
            p = os.path.join(d, rel)
            if os.path.isdir(p) and not os.path.islink(p):
                names.update(n for n in os.listdir(p) if self.find(rel + "/" + n if rel else n))
            elif os.path.lexists(p):
                break
        return sorted(names)


def cryptex_only(st):
    """paths of the OS cryptex the rest of the stack lacks, topmost missing entry only (as mklayout.cryptex_only)"""
    out = []

    def walk(rel):
        for n in st.list(mklayout.CRYPTEX_OS + ("/" + rel if rel else "")):
            r = rel + "/" + n if rel else n
            if r in (mklayout.DYLD_REL, mklayout.DK_DYLD_REL):
                continue
            if st.find(r) is None:
                out.append(r)
            elif st.isdir(mklayout.CRYPTEX_OS + "/" + r) and st.isdir(r):
                walk(r)
    walk("")
    return out


def macho(path):
    """an x86_64 program without dyld: its load commands (number, bytes) and flags"""
    if os.path.islink(path) or not os.path.isfile(path):
        stop("%s is not a regular file" % path)
    with open(path, "rb") as f:
        b = f.read()
    if len(b) < 32 or struct.unpack_from("<2I", b) != (0xfeedfacf, 0x01000007) or \
            struct.unpack_from("<I", b, 12)[0] != 2:
        stop("%s is not an x86_64 Mach-O program" % path)
    at, cmds = 32, []
    for _ in range(struct.unpack_from("<I", b, 16)[0]):
        c, size = struct.unpack_from("<2I", b, at)
        cmds.append((c & 0x7fffffff, b[at:at + size]))
        at += size
    if any(c in (0xc, 0xe) for c, _ in cmds):
        stop("%s needs dyld or a library; macOS 27 has none for x86_64" % path)
    return b, cmds


def check_first(path):
    """the kernel moves the first program and nobody corrects pointers in it, so it must have none to correct"""
    b, cmds = macho(path)
    sizes = {0xb: (68, 76), 0x22: (12,), 0x34: (12,)}
    if not struct.unpack_from("<I", b, 24)[0] & 0x200000 or not any(c == 0xb for c, _ in cmds) or \
            any(struct.unpack_from("<I", x, o)[0] for c, x in cmds for o in sizes.get(c, ())):
        stop("%s is not position independent without relocations" % path)
    if b"/usr/libexec/xnu-um/a64run\0" not in b:
        stop("%s does not start a64run" % path)


def sha(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("m")
    ap.add_argument("--a64run", required=True)
    ap.add_argument("--launchd-um", required=True)
    ap.add_argument("--mount-hostfs", required=True)
    ap.add_argument("--info-plist", default=INFO)
    ap.add_argument("--layers", default=LAYERS)
    ap.add_argument("--name", default="xnu-um")
    ap.add_argument("--no-switch", action="store_true")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    m = os.path.realpath(a.m)
    top, name = os.path.join(m, "layer"), a.name
    if not name or "/" in name or name.startswith("."):
        stop("--name must be a plain name")
    dirs = [os.path.realpath(x if "/" in x else os.path.join(top, x)) for x in a.layers.split()]
    dirs.append(os.path.realpath(os.path.join(m, "root")))
    for d in dirs:
        if not os.path.isdir(d):
            stop("no folder %s" % d)
    link = os.path.join(top, name)
    if os.path.lexists(link) and not os.path.islink(link):
        stop("%s is not a symlink; check it" % link)
    lay = os.path.join(top, name + time.strftime("-%Y%m%d-%H%M%S"))
    tmp = os.path.join(top, "." + os.path.basename(lay) + ".new")
    for p in (lay, tmp):
        if os.path.lexists(p):
            stop("%s exists" % p)
    st = Stack(dirs)

    # what goes in
    macho(a.a64run)
    check_first(a.launchd_um)
    macho(a.mount_hostfs)
    with open(a.info_plist, "rb") as f:
        plistlib.load(f)
    files = [("usr/libexec/xnu-um/a64run", a.a64run, 0o755), ("usr/appleinternal/sbin/launchd.um", a.launchd_um, 0o755),
             (HOSTFS + "Resources/mount_hostfs", a.mount_hostfs, 0o755), (HOSTFS + "Info.plist", a.info_plist, 0o644)]
    if not st.find("sbin/launchd") or not st.find(mklayout.CRYPTEX_DYLD + "/dyld_shared_cache_arm64e"):
        stop("%s with these layers is not a macOS 27 root: no sbin/launchd or no arm64e shared cache" % m)
    for rel in [f[0] for f in files] + [WINDOWSERVER, CRYPTEX_LINK[0]]:
        if st.find(rel):
            stop("/%s exists in %s" % (rel, st.find(rel)))
    if st.isdir(mklayout.DYLD_REL):
        stop("/%s is a folder in %s" % (mklayout.DYLD_REL, st.find(mklayout.DYLD_REL)))
    links = [(mklayout.DYLD_REL, mklayout.DYLD_TARGET), CRYPTEX_LINK]
    if st.isdir(mklayout.CRYPTEX_OS + "/" + mklayout.DK_DYLD_REL):
        links.append((mklayout.DK_DYLD_REL, mklayout.DK_DYLD_TARGET))
    only = cryptex_only(st)
    links += [(r, "/System/Cryptexes/OS/" + r) for r in only]
    fl = st.find("usr/share/firmlinks")
    if fl is None:
        stop("no usr/share/firmlinks")
    with open(fl, "rb") as f:
        rw = [ln.split(b"\t", 1)[0].decode().strip("/") for ln in f.read().splitlines() if ln.strip()]
    rw += ["System/Volumes/" + n for n in st.list("System/Volumes") if n not in mklayout.SEALED_VOLUMES + ("Data",)]
    rw = [r for r in rw if r != "cores"]
    absent = [r for r in rw if not st.isdir(r)]
    rw = [r for r in rw if st.isdir(r)]
    new = [(mklayout.DATA_REL, 0o40755)] + [(r, 0o40705) for r in mklayout.PREBOOT_RW_DIRS]
    for r, _ in new:
        if st.isdir(r) and st.list(r):
            stop("/%s is not empty in %s" % (r, st.find(r)))
    for rel, src, _ in files:
        print("mklayer27: /%s <- %s %s" % (rel, src, sha(src)))
    print("mklayer27: %d paths only the OS cryptex has: %s" % (len(only), " ".join(only) or "none"))
    if absent:
        print("mklayer27: writable on a Mac, but not in these layers: %s" % " ".join("/" + r for r in absent))
    if a.check:
        print("mklayer27: checked, nothing written")
        return

    def folder(rel):
        cur = ""
        for part in rel.split("/"):
            cur = cur + "/" + part if cur else part
            p = os.path.join(tmp, cur)
            if os.path.islink(p):
                stop("/%s is one of our links" % cur)
            if not os.path.isdir(p):
                os.mkdir(p, 0o755)
                if st.isdir(cur):
                    copy_dir_attrs(st.find(cur), p)
                else:
                    mklayout.meta(p, 0o40755)
        return os.path.join(tmp, rel)

    os.mkdir(tmp, 0o755)
    copy_dir_attrs(dirs[-1], tmp)
    for rel, src, mode in files:
        p = os.path.join(folder(os.path.dirname(rel)), os.path.basename(rel))
        mklayout.install(src, p, mode)
        if sha(p) != sha(src):
            stop("/%s differs from %s after the copy" % (rel, src))
    p = os.path.join(folder(os.path.dirname(WINDOWSERVER)), os.path.basename(WINDOWSERVER))
    with open(p, "xb") as f:
        plistlib.dump({"CAEnableDeepFramebuffer": False, "CAEnableIOSurfaceCompression": False}, f)
    os.chmod(p, 0o644)
    mklayout.meta(p, 0o100644)
    for rel, target in links:
        os.symlink(target, os.path.join(folder(os.path.dirname(rel)), os.path.basename(rel)))
    for r, mode in new:
        folder(os.path.dirname(r))
        os.mkdir(os.path.join(tmp, r), 0o755)
        mklayout.meta(os.path.join(tmp, r), mode)
    for r in rw + [r for r, _ in new]:
        os.setxattr(folder(r), mklayout.RW, b"1", follow_symlinks=False)
    os.mknod(os.path.join(tmp, "cores"), stat.S_IFCHR, 0)
    os.rename(tmp, lay)
    print("mklayer27: built %s, %d writable folders" % (lay, len(rw) + len(new)))
    if a.no_switch:
        return
    s = "%s.new-%d" % (os.path.join(top, "." + name), os.getpid())
    os.symlink(os.path.basename(lay), s)
    os.rename(s, link)
    print("mklayer27: %s -> %s" % (link, os.readlink(link)))


if __name__ == "__main__":
    main()
