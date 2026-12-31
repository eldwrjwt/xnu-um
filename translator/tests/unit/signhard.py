# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# signhard.py IN OUT: our own test program jit with the hardened runtime flag, for one test: it gets no memory for generated code.
# Allowed by the coordinator (29 Dec 2026) for this one program. IN must have exactly the linker's ad-hoc signature: one CodeDirectory, flags
# 0x20002, 4 KiB pages, no team, no special slots. Only the flags word changes, to 0x10002 (ad hoc, hardened). It lies in the signature, behind
# the hashed bytes, so every hash stays right; all are computed again here. OUT must not exist. Not for any other file.
import hashlib, os, struct, sys
def need(ok, why):
    if not ok:
        sys.exit('signhard: refused: ' + why)
src, dst = sys.argv[1:]
need((src, dst) == ('/o/jit', '/o/jith'), 'only /o/jit to /o/jith')
need(not os.path.islink(src) and not os.path.lexists(dst), 'a link, or OUT exists')
b = bytearray(open(src, 'rb').read())
need(struct.unpack_from('<2I', b) == (0xfeedfacf, 0x0100000c), 'not a thin arm64 program')
at, sig = 32, None
for _ in range(struct.unpack_from('<I', b, 16)[0]):
    cmd, n = struct.unpack_from('<2I', b, at)
    if cmd == 0x1d:
        need(sig is None, 'two signatures')
        sig = struct.unpack_from('<2I', b, at + 8)
    at += n
need(sig and sum(sig) == len(b), 'the signature is not at the end')
off = sig[0]
sb = struct.unpack_from('>5I', b, off)
need(sb[0] == 0xfade0cc0 and sb[2:] == (1, 0, 20), "not the linker's signature")
c = off + 20
m, length, ver, flags, hoff, ioff, nspec, nslot, limit, hsize, htype, plat, shift, spare, scat, team = struct.unpack_from('>9I4B3I', b, c)
need(m == 0xfade0c02 and flags == 0x20002 and (hsize, htype, plat, shift) == (32, 2, 0, 12), 'flags %#x, hash, platform or page size' % flags)
need(nspec == spare == scat == team == 0 and limit == off and nslot == (limit + 4095) // 4096, 'special slots, team or code limit')
for i in range(nslot):
    need(hashlib.sha256(b[i * 4096:min((i + 1) * 4096, limit)]).digest() == b[c + hoff + 32 * i:c + hoff + 32 * i + 32], 'hash %d' % i)
struct.pack_into('>I', b, c + 12, 0x10002)
fd = os.open(dst, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o755)
os.write(fd, b)
os.close(fd)
print('signhard: %d hashes right, flags 0x10002' % nslot)
