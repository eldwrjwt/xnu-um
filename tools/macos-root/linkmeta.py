#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""linkmeta.py: check (and repair) the Darwin metadata of hard-linked objects against the installer payload.

usage: linkmeta.py PAYLOADV2_DIR [--mtree FILE]... [--root DIR]... [--ref-mtree FILE] [--fix] [--all]

Reference: payloadv2/fixup.manifest (the Apple Archive with the final metadata of every system-volume object). A
hard-link group shares one HLC; only its first name (HLO 0) carries UID/GID/MOD/FLG, the other names are bare
{TYP, PAT, HLC, HLO} records, so every name of the group is resolved to the group's first record.

  --mtree FILE   check the lines of FILE (stage/system.mtree, stage/cryptex-*.mtree, stage/all.mtree) for
                 hard-link names, and every line for a leftover UF_COMPRESSED (the export's data is always
                 decompressed); with --fix, rewrite FILE (temp file + rename) with the reference uid/gid/mode/flags.
  --root DIR     a hostfs tree (macos26/root or a run root): for every regular file with st_nlink > 1, compare
                 user.xnu-um.meta (one record per inode) with the reference of each of its names that the
                 manifest knows, and check that all such names agree. With --fix, set mode/uid/gid/flags in the
                 record (other fields such as btime/rdev are kept). --all: check every object the manifest names,
                 not only multi-link inodes. --ref-mtree FILE (stage/all.mtree, after --mtree --fix): reference
                 for names the system payload does not have (cryptex and Data-template hard links).
