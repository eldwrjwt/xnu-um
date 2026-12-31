# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# sigargs.py THIN_MACHO: prints the arguments of sigtest: file, offset and size of the signature, code directory hash.
import hashlib, struct, sys
b = open(sys.argv[1], 'rb').read()
n, p = struct.unpack_from('<I', b, 16)[0], 32
for _ in range(n):
    cmd, size = struct.unpack_from('<II', b, p)
    if cmd == 0x1d:
        off, length = struct.unpack_from('<II', b, p + 8)
    p += size
kind, at = struct.unpack_from('>II', b, off + 12)
assert kind == 0
cd = b[off + at:off + at + struct.unpack_from('>I', b, off + at + 4)[0]]
print(sys.argv[1], off, length, hashlib.sha256(cd).hexdigest()[:40])
