# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# mark64e.py: /d/d0, our own arm64 test program, as an arm64e program /o/pe for the Linux region test (Apple's linker makes no arm64e program without
# Apple's libSystem). Changes the cpu subtype and computes the ad-hoc hash of the first page again, so every hash is right. Only these two paths.
import hashlib, os, struct
b = bytearray(open('/d/d0', 'rb').read())
assert struct.unpack_from('<3I', b) == (0xfeedfacf, 0x0100000c, 0) and not os.path.lexists('/o/pe')
at = 32
for _ in range(struct.unpack_from('<I', b, 16)[0]):
    cmd, n = struct.unpack_from('<2I', b, at)
    if cmd == 0x1d: off = struct.unpack_from('<I', b, at + 8)[0]
    at += n
c = off + struct.unpack_from('>I', b, off + 16)[0]
m, _, _, flags, hoff, _, nspec, nslot, limit = struct.unpack_from('>9I', b, c)
assert m == 0xfade0c02 and flags == 0x20002 and nspec == 0 and limit == off and tuple(b[c + 36:c + 40]) == (32, 2, 0, 12)
struct.pack_into('<I', b, 8, 0x80000002)
b[c + hoff:c + hoff + 32] = hashlib.sha256(b[:4096]).digest()
for i in range(nslot):
    assert hashlib.sha256(b[i * 4096:min((i + 1) * 4096, limit)]).digest() == b[c + hoff + 32 * i:c + hoff + 32 * i + 32]
open('/o/pe', 'xb').write(b)
os.chmod('/o/pe', 0o755)