Exit status 1 if a mismatch is left (always 0 after a successful --fix).
"""
import argparse, os, re, stat, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import stage, yaa  # noqa: E402
from payload2stage import meta_of  # noqa: E402

META = "user.xnu-um.meta"


def load_ref(payloadv2):
    recs = {}
    for e, _ in yaa.entries(yaa.open_stream(os.path.join(payloadv2, "fixup.manifest"))):
        recs[e.get("PAT", b"").decode("utf-8", "surrogateescape")] = e
    primary = {e.get("HLC"): e for e in recs.values() if "HLC" in e.fields and "MOD" in e.fields}
    ref, links = {}, set()
    for rel, e in recs.items():
        if "MOD" not in e.fields:
            if e.get("HLC") not in primary:
                continue                        # no metadata at all (not seen in this payload)
            e = primary[e.get("HLC")]
        if "HLC" in e.fields:
            links.add(rel)
        ref[rel] = meta_of(e)
    return ref, links


def parse_meta(b):
    d = {}
    for tok in b.decode().split()[1:]:
        k, _, v = tok.partition("=")
        d[k] = v
    return d


def fmt_meta(old, mode, uid, gid, flags):
    d = parse_meta(old) if old else {}
    d.update(mode="0%o" % mode, uid=str(uid), gid=str(gid), flags="0x%x" % flags)
    order = ["mode", "uid", "gid", "flags"] + [k for k in d if k not in ("mode", "uid", "gid", "flags")]
    return ("v1 " + " ".join("%s=%s" % (k, d[k]) for k in order)).encode()


def cint(v):
    """C-style literal as user.xnu-um.meta writes it: 0x.. hex, 0.. octal, else decimal"""
    if v[:2] in ("0x", "0X"):
        return int(v, 16)
    return int(v, 8) if v.startswith("0") and len(v) > 1 else int(v)


def meta_tuple(d):
    return tuple(cint(d.get(k, "0")) for k in ("mode", "uid", "gid", "flags"))


def show(t):
    return "mode=0%o uid=%d gid=%d flags=0x%x" % t


def do_mtree(path, ref, links, fix):
    enc = {"./" + stage.vis(r.encode("utf-8", "surrogateescape")): r for r in links}
    out, bad = [], 0
    with open(path) as f:
        for line in f:
            name = line.split(" ", 1)[0]
            r = enc.get(name)
            mc = re.search(r" flags=(\S*)compressed,?", line)
            if mc and r is None:
                # data in the export is always decompressed, so UF_COMPRESSED must not survive (apfsx.py gave it
                # back to the second name of a decompressed hard-link group)
                fl = re.search(r" flags=(\S+)", line).group(1).split(",")
                fl = [x for x in fl if x != "compressed"] or ["none"]
                bad += 1
                if bad <= 5:
                    print("linkmeta: %s: %s: drop UF_COMPRESSED" % (path, name))
                line = re.sub(r" flags=\S+", " flags=" + ",".join(fl), line, count=1)
            if r is not None and " type=link" not in line:
                mode, uid, gid, flags = ref[r]
                m = re.search(r" uid=(\d+) gid=(\d+) mode=([0-7]+) flags=(\S+)", line)
                want = " uid=%d gid=%d mode=%04o flags=%s" % (uid, gid, stat.S_IMODE(mode), stage.flag_names(flags))
                if m and m.group(0) != want:
                    bad += 1
                    if bad <= 5:
                        print("linkmeta: %s: /%s:%s, payload:%s" % (path, r, m.group(0), want))
                    line = line[:m.start()] + want + line[m.end():]
            out.append(line)
    print("linkmeta: %s: %d hard-link line(s) differ from the payload or keep UF_COMPRESSED%s" %
          (path, bad, ", fixed" if fix and bad else ""))
    if fix and bad:
        tmp = path + ".linkmeta-new"
        with open(tmp, "w") as f:
            f.writelines(out)
        os.replace(tmp, path)
        return 0
    return bad


def mtree_ref(path, names):
    """uid/gid/mode/flags of the given names from an mtree (stage.py format)"""
    enc = {"./" + stage.vis(r.encode("utf-8", "surrogateescape")): r for r in names}
    bits = {nm: b for b, nm in stage.FLAG_BITS}
    ifmt = {v: k for k, v in stage.TYPES.items()}
    out = {}
    with open(path) as f:
        for line in f:
            name, _, rest = line.rstrip("\n").partition(" ")
            r = enc.get(name)
            if r is None:
                continue
            kv = dict(t.partition("=")[::2] for t in rest.split())
            fl = 0
            for nm in kv.get("flags", "none").split(","):
                fl |= 0 if nm == "none" else bits.get(nm) or int(nm, 16)
            out[r] = (ifmt[kv["type"]] | int(kv["mode"], 8), int(kv["uid"]), int(kv["gid"]), fl & ~0x20)
    return out


def do_root(root, ref, fix, check_all, ref_mtree=None):
    groups = {}
    for dp, dns, fns in os.walk(root):
        rd = os.path.relpath(dp, root)
        if rd == ".xnu-um" or rd.startswith(".xnu-um/"):
            dns[:] = []
            continue
        for n in fns:
            p = os.path.join(dp, n)
            st = os.lstat(p)
            if not stat.S_ISREG(st.st_mode) or (st.st_nlink < 2 and not check_all):
                continue
            rel = os.path.normpath(os.path.join(rd, n))
            groups.setdefault((st.st_dev, st.st_ino), []).append(rel)
    if ref_mtree:
        extra = mtree_ref(ref_mtree, [r for v in groups.values() for r in v if r not in ref])
        ref = dict(ref)
        ref.update(extra)
    bad = nolink = noref = conflict = modebad = 0
    for names in groups.values():
        refs = {ref[r] for r in names if r in ref}
        if not refs:
            noref += 1
            continue
        if len(refs) > 1:
            conflict += 1
            print("linkmeta: %s: names of one inode disagree in the payload: %s" % (root, names))
            continue
        want = refs.pop()
        p = os.path.join(root, names[0])
        try:
            old = os.getxattr(p, META, follow_symlinks=False)
        except OSError:
            old = None
        have = meta_tuple(parse_meta(old)) if old else None
        if have is None:
            nolink += 1
        if have != want:
            bad += 1
            modebad += have is None or have[0] != want[0]
            if bad <= 8:
                print("linkmeta: %s: /%s (%d names): %s, payload %s" %
                      (root, names[0], len(names), show(have) if have else "no meta", show(want)))
            if fix:
                os.setxattr(p, META, fmt_meta(old, *want), follow_symlinks=False)
    names_n = sum(len(v) for v in groups.values())
    print("linkmeta: %s: %d inodes (%d names) checked, %d differ from the reference%s (%d in mode), %d without "
          "meta, %d without a reference, %d reference conflicts" %
          (root, len(groups), names_n, bad, " (fixed)" if fix and bad else "", modebad, nolink, noref, conflict))
    return 0 if fix else bad + conflict


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("payloadv2")
    ap.add_argument("--mtree", action="append", default=[])
    ap.add_argument("--root", action="append", default=[])
    ap.add_argument("--ref-mtree")
    ap.add_argument("--fix", action="store_true")
    ap.add_argument("--all", action="store_true")
    a = ap.parse_args()
    ref, links = load_ref(a.payloadv2)
    print("linkmeta: payload: %d objects with metadata, %d hard-link names" % (len(ref), len(links)))
    bad = 0
    for m in a.mtree:
        bad += do_mtree(m, ref, links, a.fix)
    for r in a.root:
        bad += do_root(r, ref, a.fix, a.all, a.ref_mtree)
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
