#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""mklayer.py: the xnu-um additions to a macOS root export as a thin overlayfs layer (P-MR4).

usage: mklayer.py EXPORT LAYER --mount-hostfs BIN --info-plist PLIST [--gpu-bundle UMMetal.bundle]

Writes into LAYER (a new or existing directory, never into EXPORT) what mklayout.py puts into a full reflink clone:
System/Library/dyld (symlink into the OS cryptex), the P-CS3 symlinks (DriverKit shared cache, cryptex-only files),
Library/Filesystems/hostfs.fs (Info.plist + ad-hoc signed
mount_hostfs), System/Volumes/Data as an empty directory (the Data mount point; in EXPORT it is a symlink to the
root), and the user.xnu-um.rw marks of the sealed=1 writable subtrees (plus
System/Volumes/Preboot/com.apple.security.cryptexd, created as one).
With --gpu-bundle, drivers/UMMetal's UMMetal.bundle (our code, built by its build.sh, ad-hoc signed by the linker)
as /Library/GPUBundles/UMMetal.bundle, root:wheel, where Metal loads UMGPU's MetalPluginName from.
Also the keyboard type of UMHID's keyboard (/Library/Preferences/com.apple.keyboardtype.plist, ANSI) and one standard local user (guiuser.py: user, uid 501, staff, /Users/user, no password; GUI_USER=0 leaves it out). tools/run-macos.sh OVL=<name> then mounts
  lowerdir=LAYER:EXPORT, upperdir=<per-run>, workdir=<per-run>   (tools/macos-root/ovl-exec.sh)
so every run shares EXPORT's inodes (one host page cache for the dyld cache, frameworks and executables across all
concurrent VMs) and a new run costs an empty directory instead of a 26 GB reflink clone.

overlayfs takes a merged directory's attributes and xattrs from the topmost layer that has it, so every directory
this script creates on the way to an addition is a copy of EXPORT's directory: same user.* xattrs (hostfs
metadata user.xnu-um.meta and Darwin xattrs user.xnu-um.x.*), mode and times. A layer directory over a non-
directory in EXPORT (System/Volumes/Data) hides it. Re-running is idempotent (files are overwritten in place,
nothing is deleted). A new LAYER or a changed EXPORT invalidates existing upper directories built on top of them
(overlayfs records the lower origin in each copied-up object): start runs again with a fresh upper (OVL_FRESH=1).
"""
import argparse, os, stat, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import mklayout  # noqa: E402
import guiuser  # noqa: E402

DIR_SKIP_XATTRS = ("security.", "trusted.", "user.overlay.")


def copy_dir_attrs(src, dst):
    st = os.lstat(src)
    for k in os.listxattr(src, follow_symlinks=False):
        if k.startswith(DIR_SKIP_XATTRS):
            continue
        os.setxattr(dst, k, os.getxattr(src, k, follow_symlinks=False), follow_symlinks=False)
    os.chmod(dst, stat.S_IMODE(st.st_mode))
    os.utime(dst, ns=(st.st_atime_ns, st.st_mtime_ns), follow_symlinks=False)


def ensure_dir(exp, layer, rel, new_flags=0):
    """LAYER/rel and its parents as directories mirroring EXPORT's (or new, with hostfs metadata)"""
    cur_e, cur_l = exp, layer
    for part in [p for p in rel.split("/") if p]:
        cur_e, cur_l = os.path.join(cur_e, part), os.path.join(cur_l, part)
        if not os.path.isdir(cur_l) or os.path.islink(cur_l):
            if os.path.lexists(cur_l):
                sys.exit("mklayer: %s exists and is not a directory; check it" % cur_l)
            os.mkdir(cur_l, 0o755)
            if os.path.isdir(cur_e) and not os.path.islink(cur_e):
                copy_dir_attrs(cur_e, cur_l)
            else:
                mklayout.meta(cur_l, 0o40755, new_flags)
    return cur_l


GPU_BUNDLE_REL = "Library/GPUBundles/UMMetal.bundle"


