#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""mklayout.py: build a bootable, writable run root from the pristine hostfs export (tools/macos-root/mkroot.sh).

usage: mklayout.py EXPORT RUNROOT --mount-hostfs BIN --info-plist PLIST [--dyld symlink|copy] [--fresh]

EXPORT (e.g. macos26/root) is never written: it is the installer's content as hostfs-import produced it, and it
stays the "sealed system" reference. RUNROOT is a reflink clone of it (`cp -a --reflink=always`: separate inodes,
shared data blocks, so the clone costs metadata only and guest writes never reach EXPORT), plus what xnu-um needs
at runtime:
  System/Library/dyld   -> the OS cryptex's dyld directory. With ignition_level=1 libignition only looks for the
                           shared cache on the system volume at System/Library/dyld/ (host/BOOTLOG.md "real
                           macOS" step 2). --dyld symlink (default): a relative symlink
                           ../Volumes/Preboot/Cryptexes/OS/System/Library/dyld; --dyld copy: a real directory of
                           reflink copies.
  System/DriverKit/System/Library/dyld -> ../../../Volumes/Preboot/Cryptexes/OS/System/DriverKit/System/Library/dyld
                           the DriverKit shared cache, which dexts need (P-CS3, codesign agent)
  /<path> -> /System/Cryptexes/OS/<path>   for each OS cryptex path the root lacks (cryptex_only(): 79 in
                           macOS 26.6.2, e.g. usr/lib/libLaunchServicesSupport.dylib). macOS grafts the cryptex and
                           dyld falls back to it; with ignition_level=1 there is no graft (P-CS3)
  Library/Filesystems/hostfs.fs/Contents/{Info.plist,Resources/mount_hostfs}   (mount_hostfs ad-hoc signed)
                           the mount(8) helper launchd's `mount -P 2` executes to remount / read-write
                           (drivers/UMHostFS/tools/mount_hostfs).
  System/Volumes/Data   -> an empty directory (the export has a symlink to the root): the mount point of host
                           export 1, which mount_hostfs mounts after the rw update of / (tools/run-macos.sh).
  user.xnu-um.rw on every /usr/share/firmlinks target and every System/Volumes/* directory except Preboot
                           the writable subtrees of a sealed=1 hostfs export (host/dev/hostfs/hostfs.md "Sealed
                           exports"): what is the Data volume (or a separate rw volume) on a real Mac stays
                           writable, the rest of the system volume returns EROFS. Preboot is left sealed: here
                           it holds only Cryptexes/OS, which macOS mounts from a sealed cryptex image; only
                           PREBOOT_RW_DIRS (cryptexd's state directory, created here) is writable there.
Every added object gets its Darwin metadata in user.xnu-um.meta (host/dev/hostfs/hostfs.md).
Re-running without --fresh only (re)applies the additions; --fresh moves RUNROOT aside to RUNROOT.old-<time> and
clones again. Nothing here deletes anything (AGENTS.md): files are overwritten in place (os.replace), objects in
the way are moved to RUNROOT.aside/, old run roots to RUNROOT.old-<time>; the paths to move to the trash by hand (tools/trash.sh) are printed.
"""
import argparse, os, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))      # tools/
import adhoc_sign  # noqa: E402

META = "user.xnu-um.meta"
RW = "user.xnu-um.rw"
SEALED_VOLUMES = ("Preboot",)
DYLD_REL = "System/Library/dyld"
DYLD_TARGET = "../Volumes/Preboot/Cryptexes/OS/System/Library/dyld"
CRYPTEX_DYLD = "System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld"
# P-CS3 (codesign agent): the DriverKit shared cache exists only in the OS cryptex; dexts load from here
DK_DYLD_REL = "System/DriverKit/System/Library/dyld"
DK_DYLD_TARGET = "../../../Volumes/Preboot/Cryptexes/OS/System/DriverKit/System/Library/dyld"
CRYPTEX_OS = "System/Volumes/Preboot/Cryptexes/OS"
# cryptexd's state directory on the Preboot volume (writable on a Mac; sealed here, SEALED_VOLUMES): cryptexd
# mkdirat()s it at start (0705) and aborts on EROFS, respawned by launchd every ~10 s with ReportCrash busy
# (~60 CPU-s per 3 min). Pre-created as its own writable subtree; the rest of Preboot stays sealed
PREBOOT_RW_DIRS = ("System/Volumes/Preboot/com.apple.security.cryptexd",)


def cryptex_only(exp):
    """P-CS3: paths of the OS cryptex with no counterpart in the root (topmost missing entry only; the dyld cache
    directories excluded). macOS grafts the cryptex at boot and dyld falls back to it (the shared cache's OS cryptex
    path, set by libignition); with ignition_level=1 the graft never runs, so these get a symlink
    /<path> -> /System/Cryptexes/OS/<path> instead"""
    base, out = os.path.join(exp, CRYPTEX_OS), []

    def walk(rel):
        for n in sorted(os.listdir(os.path.join(base, rel))):
            r = os.path.join(rel, n) if rel else n
            if r in (DYLD_REL, DK_DYLD_REL):
                continue
            c, t = os.path.join(base, r), os.path.join(exp, r)
            if not os.path.lexists(t):
                out.append(r)
            elif os.path.isdir(c) and not os.path.islink(c) and os.path.isdir(t) and not os.path.islink(t):
                walk(r)
    walk("")
    return out
DATA_REL = "System/Volumes/Data"


def meta(path, mode, flags=0):
    os.setxattr(path, META, b"v1 mode=0%o uid=0 gid=0 flags=0x%x" % (mode, flags), follow_symlinks=False)


def mkdir_meta(path, flags=0):
    if not os.path.isdir(path):
        os.mkdir(path, 0o755)
    meta(path, 0o40755, flags)


def aside(run, p):
    """move p out of the run root to RUNROOT.aside/<n>-<name> (AGENTS.md: scripts delete nothing)"""
    d = run + ".aside"
    os.makedirs(d, 0o755, exist_ok=True)
    n = 0
    while os.path.lexists(os.path.join(d, "%d-%s" % (n, os.path.basename(p)))):
        n += 1
    t = os.path.join(d, "%d-%s" % (n, os.path.basename(p)))
    os.rename(p, t)
    print("mklayout: moved %s aside to %s (clean up with: tools/trash.sh %s)" % (p, t, t))


def install(src, dst, mode, flags=0, sign_id=None):
    tmp = dst + ".xnu-um-new"
    shutil.copyfile(src, tmp)
    if sign_id:                               # ad-hoc signature like `codesign -s -` (tools/adhoc_sign.py)
        with open(tmp, "rb") as f:
            data = adhoc_sign.sign(f.read(), sign_id)
        with open(tmp, "wb") as f:
            f.write(data)
    os.chmod(tmp, (mode & 0o777) | 0o600)       # host bits as the hostfs backend keeps them
    meta(tmp, 0o100000 | mode, flags)
    os.replace(tmp, dst)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("export")
    ap.add_argument("runroot")
    ap.add_argument("--mount-hostfs", required=True)
    ap.add_argument("--info-plist", required=True)
    ap.add_argument("--dyld", choices=("symlink", "copy"), default="symlink")
    ap.add_argument("--fresh", action="store_true")
    a = ap.parse_args()
    exp, run = os.path.abspath(a.export), os.path.abspath(a.runroot)
    if not os.path.isfile(os.path.join(exp, "sbin/launchd")):
        sys.exit("mklayout: %s is not a macOS root export" % exp)
    if run == exp or run.startswith(exp + os.sep):
        sys.exit("mklayout: the run root must be outside the export")
    if a.fresh and os.path.lexists(run):
        old = "%s.old-%s" % (run, time.strftime("%Y%m%d-%H%M%S"))
        os.rename(run, old)
        print("mklayout: moved the previous run root aside; trash it by hand when done: tools/trash.sh %s" % old)
    if not os.path.lexists(run):
        tmp = run + ".new"
        if os.path.lexists(tmp):
            sys.exit("mklayout: %s is left over from an interrupted clone; check it, then: tools/trash.sh %s" % (tmp, tmp))
        # -a keeps modes, times, hard links and the user.xnu-um.* xattrs; reflink keeps it metadata-only
        subprocess.run(["cp", "-a", "--reflink=always", exp, tmp], check=True)
        os.rename(tmp, run)
        print("mklayout: cloned %s -> %s" % (exp, run))

    # 1. System/Library/dyld
    d = os.path.join(run, DYLD_REL)
    if os.path.isdir(d) and not os.path.islink(d) and a.dyld == "symlink":
        sys.exit("mklayout: %s is a directory (an earlier --dyld copy); check it, then: tools/trash.sh %s" % (d, d))
    if a.dyld == "symlink":                   # overwrite in place (os.replace), nothing deleted
        os.symlink(DYLD_TARGET, d + ".xnu-um-new")    # hostfs symlinks carry no metadata (mode 0755, root)
        os.replace(d + ".xnu-um-new", d)
    else:
        if os.path.lexists(d) and not os.path.isdir(d):
            aside(run, d)                                     # (re)fills the directory in place: cp overwrites the copies
        src = os.path.join(run, CRYPTEX_DYLD)
        mkdir_meta(d, 0x80000)                # SF_RESTRICTED, like the rest of /System
        for n in sorted(os.listdir(src)):
            s = os.path.join(src, n)
            if os.path.isfile(s) and not os.path.islink(s):
                subprocess.run(["cp", "-a", "--reflink=always", s, os.path.join(d, n)], check=True)
    if not os.path.isfile(os.path.join(run, DYLD_REL, "dyld_shared_cache_x86_64h")):
        sys.exit("mklayout: %s does not lead to the x86_64h shared cache" % DYLD_REL)

    # 1b. P-CS3: the DriverKit shared cache and the cryptex-only files (symlinks; replaced in place, nothing deleted)
    links = [(DK_DYLD_REL, DK_DYLD_TARGET)] + [(r, "/System/Cryptexes/OS/" + r) for r in cryptex_only(run)]
    for rel, target in links:
        p = os.path.join(run, rel)
        os.symlink(target, p + ".xnu-um-new")
        os.replace(p + ".xnu-um-new", p)
    print("mklayout: %s + %d cryptex-only paths linked into the OS cryptex" % (DK_DYLD_REL, len(links) - 1))

    # 2. /Library/Filesystems/hostfs.fs
    b = os.path.join(run, "Library/Filesystems/hostfs.fs")
    for p in (b, b + "/Contents", b + "/Contents/Resources"):
        mkdir_meta(p)
    install(a.info_plist, b + "/Contents/Info.plist", 0o644)
    # the linker's signature (ld -adhoc_codesign) is replaced: AMFI logs "no CMS blob / Unrecoverable CT
    # signature issue" for it; tools/adhoc_sign.py writes CodeDirectory + requirements + an empty CMS wrapper
    install(a.mount_hostfs, b + "/Contents/Resources/mount_hostfs", 0o755, sign_id="org.xnu-um.mount_hostfs")
    # 3. System/Volumes/Data: a mount point. The export has a symlink to the root there (hostfs-import); a
    # mount(2) on it would follow it onto /. mount_hostfs mounts host export 1 (the run root again, see
    # tools/run-macos.sh) on this directory right after mount-phase-2's rw update of /, so the Data volume has a
    # real mount (f_mntfromname "hostfs1") as applekeystored and the volume-group lookups expect.
    dv = os.path.join(run, DATA_REL)
    if os.path.islink(dv):
        aside(run, dv)                        # the symlink to the root, moved out of the run root
    mkdir_meta(dv)
    # 4. writable subtrees for sealed=1
    rw, missing = [], []
    with open(os.path.join(run, "usr/share/firmlinks"), "rb") as f:
        targets = [ln.split(b"\t", 1)[0].decode() for ln in f.read().splitlines() if ln.strip()]
    vols = os.path.join(run, "System/Volumes")
    targets += ["/System/Volumes/" + n for n in sorted(os.listdir(vols)) if n not in SEALED_VOLUMES]
    for r in PREBOOT_RW_DIRS:
        p = os.path.join(run, r)
        if not os.path.isdir(p):
            os.mkdir(p, 0o755)
        meta(p, 0o40705)
        targets.append("/" + r)
    for t in targets:
        p = os.path.join(run, t.lstrip("/"))
        if os.path.isdir(p) and not os.path.islink(p):
            os.setxattr(p, RW, b"1", follow_symlinks=False)
            rw.append(t)
        elif not os.path.islink(p):
            missing.append(t)
    print("mklayout: %s on %d directories%s" % (RW, len(rw), (" (absent: %s)" % " ".join(missing)) if missing else ""))
    # 5. a standard local user: user, uid 501, staff, no password (guiuser.py; GUI_USER=0 leaves it out)
    if os.environ.get("GUI_USER", "1") == "1":
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import guiuser
        print("mklayout: " + guiuser.add(exp, run, lambda rel: os.path.join(run, rel)))
    print("mklayout: %s ready (System/Library/dyld: %s; hostfs.fs installed)" % (run, a.dyld))


if __name__ == "__main__":
    main()
