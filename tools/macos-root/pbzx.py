#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""pbzx.py IN OUT [--offset N]  -- decode a pbzx/pbze/pbzz stream (Apple's chunked compression container,
libParallelCompression).

Format: 'pbz' + algo ('x' xz, 'e' lzfse, 'z' zlib), u64be chunk_size, then chunks
{u64be uncompressed_len, u64be stored_len, data}; data is compressed when stored_len < uncompressed_len,
else raw bytes. The stream ends at EOF (or, embedded, when the caller stops reading).
LZFSE uses liblzfse (Debian package liblzfse1).
"""
import ctypes, ctypes.util, lzma, struct, sys, zlib

XZ_MAGIC = b"\xfd7zXZ\x00"


def chunks(f, limit=None):
    """Yield decoded chunks from file object f positioned at 'pbzx'. limit = max bytes of input to consume."""
    start = f.tell()
    hdr = f.read(12)
    if hdr[:3] != b"pbz" or hdr[3:4] not in b"xez":
        raise ValueError("not a pbzx stream at %d" % start)
    algo = hdr[3:4]
    while True:
        if limit is not None and f.tell() - start >= limit:
            return
        h = f.read(16)
        if not h:
            return
        if len(h) < 16:
            raise ValueError("truncated pbzx chunk header")
        ulen, slen = struct.unpack(">QQ", h)
        data = f.read(slen)
        if len(data) != slen:
            raise ValueError("truncated pbzx chunk")
        if slen < ulen:
            if algo == b"x":
                out = lzma.decompress(data, format=lzma.FORMAT_XZ)
            elif algo == b"e":
                out = lzfse_decode(data, ulen)
            else:
                out = zlib.decompress(data)
        else:
            out = data
        if len(out) != ulen:
            raise ValueError("pbzx chunk: %d bytes, expected %d" % (len(out), ulen))
        yield out


_lzfse = None


def lzfse_decode(src, out_size):
    global _lzfse
    if _lzfse is None:
        name = ctypes.util.find_library("lzfse") or "liblzfse.so.1"
        _lzfse = ctypes.CDLL(name)
        _lzfse.lzfse_decode_buffer.restype = ctypes.c_size_t
        _lzfse.lzfse_decode_buffer.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p,
                                               ctypes.c_size_t, ctypes.c_void_p]
    out = ctypes.create_string_buffer(out_size + 1)
    n = _lzfse.lzfse_decode_buffer(out, out_size + 1, src, len(src), None)
    if n != out_size:
        raise ValueError("lzfse: produced %d bytes, expected %d" % (n, out_size))
    return out.raw[:out_size]


class Reader:
    """File-like sequential reader over a decoded pbzx stream."""
    def __init__(self, f, limit=None):
        self.it = chunks(f, limit)
        self.buf = b""
        self.pos = 0
        self.eof = False

    def read(self, n):
        while len(self.buf) - self.pos < n and not self.eof:
            try:
                c = next(self.it)
            except StopIteration:
                self.eof = True
                break
            self.buf = self.buf[self.pos:] + c
            self.pos = 0
        r = self.buf[self.pos:self.pos + n]
        self.pos += len(r)
        return r


def main():
    a = sys.argv[1:]
    off = 0
    if "--offset" in a:
        i = a.index("--offset")
        off = int(a[i + 1], 0)
        del a[i:i + 2]
    with open(a[0], "rb") as f, open(a[1], "wb") as o:
        f.seek(off)
        for c in chunks(f):
            o.write(c)


if __name__ == "__main__":
    main()
