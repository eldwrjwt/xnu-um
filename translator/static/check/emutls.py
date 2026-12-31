# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# emutls.py FILE MAP: the bytes of every start value of a thread variable (__emutls_t.*), read from the linked program. rc 1 when one is not all zeros, or none is found.
import re
import struct
import sys
d = open(sys.argv[1], 'rb').read()
n = struct.unpack_from('<I', d, 16)[0]
seg, p = [], 32
for _ in range(n):
    cmd, size = struct.unpack_from('<II', d, p)
    if cmd == 0x19:
        va, vs, off, fs = struct.unpack_from('<QQQQ', d, p + 24)
        seg.append((va, off, fs))
    p += size
bad = seen = 0
for l in open(sys.argv[2], errors='replace'):
    m = re.match(r'^(0x[0-9A-Fa-f]+)\s+(0x[0-9A-Fa-f]+)\s+\[\s*\d+\]\s+(.*__emutls_t\..*)$', l)
    if not m:
        continue
    a, s = int(m[1], 16), int(m[2], 16)
    b = next((d[o + a - v:o + a - v + s] for v, o, f in seg if v <= a and a + s <= v + f), b'')    # outside the file part of a segment it is zero
    zero = not any(b)
    seen += 1
    bad += not zero
    print(f'{m[3].strip()} {s} bytes {"zero" if zero else "NOT ZERO " + b.hex()}')
print(f'{seen} start values, {bad} not zero')
sys.exit(1 if bad or not seen else 0)
