#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""verify_chunklist.py FILE CHUNKLIST [--sha1 HEX]

Verify FILE against an Apple software-update chunklist ("CNKL", the *.integrityDataV1 file next to a
catalog package): header {magic 'CNKL', u32 header_size, u8 version, u8 chunk_method, u8 sig_method,
u8 pad, u64 chunk_count, u64 chunks_offset, u64 sig_offset}, then chunk_count x {u32 size, sha256[32]}.
Also prints the whole-file sha256 (and checks the catalog's SHA-1 Digest with --sha1).
The chunklist signature (RSA over the chunk table) is not checked: the chunklist itself came over HTTPS
from Apple's CDN.
"""
import argparse, hashlib, struct, sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("chunklist")
    ap.add_argument("--sha1")
    a = ap.parse_args()
    cl = open(a.chunklist, "rb").read()
    magic, hsz, ver, cmeth, smeth, _pad, count, coff, soff = struct.unpack_from("<4sIBBBBQQQ", cl, 0)
    if magic != b"CNKL" or ver != 1 or cmeth != 1:
        sys.exit("unsupported chunklist (magic=%r version=%d method=%d)" % (magic, ver, cmeth))
    chunks = [struct.unpack_from("<I32s", cl, coff + 36 * i) for i in range(count)]
    total = sum(c[0] for c in chunks)
    s256, s1 = hashlib.sha256(), hashlib.sha1()
    bad = 0
    with open(a.file, "rb") as f:
        for i, (size, digest) in enumerate(chunks):
            b = f.read(size)
            s256.update(b)
            s1.update(b)
            if len(b) != size or hashlib.sha256(b).digest() != digest:
                print("chunk %d BAD" % i)
                bad += 1
        rest = f.read(1)
    print("chunks=%d chunk_bytes=%d bad=%d trailing=%s" % (count, total, bad, bool(rest)))
    print("sha256 %s" % s256.hexdigest())
    print("sha1   %s%s" % (s1.hexdigest(), "" if not a.sha1 else (" OK" if s1.hexdigest() == a.sha1 else " MISMATCH")))
    sys.exit(1 if bad or rest or (a.sha1 and s1.hexdigest() != a.sha1) else 0)


if __name__ == "__main__":
    main()
