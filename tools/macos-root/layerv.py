#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""layerv.py: versioned overlay layers: $M/layer/<name>-<stamp> directories, $M/layer/<name> a symlink to the current one.

usage: layerv.py migrate MDIR NAME     (MDIR as the containers see it, e.g. /k/macos26; run via `mkroot.sh layermigrate`)
       layerv.py list MDIR

migrate (one-time, for a layer built before versioning, where $M/layer/NAME is a directory):
- renames $M/layer/NAME to $M/layer/NAME-<stamp> (stamp = its ctime) and right after that makes $M/layer/NAME a
  relative symlink to it. Overlays mounted on the directory keep it (a mount holds the directory, not the path);
- rewrites every $M/ovl/*/lowers that names $M/layer/NAME so that it names NAME-<stamp> instead (the same
  directory, so those uppers keep exactly the layer they were made on, also after the next symlink swap);
- writes a lowers file for an upper that has none yet (made before NAME over the export).
Run again (NAME already a symlink), it only re-pins uppers that name the symlink path (a boot that started during
the migration); do that before the first `mkroot.sh layer` switches the symlink.
New boots resolve $M/layer/NAME once at start (tools/run-macos.sh records the resolved path), so a later
`mkroot.sh layer` (a new NAME-<stamp> directory plus a symlink swap) never changes a layer under a running or
pinned overlay. Renames and new files only; nothing is deleted (AGENTS.md).
list: every entry of $M/layer (symlink target or directory) and how many uppers ($M/ovl/*/lowers) pin each.
The lowers paths are container paths (/k/...): run this in a container that mounts the folder that holds this repo at /k.
"""
import os, sys, time


def write_atomic(path, text):
    tmp = path + ".xnu-um-new"
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, path)


def migrate(mdir, name):
    layer = os.path.join(mdir, "layer", name)
    if os.path.islink(layer):
        # again after the migration: re-pins uppers that a boot started before it pinned to the symlink path.
        # Correct only until the symlink is first switched to a new build (then they were made on the old one)
        vrel = os.readlink(layer)
        print("layerv: %s is already a symlink (-> %s); re-pinning uppers that name the symlink" % (layer, vrel))
    elif not os.path.isdir(layer):
        sys.exit("layerv: no %s" % layer)
    else:
        vrel = "%s-%s" % (name, time.strftime("%Y%m%d-%H%M%S", time.localtime(os.stat(layer).st_ctime)))
        if os.path.lexists(os.path.join(mdir, "layer", vrel)):
            sys.exit("layerv: %s exists" % os.path.join(mdir, "layer", vrel))
        tmp = layer + ".xnu-um-new"
        os.symlink(vrel, tmp)             # prepared first: the path is missing only between the two renames
        os.rename(layer, os.path.join(mdir, "layer", vrel))
        os.rename(tmp, layer)
        print("layerv: %s -> %s" % (layer, vrel))
    vabs = os.path.join(mdir, "layer", vrel)
    ovl = os.path.join(mdir, "ovl")
    n_re, n_new = 0, 0
    for o in sorted(os.listdir(ovl)) if os.path.isdir(ovl) else []:
        od = os.path.join(ovl, o)
        lf, up = os.path.join(od, "lowers"), os.path.join(od, "upper")
        if os.path.islink(od) or not os.path.isdir(od):
            continue
        if os.path.isfile(lf):
            parts = open(lf).read().strip().split(":")
            new = [vabs if p == layer else p for p in parts]
            if new != parts:
                write_atomic(lf, ":".join(new) + "\n")
                n_re += 1
        elif os.path.isdir(up) and os.listdir(up):
            write_atomic(lf, "%s:%s\n" % (vabs, os.path.join(mdir, "root")))
            n_new += 1
    print("layerv: %d lowers file(s) re-pinned to %s, %d written for older uppers" % (n_re, vrel, n_new))


def list_(mdir):
    ld = os.path.join(mdir, "layer")
    pins = {}
    od = os.path.join(mdir, "ovl")
    for o in sorted(os.listdir(od)) if os.path.isdir(od) else []:
        lf = os.path.join(od, o, "lowers")
        if os.path.isfile(lf):
            for p in open(lf).read().strip().split(":"):
                pins.setdefault(os.path.basename(p), []).append(o)
    for n in sorted(os.listdir(ld)):
        p = os.path.join(ld, n)
        if os.path.islink(p):
            print("%-34s -> %s" % (n, os.readlink(p)))
        elif os.path.isdir(p):
            print("%-34s dir, pinned by %d upper(s)" % (n, len(pins.get(n, []))))


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "migrate":
        migrate(os.path.abspath(sys.argv[2]), sys.argv[3])
    elif len(sys.argv) == 3 and sys.argv[1] == "list":
        list_(os.path.abspath(sys.argv[2]))
    else:
        sys.exit(__doc__.split("\n\n")[1])


if __name__ == "__main__":
    main()
