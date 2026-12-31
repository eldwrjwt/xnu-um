#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Independent PNG decoder check (zlib + CRC) for the backend's PNG writer. Usage: check_png.py file w h
import struct, sys, zlib
path, w, h = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
d = open(path, 'rb').read()
assert d[:8] == b'\x89PNG\r\n\x1a\n', 'signature'
pos, idat, ihdr = 8, b'', None
while pos < len(d):
    n, t = struct.unpack('>I4s', d[pos:pos + 8])
    body = d[pos + 8:pos + 8 + n]
    crc, = struct.unpack('>I', d[pos + 8 + n:pos + 12 + n])
    assert zlib.crc32(t + body) & 0xffffffff == crc, 'crc ' + t.decode()
    if t == b'IHDR': ihdr = struct.unpack('>IIBBBBB', body)
    if t == b'IDAT': idat += body
    pos += 12 + n
assert ihdr[:4] == (w, h, 8, 2), ihdr
raw = zlib.decompress(idat)
assert len(raw) == h * (1 + 3 * w)
px = lambda x, y: tuple(raw[y * (1 + 3 * w) + 1 + 3 * x: y * (1 + 3 * w) + 4 + 3 * x])
print('png ok: %s %dx%d first=%s center=%s' % (path, w, h, px(0, 0), px(w // 2, h // 2)))