def gpu_bundle(exp, lay, src):
    exe = os.path.join(src, "Contents/MacOS/UMMetal")
    if not os.path.isfile(os.path.join(src, "Contents/Info.plist")) or not os.path.isfile(exe):
        sys.exit("mklayer: %s is not a built UMMetal.bundle (drivers/UMMetal/build.sh)" % src)
    n = 0
    for dp, dn, fn in os.walk(src):
        rel = os.path.relpath(dp, src)
        d = ensure_dir(exp, lay, GPU_BUNDLE_REL if rel == "." else os.path.join(GPU_BUNDLE_REL, rel))
        for f in fn:
            p = os.path.join(dp, f)
            if os.path.islink(p) or not os.path.isfile(p):
                sys.exit("mklayer: %s: only regular files are installed" % p)
            mklayout.install(p, os.path.join(d, f), 0o755 if os.access(p, os.X_OK) else 0o644)
            n += 1
    return "/%s: %d files from %s" % (GPU_BUNDLE_REL, n, src)


UMHID_KEYBOARD = (0x0001, 0x1209, 0)      # product, vendor, country code (UMHIDDevice.cpp)
KEYBOARD_TYPE_ANSI = 40


def keyboard_type(exp, lay):
    import plistlib
    rel = "Library/Preferences/com.apple.keyboardtype.plist"
    if os.path.lexists(os.path.join(exp, rel)):
        sys.exit("mklayer: %s exists in the export; merge it instead" % rel)
    d = ensure_dir(exp, lay, os.path.dirname(rel))
    prod, vend, cc = UMHID_KEYBOARD
    kt = {"%d-%d-%d" % (prod, vend, cc): KEYBOARD_TYPE_ANSI, "%d-%d-%d" % (vend, prod, cc): KEYBOARD_TYPE_ANSI}
    p = os.path.join(d, os.path.basename(rel))
    tmp = p + ".xnu-um-new"
    with open(tmp, "wb") as f:
        plistlib.dump({"keyboardtype": kt}, f, fmt=plistlib.FMT_XML)
    os.chmod(tmp, 0o644)
    guiuser.meta(tmp, 0o100644)
    os.replace(tmp, p)
    return "/%s: keyboardtype %s (ANSI)" % (rel, " ".join(sorted(kt)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("export")
    ap.add_argument("layer")
    ap.add_argument("--mount-hostfs", required=True)
    ap.add_argument("--info-plist", required=True)
    ap.add_argument("--gpu-bundle", help="UMMetal.bundle (drivers/UMMetal/build.sh output)")
    a = ap.parse_args()
    exp, lay = os.path.abspath(a.export), os.path.abspath(a.layer)
    if not os.path.isfile(os.path.join(exp, "sbin/launchd")):
        sys.exit("mklayer: %s is not a macOS root export" % exp)
    if lay == exp or lay.startswith(exp + os.sep) or exp.startswith(lay + os.sep):
        sys.exit("mklayer: the layer must be outside the export")
    os.makedirs(lay, 0o755, exist_ok=True)
    copy_dir_attrs(exp, lay)                  # the root directory itself
    # 1. System/Library/dyld -> the OS cryptex's dyld directory
    d = os.path.join(ensure_dir(exp, lay, "System/Library"), "dyld")
    if not os.path.isfile(os.path.join(exp, mklayout.CRYPTEX_DYLD, "dyld_shared_cache_x86_64h")):
        sys.exit("mklayer: %s has no x86_64h shared cache in %s" % (exp, mklayout.CRYPTEX_DYLD))
    os.symlink(mklayout.DYLD_TARGET, d + ".xnu-um-new")
    os.replace(d + ".xnu-um-new", d)
    # 1b. P-CS3: DriverKit shared cache + the OS cryptex's files that the root lacks (mklayout.cryptex_only)
    if not os.path.isdir(os.path.join(exp, mklayout.CRYPTEX_OS, mklayout.DK_DYLD_REL)):
        sys.exit("mklayer: %s has no DriverKit shared cache in the OS cryptex" % exp)
    links = [(mklayout.DK_DYLD_REL, mklayout.DK_DYLD_TARGET)] + \
        [(r, "/System/Cryptexes/OS/" + r) for r in mklayout.cryptex_only(exp)]
    for rel, target in links:
        p = os.path.join(ensure_dir(exp, lay, os.path.dirname(rel)), os.path.basename(rel))
        os.symlink(target, p + ".xnu-um-new")
        os.replace(p + ".xnu-um-new", p)
    print("mklayer: %s + %d cryptex-only paths linked into the OS cryptex" % (mklayout.DK_DYLD_REL, len(links) - 1))
    # 2. Library/Filesystems/hostfs.fs
    b = ensure_dir(exp, lay, "Library/Filesystems/hostfs.fs/Contents/Resources")
    c = os.path.dirname(b)
    mklayout.install(a.info_plist, c + "/Info.plist", 0o644)
    mklayout.install(a.mount_hostfs, b + "/mount_hostfs", 0o755, sign_id="org.xnu-um.mount_hostfs")
    # 3. System/Volumes/Data: a directory over EXPORT's symlink to the root (the mount point of hostfs export 1)
    dv = os.path.join(ensure_dir(exp, lay, "System/Volumes"), "Data")
    if not os.path.isdir(dv):
        if os.path.lexists(dv):
            sys.exit("mklayer: %s exists and is not a directory; check it" % dv)
        os.mkdir(dv, 0o755)
    mklayout.meta(dv, 0o40755)
    # 4. sealed=1 writable subtrees: the firmlink targets, System/Volumes/* except Preboot, and PREBOOT_RW_DIRS
    #    (as mklayout.py)
    with open(os.path.join(exp, "usr/share/firmlinks"), "rb") as f:
        targets = [ln.split(b"\t", 1)[0].decode() for ln in f.read().splitlines() if ln.strip()]
    vols = sorted(set(os.listdir(os.path.join(exp, "System/Volumes"))) | {"Data"})
    targets += ["/System/Volumes/" + n for n in vols if n not in mklayout.SEALED_VOLUMES]
    rw, missing = [], []
    for r in mklayout.PREBOOT_RW_DIRS:        # new directories (cryptexd's Preboot state), own writable subtrees
        os.makedirs(os.path.join(ensure_dir(exp, lay, os.path.dirname(r)), os.path.basename(r)), 0o755, exist_ok=True)
        mklayout.meta(os.path.join(lay, r), 0o40705)
        os.setxattr(os.path.join(lay, r), mklayout.RW, b"1", follow_symlinks=False)
        rw.append("/" + r)
    for t in targets:
        rel = t.lstrip("/")
        e = os.path.join(exp, rel)
        if rel != mklayout.DATA_REL and (not os.path.isdir(e) or os.path.islink(e)):
            missing.append(t)
            continue
        p = ensure_dir(exp, lay, rel)
        os.setxattr(p, mklayout.RW, b"1", follow_symlinks=False)
        rw.append(t)
    # 5. a standard local user: user, uid 501, gid 20 staff, /Users/user, no password (guiuser.py)
    if os.environ.get("GUI_USER", "1") == "1":
        print("mklayer: " + guiuser.add(exp, lay, lambda rel: ensure_dir(exp, lay, rel)))
    # 6. the keyboard type of UMHID's keyboard (drivers/UMDisplay/hid/UMHIDDevice.cpp: vendor 0x1209 = 4617, product
    #    0x0001, country code 0) as ANSI (40), the stock record SystemAdministration's SACWriteKeyboardType keeps in
    #    /Library/Preferences/com.apple.keyboardtype.plist (key "%d-%d-%d" = product-vendor-country, as on a Mac:
    #    "591-1452-0"). Without it Keyboard Setup Assistant opens in every session ("Your xnu-um device cannot be
    #    identified"). The swapped order is recorded too; a key for a device that does not exist is never read
    print("mklayer: " + keyboard_type(exp, lay))
    # 7. UMMetal.bundle (metal agent): every file of the bundle, root:wheel, executables 0755
    if a.gpu_bundle:
        print("mklayer: " + gpu_bundle(exp, lay, os.path.abspath(a.gpu_bundle)))
    n = sum(len(fs) + len(ds) for _, ds, fs in os.walk(lay))
    print("mklayer: %s: %s on %d directories%s; %d objects in the layer" %
          (lay, mklayout.RW, len(rw), (" (absent: %s)" % " ".join(missing)) if missing else "", n))


if __name__ == "__main__":
    main()
