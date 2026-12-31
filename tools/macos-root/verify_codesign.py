#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""verify_codesign.py [-j N] PATH...  -- integrity check of extracted Apple files.

For every dyld shared cache (sub)file and every signed Mach-O (thin or each fat slice) under PATH,
recompute the code-page hashes listed in its CodeDirectory (embedded code signature) and compare.
This proves the extracted bytes are identical to what Apple signed (it does not check the CMS signature).
Prints per-file failures and a summary; exit 1 on any mismatch.
"""
import hashlib, multiprocessing, os, struct, sys

MH = {0xFEEDFACF: "<", 0xCFFAEDFE: ">", 0xFEEDFACE: "<", 0xCEFAEDFE: ">"}
HASH = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}


def code_directories(blob):
    magic, length, count = struct.unpack_from(">III", blob, 0)
    if magic == 0xFADE0C02:
        return [blob]
    if magic != 0xFADE0CC0:
        return []
    out = []
    for i in range(count):
        typ, off = struct.unpack_from(">II", blob, 12 + 8 * i)
        if struct.unpack_from(">I", blob, off)[0] == 0xFADE0C02:
            out.append(blob[off:])
    return out


def check_cd(f, base, cd):
    (_m, _l, version, _fl, hoff, _io, _ns, ncode, climit, hsize, htype, _pl, pgshift) = \
        struct.unpack_from(">IIIIIIIIIBBBB", cd, 0)
    if version >= 0x20300 and len(cd) >= 0x38:
        cl64 = struct.unpack_from(">Q", cd, 0x30)[0]
        if cl64:
            climit = cl64
    if htype not in HASH:
        return None
    page = 1 << pgshift if pgshift else climit
    bad = 0
    f.seek(base)
    for i in range(ncode):
        n = min(page, climit - i * page)
        data = f.read(n)
        want = cd[hoff + i * hsize:hoff + (i + 1) * hsize]
        if hashlib.new(HASH[htype], data).digest()[:hsize] != want:
            bad += 1
    return ncode, bad


def macho_sig(f, off):
    f.seek(off)
    h = f.read(32)
    e = MH.get(struct.unpack_from("<I", h, 0)[0])
    if not e:
        return None
    is64 = struct.unpack_from("<I", h, 0)[0] in (0xFEEDFACF, 0xCFFAEDFE)
    ncmds, sizeofcmds = struct.unpack_from(e + "II", h, 16)
    f.seek(off + (32 if is64 else 28))
    cmds = f.read(sizeofcmds)
    p = 0
    for _ in range(ncmds):
        cmd, size = struct.unpack_from(e + "II", cmds, p)
        if cmd == 0x1D:
            doff, dsize = struct.unpack_from(e + "II", cmds, p + 8)
            f.seek(off + doff)
            return f.read(dsize)
        p += size
    return None


def check_file(path):
    res = []          # (label, pages, bad)
    try:
        with open(path, "rb") as f:
            head = f.read(4096)
            if len(head) < 32:
                return path, res
            if head.startswith(b"dyld_v1"):
                so, ss = struct.unpack_from("<QQ", head, 40)
                if ss:
                    f.seek(so)
                    for cd in code_directories(f.read(ss)):
                        r = check_cd(f, 0, cd)
                        if r:
                            res.append(("dsc", r[0], r[1]))
                return path, res
            m = struct.unpack_from(">I", head, 0)[0]
            slices = []
            if m in (0xCAFEBABE, 0xCAFEBABF) and struct.unpack_from(">I", head, 4)[0] < 32:
                n = struct.unpack_from(">I", head, 4)[0]
                for i in range(n):
                    if m == 0xCAFEBABE:
                        ct, _cs, so, _sz, _al = struct.unpack_from(">IIIII", head, 8 + 20 * i)
                    else:
                        ct, _cs, so, _sz, _al, _r = struct.unpack_from(">IIQQII", head, 8 + 32 * i)
                    slices.append((ct, so))
            elif struct.unpack_from("<I", head, 0)[0] in MH:
                slices.append((None, 0))
            for ct, so in slices:
                sig = macho_sig(f, so)
                if not sig:
                    continue
                for cd in code_directories(sig):
                    r = check_cd(f, so, cd)
                    if r:
                        res.append(("macho-%s" % (hex(ct) if ct is not None else "thin"), r[0], r[1]))
    except (OSError, struct.error) as ex:
        res.append(("error:%s" % ex, 0, 1))
    return path, res


def main():
    a = sys.argv[1:]
    j = os.cpu_count()
    if a and a[0] == "-j":
        j = int(a[1])
        a = a[2:]
    files = []
    for p in a:
        if os.path.isfile(p):
            files.append(p)
        for dp, dn, fn in os.walk(p):
            for n in fn:
                q = os.path.join(dp, n)
                if os.path.isfile(q) and not os.path.islink(q):
                    files.append(q)
    nfiles = npages = nbad = nsigned = 0
    with multiprocessing.Pool(j) as pool:
        for path, res in pool.imap_unordered(check_file, files, chunksize=64):
            nfiles += 1
            if res:
                nsigned += 1
            for label, pages, bad in res:
                npages += pages
                nbad += bad
                if bad:
                    print("MISMATCH %s [%s] %d/%d pages" % (path, label, bad, pages))
    print("verify_codesign: files=%d signed=%d pages=%d bad_pages=%d" % (nfiles, nsigned, npages, nbad))
    sys.exit(1 if nbad else 0)


if __name__ == "__main__":
    main()
