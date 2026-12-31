#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""ridiff.py PATCH OUTDIR  -- apply an Apple RIDIFF10 "raw image diff" whose base is empty
(the full cryptex images in macOS installers: AssetData/payloadv2/image_patches/cryptex-*).

Format (reverse engineered from the files; header names from blacktop/ipsw hack/extras/RawImageDiff.bt):
  header  'RIDIFF10' u16 variants, u64 flags, u64 control_count, u32 excess_space,
          u64 metadata_off, u64 controls_off, u64 patch_data_off[variants], u64 patch_size
  metadata (pbzx): sha256[32], u64 total_bytes, u64 unknown, u64 extent_count, u64 fork_count,
          extent_count x {u64 offset, u64 size}                      (byte ranges of the output image)
          fork_count  x {u64 size, u64 rsrc_size, u64 variant, u64 extent_index, u64 extent_count,
                         u8 decmpfs_type, ceil(size/64K) x {u64 chunk_offset, u32 chunk_csize}}
  controls (pbzx): control_count x {u64 offset, u64 size}             (one control covering the data)
  patch data (pbzx): the UNCOMPRESSED contents of every fork, in fork order, followed by the raw output
          image with all fork extents cut out, in image order.
A fork is the decmpfs resource fork of one compressed file. The real patcher (libParallelCompression
RawImagePatch, macOS only) re-compresses each fork (type 14 = LZBITMAP, closed) into its extents. We
do not: the image is written with fork extents left as zeros, and OUTDIR/forks.bin + forks.json carry the
uncompressed data keyed by the fork's first physical extent, for apfsx.py to substitute.
Outputs: OUTDIR/image.apfs (sparse), OUTDIR/forks.bin, OUTDIR/forks.json.
"""
import io, json, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pbzx  # noqa: E402


def decode_all(f, off, end):
    f.seek(off)
    return b"".join(pbzx.chunks(io.BytesIO(f.read(end - off))))


def parse(patch):
    f = open(patch, "rb")
    h = f.read(0x3e)
    if h[:8] != b"RIDIFF10":
        sys.exit("not a RIDIFF10 patch")
    variants, flags, ncontrol, excess, md_off, ct_off = struct.unpack_from("<HQQIQQ", h, 8)
    f.seek(8 + struct.calcsize("<HQQIQQ"))
    pdo = struct.unpack("<%dQ" % variants, f.read(8 * variants))
    psize = struct.unpack("<Q", f.read(8))[0]
    if variants != 1:
        sys.exit("variants=%d not supported" % variants)
    md = decode_all(f, md_off, ct_off)
    ct = decode_all(f, ct_off, pdo[0])
    digest = md[:32]
    total, unk, next_, nfork = struct.unpack_from("<4Q", md, 32)
    o = 64
    ext = [struct.unpack_from("<2Q", md, o + 16 * i) for i in range(next_)]
    o += 16 * next_
    forks = []
    for _ in range(nfork):
        size, rsize, var, ei, ec = struct.unpack_from("<5Q", md, o)
        o += 40
        algo = md[o]
        o += 1
        n = (size + 0xFFFF) // 0x10000
        ch = [struct.unpack_from("<QI", md, o + 12 * k) for k in range(n)]
        o += 12 * n
        forks.append({"size": size, "rsrc_size": rsize, "variant": var, "extent_index": ei,
                      "extent_count": ec, "type": algo, "chunks": ch})
    if o != len(md):
        sys.exit("metadata parse mismatch: %d of %d bytes" % (o, len(md)))
    controls = [struct.unpack_from("<2Q", ct, 16 * i) for i in range(ncontrol)]
    return dict(f=f, flags=flags, excess=excess, pdo=pdo[0], psize=psize, digest=digest.hex(), total=total,
                unknown=unk, extents=ext, forks=forks, controls=controls)


def main():
    patch, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    p = parse(patch)
    ext, forks = p["extents"], p["forks"]
    fork_bytes = sum(fk["size"] for fk in forks)
    ext_bytes = sum(s for _, s in ext)
    order = sorted(range(len(ext)), key=lambda i: ext[i][0])
    for a, b in zip(order, order[1:]):
        if ext[a][0] + ext[a][1] > ext[b][0]:
            sys.exit("overlapping extents")
    data_len = sum(s for _, s in p["controls"])
    if data_len != fork_bytes + p["total"] - ext_bytes:
        sys.exit("patch data size %d != forks %d + raw %d" % (data_len, fork_bytes, p["total"] - ext_bytes))
    print("image %d bytes, %d extents (%d bytes), %d forks (%d bytes uncompressed), patch data %d"
          % (p["total"], len(ext), ext_bytes, len(forks), fork_bytes, data_len))
    f = p["f"]
    f.seek(p["pdo"])
    r = pbzx.Reader(f, p["psize"] - p["pdo"])
    # 1. fork data
    with open(os.path.join(out, "forks.bin"), "wb") as fb:
        left = fork_bytes
        while left:
            b = r.read(min(left, 1 << 24))
            if not b:
                sys.exit("truncated patch data (forks)")
            fb.write(b)
            left -= len(b)
    # 2. raw image outside the fork extents
    zero = bytes(1 << 20)
    with open(os.path.join(out, "image.apfs"), "wb") as img:
        img.truncate(p["total"])
        pos = 0
        gaps = []
        for i in order:
            eo, es = ext[i]
            if eo > pos:
                gaps.append((pos, eo - pos))
            pos = eo + es
        if pos < p["total"]:
            gaps.append((pos, p["total"] - pos))
        for go, gl in gaps:
            img.seek(go)
            while gl:
                n = min(gl, 1 << 20)
                b = r.read(n)
                if len(b) != n:
                    sys.exit("truncated patch data (image)")
                if b == zero[:n]:
                    img.seek(n, os.SEEK_CUR)
                else:
                    img.write(b)
                gl -= n
    if r.read(1):
        sys.exit("trailing patch data")
    doff = 0
    idx = []
    for fk in forks:
        fk["data_offset"] = doff
        fk["extents"] = ext[fk["extent_index"]:fk["extent_index"] + fk["extent_count"]]
        doff += fk["size"]
        idx.append(fk)
    meta = {k: p[k] for k in ("flags", "excess", "digest", "total", "unknown")}
    meta["forks"] = idx
    json.dump(meta, open(os.path.join(out, "forks.json"), "w"))
    print("wrote %s/{image.apfs,forks.bin,forks.json}" % out)


if __name__ == "__main__":
    main()
