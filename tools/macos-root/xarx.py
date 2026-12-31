#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""xarx.py PKG list | toc | extract NAME OUT

Minimal xar (flat .pkg) reader: header {'xar!', u16 hsize, u16 version, u64 toc_clen, u64 toc_len,
u32 cksum_alg}, zlib TOC XML, heap at hsize+toc_clen. 'extract' copies a member's heap data
(octet-stream as-is, zlib/bzip2 decoded), streaming, and checks its extracted-checksum (sha1/sha256).
Also prints the TOC checksum (the catalog's package Digest is the SHA-1 of the compressed TOC).
"""
import bz2, hashlib, struct, sys, zlib
import xml.etree.ElementTree as ET


def open_xar(path):
    f = open(path, "rb")
    hdr = f.read(28)
    magic, hsize, ver, clen, ulen, alg = struct.unpack(">4sHHQQI", hdr)
    if magic != b"xar!":
        sys.exit("not a xar archive")
    f.seek(hsize)
    ctoc = f.read(clen)
    toc = ET.fromstring(zlib.decompress(ctoc))
    return f, hsize + clen, toc, ctoc, alg


def files(toc):
    def walk(node, prefix):
        for fe in node.findall("file"):
            name = prefix + fe.findtext("name")
            yield name, fe
            yield from walk(fe, name + "/")
    yield from walk(toc.find("toc"), "")


def main():
    path, cmd = sys.argv[1], sys.argv[2]
    f, heap, toc, ctoc, alg = open_xar(path)
    if cmd == "toc":
        sys.stdout.write(ET.tostring(toc, encoding="unicode"))
        return
    if cmd == "list":
        ck = toc.find("toc/checksum")
        print("toc sha1(compressed)=%s alg=%d heap@%d" % (hashlib.sha1(ctoc).hexdigest(), alg, heap))
        for name, fe in files(toc):
            d = fe.find("data")
            if d is None:
                print("%-60s %s" % (name, fe.findtext("type")))
            else:
                print("%-60s off=%s len=%s size=%s enc=%s" % (name, d.findtext("offset"), d.findtext("length"),
                      d.findtext("size"), d.find("encoding").get("style")))
        return
    if cmd == "extract":
        want, out = sys.argv[3], sys.argv[4]
        for name, fe in files(toc):
            if name != want:
                continue
            d = fe.find("data")
            off, ln = int(d.findtext("offset")), int(d.findtext("length"))
            enc = d.find("encoding").get("style")
            ek = d.find("extracted-checksum")
            h = hashlib.new(ek.get("style")) if ek is not None else None
            dec = None
            if enc == "application/x-gzip":
                dec = zlib.decompressobj()
            elif enc == "application/x-bzip2":
                dec = bz2.BZ2Decompressor()
            f.seek(heap + off)
            left = ln
            with open(out, "xb") as o:
                while left:
                    b = f.read(min(left, 16 << 20))
                    if not b:
                        sys.exit("truncated")
                    left -= len(b)
                    if dec:
                        b = dec.decompress(b)
                    o.write(b)
                    if h:
                        h.update(b)
            if h:
                ok = h.hexdigest() == ek.text.strip()
                print("%s: %s %s %s" % (want, ek.get("style"), h.hexdigest(), "OK" if ok else "MISMATCH"))
                sys.exit(0 if ok else 1)
            return
        sys.exit("no member %r" % want)


if __name__ == "__main__":
    main()
