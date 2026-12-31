#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""payload2stage.py PAYLOADV2_DIR STAGE MTREE [-j N]

Turn the macOS installer system payload (AssetData/payloadv2 of the MobileAsset zip) into a staging tree
for tools/hostfs-import (see stage.py):
  payload.NNN      pbzx-wrapped Apple Archive chunks, each starting at an entry boundary; entries carry
                   TYP PAT UID GID MOD FLG MTM [XAT] [DAT] (data stored plain; FLG's UF_COMPRESSED and
                   AFT/AFR only tell the installer how to re-compress) -> processed in parallel
  links.txt        hard links: '=SRC' then '+DST' lines (each DST is another name of the last SRC)
  fixup.manifest   pbzx Apple Archive with the final metadata of every object (incl. hard-link names and
                   the Data-volume firmlink directories); used for objects the payload does not contain
  firmlinks_payload / data_payload / prepare_payload: not needed (firmlink dirs are in fixup.manifest)
Writes STAGE/..., MTREE (flat mtree with uid/gid/mode/flags of every object).
"""
import argparse, glob, multiprocessing, os, stat, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import stage, yaa  # noqa: E402

UF_COMPRESSED = 0x20
SF_FIRMLINK = 0x800000
IFMT = {ord("D"): stat.S_IFDIR, ord("F"): stat.S_IFREG, ord("L"): stat.S_IFLNK, ord("B"): stat.S_IFBLK,
        ord("C"): stat.S_IFCHR, ord("P"): stat.S_IFIFO, ord("S"): stat.S_IFSOCK}
SKIP_XATTRS = {"com.apple.fs.firmlink"}     # APFS-internal; hostfs has no firmlinks


def meta_of(e):
    t = e.get("TYP")
    mode = IFMT[t] | (e.get("MOD", 0o755 if t == ord("D") else 0o644) & 0o7777)
    flags = e.get("FLG", 0) & ~(UF_COMPRESSED | SF_FIRMLINK)
    return mode, e.get("UID", 0), e.get("GID", 0), flags


def link_meta_entry(fix, primary, dst, src):
    """fixup.manifest record holding the metadata of hard-link name dst (another name of src)"""
    for rel in (dst, src):
        e = fix.get(rel, (None,))[0]
        if e is None:
            continue
        if "MOD" in e.fields:
            return e
        if e.get("HLC") in primary:
            return primary[e.get("HLC")]
    raise SystemExit("payload2stage: no metadata for hard link /%s (-> /%s)" % (dst, src))


def xattrs_of(e, take):
    if "XAT" not in e.fields:
        return {}
    return {k: v for k, v in yaa.parse_xat(take("XAT")) if k not in SKIP_XATTRS}


def work(args):
    path, root, mt = args
    st = stage.Stage(root, mt)
    dirs = []
    seen = []
    for e, take in yaa.entries(yaa.open_stream(path)):
        if "YOP" in e.fields:
            raise SystemExit("%s: patch/operation entries (YOP) are not supported" % path)
        rel = e.get("PAT", b"").decode("utf-8", "surrogateescape")
        mode, uid, gid, flags = meta_of(e)
        order = [k for k, _ in e.blobs]
        late_xat = "XAT" in order and "DAT" in order and order.index("XAT") > order.index("DAT")
        xa = {} if late_xat else xattrs_of(e, take)
        fmt = stat.S_IFMT(mode)
        if fmt == stat.S_IFDIR:
            st.add(rel, mode, uid, gid, flags, xattrs=xa)
            if "MTM" in e.fields:
                dirs.append((rel, e.fields["MTM"]))
        elif fmt == stat.S_IFLNK:
            st.add(rel, mode, uid, gid, flags, link=e.get("LNK", b""))
        elif fmt == stat.S_IFREG:
            st.add(rel, mode, uid, gid, flags, mtime_ns=e.get("MTM"), xattrs=xa,
                   src=(lambda f: take("DAT", f)) if e.get("DAT") else None)
            if late_xat:
                lx = xattrs_of(e, take)
                if lx:
                    st.xattrs(st.path(rel)[0], lx)
        else:
            st.add(rel, mode, uid, gid, flags, xattrs=xa, rdev=e.get("DEV"))
        seen.append(rel)
    st.close()
    return path, st.stats, dirs, seen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("payloadv2")
    ap.add_argument("stage")
    ap.add_argument("mtree")
    ap.add_argument("-j", type=int, default=os.cpu_count())
    a = ap.parse_args()
    chunks = sorted(glob.glob(os.path.join(a.payloadv2, "payload.[0-9][0-9][0-9]")))
    if not chunks:
        sys.exit("no payload.NNN in %s" % a.payloadv2)
    os.makedirs(a.stage, exist_ok=True)
    parts = [(c, a.stage, a.mtree + ".part%03d" % i) for i, c in enumerate(chunks)]
    total = {}
    dirs = []
    seen = set()
    with multiprocessing.Pool(a.j) as pool:
        for path, stats, d, s in pool.imap_unordered(work, parts):
            for k, v in stats.items():
                total[k] = total.get(k, 0) + v
            dirs += d
            seen.update(s)
            print("payload2stage: %s done" % os.path.basename(path), flush=True)
    # final metadata (fixup.manifest) + hard links (links.txt)
    fix = {}
    for e, take in yaa.entries(yaa.open_stream(os.path.join(a.payloadv2, "fixup.manifest"))):
        rel = e.get("PAT", b"").decode("utf-8", "surrogateescape")
        fix[rel] = (e, xattrs_of(e, take))
    # A hard-link group shares one HLC; only its first name (HLO 0) carries UID/GID/MOD/FLG. The other names are
    # bare {TYP, PAT, HLC, HLO} records, which meta_of() would turn into mode 0644 / flags 0: since the hostfs
    # metadata lives on the (shared) inode, that made every hard-linked executable non-executable.
    primary = {e.get("HLC"): e for e, _ in fix.values() if "HLC" in e.fields and "MOD" in e.fields}
    st = stage.Stage(a.stage, a.mtree + ".links")
    src = None
    nlinks = 0
    with open(os.path.join(a.payloadv2, "links.txt"), encoding="utf-8", errors="surrogateescape") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("="):
                src = line[1:]
            elif line.startswith("+"):
                dst = line[1:]
                e = link_meta_entry(fix, primary, dst, src)
                mode, uid, gid, flags = meta_of(e)
                st.add(dst, mode, uid, gid, flags, hardlink_to=src)
                seen.add(dst)
                nlinks += 1
    extra = []
    for rel, (e, xa) in fix.items():
        if rel in seen:
            continue
        mode, uid, gid, flags = meta_of(e)
        fmt = stat.S_IFMT(mode)
        if fmt == stat.S_IFDIR:
            st.add(rel, mode, uid, gid, flags, xattrs=xa)
        elif fmt == stat.S_IFLNK:
            st.add(rel, mode, uid, gid, flags, link=e.get("LNK", b""))
        else:
            print("payload2stage: warning: /%s in fixup.manifest but not in the payload" % rel, file=sys.stderr)
            continue
        extra.append(rel)
    for rel, mt in sorted(dirs, key=lambda x: -x[0].count("/")):
        st.set_dir_times(rel, mt)
    st.close()
    with open(a.mtree, "w") as out:
        out.write("#mtree\n")
        for _, _, p in parts:
            with open(p) as f:
                for line in f:
                    if not line.startswith("#"):
                        out.write(line)
        with open(a.mtree + ".links") as f:
            for line in f:
                if not line.startswith("#"):
                    out.write(line)
    # the per-chunk parts and the links part stay next to MTREE (nothing is deleted here, AGENTS.md)
    print("payload2stage: parts kept: %s.part*, %s.links (clean up with tools/trash.sh)" % (a.mtree, a.mtree))
    print("payload2stage: " + " ".join("%s=%d" % kv for kv in sorted(total.items())) +
          " links=%d fixup_only=%d" % (nlinks, len(extra)))
    print("payload2stage: fixup-only objects: " + ", ".join("/" + x for x in extra[:40]))


if __name__ == "__main__":
    main()
