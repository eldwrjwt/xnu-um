#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Seal the corecrypto FIPS POST module-integrity HMAC into a linked xnu-um image (in place).

How the real kext does it: fipspost_post_integrity() calls fipspost_get_hmac(ki->address). That function takes
the first __TEXT* segment of the Mach-O header it is given, finds the __text section in it, and computes
HMAC-SHA256 with a one-byte zero key over that section, at header + section.offset. It compares the result
with the 32 bytes of __TEXT,__fips_hmacs (fipspost_precalc_hmac); Apple's hmacfiletool fills those bytes after
the kext link.

What xnu-um does: the provider is linked into the image, with its code in its own section __TEXT,__cctext
(build-corecrypto.py). drivers/UMCoreCrypto passes ki->address = __TEXT,__cc_mh, a 184-byte blob. This script
writes into that blob a mach_header_64 with one LC_SEGMENT_64 "__TEXT" and one section "__text" whose offset
and size describe __cctext. It also writes HMAC(__cctext) into __fips_hmacs. The POST then runs in full with
nothing disabled, over exactly the module's code. That code has no static_if sites and no text relocations, so
the bytes in memory equal the bytes in the file.

Usage: seal-fips-hmac.py <image>
"""
import hashlib
import hmac
import struct
import sys

path = sys.argv[1]
data = bytearray(open(path, 'rb').read())
magic, cpu, sub, ftype, ncmds = struct.unpack_from('<5I', data)
if magic != 0xfeedfacf:
    sys.exit(f'{path}: not a 64-bit Mach-O')
off, sects = 32, {}
for _ in range(ncmds):
    cmd, size = struct.unpack_from('<II', data, off)
    if cmd == 0x19:  # LC_SEGMENT_64
        for i in range(struct.unpack_from('<I', data, off + 64)[0]):
            s = off + 72 + i * 80
            name = (data[s + 16:s + 32].rstrip(b'\0').decode(), data[s:s + 16].rstrip(b'\0').decode())
            addr, ssize, soff = struct.unpack_from('<QQI', data, s + 32)
            sects[name] = (addr, ssize, soff)
    off += size
need = {('__TEXT', '__cctext'): 'corecrypto code', ('__TEXT', '__cc_mh'): 'UMCoreCrypto module header',
        ('__TEXT', '__fips_hmacs'): 'fipspost_precalc_hmac'}
for k, what in need.items():
    if k not in sects:
        sys.exit(f'{path}: no {k[0]},{k[1]} ({what})')
ct_addr, ct_size, ct_off = sects[('__TEXT', '__cctext')]
mh_addr, mh_size, mh_off = sects[('__TEXT', '__cc_mh')]
hm_addr, hm_size, hm_off = sects[('__TEXT', '__fips_hmacs')]
if mh_size < 184 or hm_size != 32:
    sys.exit(f'{path}: __cc_mh {mh_size} bytes (want >= 184), __fips_hmacs {hm_size} (want 32)')
if not (mh_addr < ct_addr and ct_addr - mh_addr < 1 << 32):
    sys.exit(f'{path}: __cc_mh ({mh_addr:#x}) must lie below __cctext ({ct_addr:#x}) within 4 GiB')
if ct_off - mh_off != ct_addr - mh_addr:
    sys.exit(f'{path}: __TEXT file layout differs from its vm layout')
rel = ct_addr - mh_addr
# mach_header_64: magic, cputype, cpusubtype, filetype (MH_KEXT_BUNDLE), ncmds, sizeofcmds, flags, reserved
hdr = struct.pack('<IiiIIIII', 0xfeedfacf, cpu, sub, 0xb, 1, 72 + 80, 0, 0)
# LC_SEGMENT_64 "__TEXT": vmaddr/vmsize/fileoff/filesize relative to the blob, r-x, 1 section
seg = struct.pack('<II16sQQQQiiII', 0x19, 72 + 80, b'__TEXT', 0, rel + ct_size, 0, rel + ct_size, 5, 5, 1, 0)
# section_64 "__text" in "__TEXT": addr, size, offset (from the blob), align 2^4, S_ATTR_PURE_INSTRUCTIONS|SOME
sec = struct.pack('<16s16sQQIIIIIIII', b'__text', b'__TEXT', rel, ct_size, rel, 4, 0, 0, 0x80000400, 0, 0, 0)
blob = hdr + seg + sec
assert len(blob) == 184
mac = hmac.new(b'\0', bytes(data[ct_off:ct_off + ct_size]), hashlib.sha256).digest()
with open(path, 'r+b') as f:
    f.seek(mh_off)
    f.write(blob)
    f.seek(hm_off)
    f.write(mac)
print(f'sealed fipspost_precalc_hmac = {mac.hex()} over __TEXT,__cctext ({ct_size} bytes at {ct_addr:#x}; '
      f'module header at {mh_addr:#x})')
