#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""yaa.py: Apple Archive ("AA01"/"YAA1") stream decoder, as used by macOS OTA/installer payloadv2.

Entry = magic(4) u16 header_size, then fields {3-char key, 1-char subtype, value}:
  '1' '2' '4' '8'  little-endian unsigned int of that size
  'P'              u16 length + bytes (path / string)
  'T'              i64 seconds + u32 nanoseconds;  'S' i64 seconds
  'A' 'B' 'C'      blob of u16 / u32 / u64 size; blob bytes follow the header, in field order
  'F' 'G' 'H' 'I' 'J'  digest: crc32(4) sha1(20) sha256(32) sha384(48) sha512(64)
  '*'              flag, no value
Usage: yaa.py list FILE...              (FILE = raw YAA or pbzx-wrapped YAA)
       yaa.py cat FILE PATH OUT        (write one regular file's DAT blob to OUT)
"""
import os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pbzx  # noqa: E402

DIGEST = {"F": 4, "G": 20, "H": 32, "I": 48, "J": 64}
BLOB = {"A": "<H", "B": "<I", "C": "<Q"}
INT = {"1": "<B", "2": "<H", "4": "<I", "8": "<Q"}


class Entry:
    __slots__ = ("fields", "blobs", "hdr_size")

    def __init__(self):
        self.fields = {}
        self.blobs = []     # [(key, size)] in order

    def get(self, k, d=None):
        return self.fields.get(k, d)

    def __repr__(self):
        return "Entry(%r, blobs=%r)" % (self.fields, self.blobs)


def parse_header(h):
    """h = whole header bytes (incl. magic + size). Returns Entry."""
    e = Entry()
    e.hdr_size = len(h)
    i = 6
    n = len(h)
    while i < n:
        key = h[i:i + 3].decode("latin-1")
        st = chr(h[i + 3])
        i += 4
        if st in INT:
            fmt = INT[st]
            v = struct.unpack_from(fmt, h, i)[0]
            i += struct.calcsize(fmt)
        elif st == "P":
            ln = struct.unpack_from("<H", h, i)[0]
            v = h[i + 2:i + 2 + ln]
            i += 2 + ln
        elif st == "T":
            s, ns = struct.unpack_from("<qI", h, i)
            v = s * 1000000000 + ns
            i += 12
        elif st == "S":
            v = struct.unpack_from("<q", h, i)[0] * 1000000000
            i += 8
        elif st in BLOB:
            fmt = BLOB[st]
            v = struct.unpack_from(fmt, h, i)[0]
            i += struct.calcsize(fmt)
            e.blobs.append((key, v))
        elif st in DIGEST:
            v = h[i:i + DIGEST[st]]
            i += DIGEST[st]
        elif st == "*":
            v = True
        else:
            raise ValueError("yaa: unknown field subtype %r for key %r" % (st, key))
        e.fields[key] = v
    return e


def entries(r):
    """r: object with read(n). Yields (Entry, blob_reader) where blob_reader(key) -> bytes or
    blob_copy(key, fileobj). Blobs must be consumed in order (the generator skips the rest)."""
    while True:
        m = r.read(6)
        if not m:
            return
        if len(m) < 6 or m[:4] not in (b"YAA1", b"AA01"):
            raise ValueError("yaa: bad magic %r" % m[:4])
        hs = struct.unpack_from("<H", m, 4)[0]
        h = m + r.read(hs - 6)
        e = parse_header(h)
        st = {"i": 0, "left": [s for _, s in e.blobs]}

        def take(key, out=None, _e=e, _st=st):
            # consume blobs up to and including `key`
            while _st["i"] < len(_e.blobs):
                k, size = _e.blobs[_st["i"]]
                _st["i"] += 1
                if k == key:
                    if out is None:
                        return _read_exact(r, size)
                    _copy(r, size, out)
                    return None
                _skip(r, size)
            raise KeyError(key)
        yield e, take
        # skip unconsumed blobs
        while st["i"] < len(e.blobs):
            _skip(r, e.blobs[st["i"]][1])
            st["i"] += 1


def _read_exact(r, n):
    b = r.read(n)
    if len(b) != n:
        raise ValueError("yaa: truncated blob")
    return b


def _skip(r, n):
    while n:
        b = r.read(min(n, 1 << 22))
        if not b:
            raise ValueError("yaa: truncated")
        n -= len(b)


def _copy(r, n, out):
    while n:
        b = r.read(min(n, 1 << 22))
        if not b:
            raise ValueError("yaa: truncated")
        out.write(b)
        n -= len(b)


def parse_xat(blob):
    """XAT blob: repeated {u32 total_len (incl. itself), name NUL, value}. Returns [(name, value)]."""
    out = []
    i = 0
    while i < len(blob):
        ln = struct.unpack_from("<I", blob, i)[0]
        if ln < 5 or i + ln > len(blob):
            raise ValueError("yaa: bad XAT record")
        rec = blob[i + 4:i + ln]
        z = rec.index(b"\0")
        out.append((rec[:z].decode("utf-8", "surrogateescape"), rec[z + 1:]))
        i += ln
    return out


def open_stream(path):
    f = open(path, "rb")
    magic = f.read(4)
    f.seek(0)
    if magic == b"pbzx":
        return pbzx.Reader(f)
    return f


def main():
    if sys.argv[1] == "list":
        for p in sys.argv[2:]:
            for e, take in entries(open_stream(p)):
                d = dict(e.fields)
                for k in ("PAT", "LNK", "LBL"):
                    if k in d:
                        d[k] = d[k].decode("utf-8", "surrogateescape")
                for k, v in list(d.items()):
                    if isinstance(v, bytes):
                        d[k] = v.hex()
                print(d)
    elif sys.argv[1] == "cat":
        want = sys.argv[3].encode()
        for e, take in entries(open_stream(sys.argv[2])):
            if e.get("PAT") == want and e.get("TYP") == ord("F"):
                with open(sys.argv[4], "xb") as o:
                    take("DAT", o)
                return
        sys.exit("not found: %s" % sys.argv[3])


if __name__ == "__main__":
    main()
