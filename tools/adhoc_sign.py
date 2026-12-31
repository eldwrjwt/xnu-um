#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""adhoc_sign.py: ad-hoc code signature for a thin 64-bit Mach-O, like `codesign -s - -f` (no Apple tools needed).

usage: adhoc_sign.py [-i IDENTIFIER] [-o OUT] MACHO

Replaces any existing signature (e.g. the linker-signed one `ld -adhoc_codesign` makes) with an embedded
signature SuperBlob holding:
  slot 0        CodeDirectory v0x20400: SHA-256, 4 KiB pages, flags CS_ADHOC, identifier (default: the file
                name), exec segment = __TEXT (CS_EXECSEG_MAIN_BINARY for MH_EXECUTE), special slot -2 = the
                requirements blob
  slot 2        empty internal requirements (0xfade0c01, count 0)
  slot 0x10000  empty CMS blob wrapper (0xfade0b01), which `codesign -s -` also writes
Without the linker-signed flag. The signature goes at the end of __LINKEDIT (an existing LC_CODE_SIGNATURE is
reused; otherwise one is added if there is room after the load commands), and __LINKEDIT's sizes are updated
before the pages are hashed. Writes MACHO in place (temp file + rename) unless -o is given.
Use: guest-side helpers built here (e.g. drivers/UMHostFS/tools/mount_hostfs) that run under the real AMFI.
"""
import argparse, hashlib, os, struct, sys

MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D
MH_EXECUTE = 2
PAGE = 4096
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_REQUIREMENTS = 0xFADE0C01
CSMAGIC_BLOBWRAPPER = 0xFADE0B01
CS_ADHOC = 0x2
CS_EXECSEG_MAIN_BINARY = 0x1
CD_HEADER = 88                       # CodeDirectory through execSegFlags (version 0x20400)


def align(x, a):
    return (x + a - 1) & ~(a - 1)


def parse(data):
    magic, cputype, _sub, ftype, ncmds, sizeofcmds, _flags, _res = struct.unpack_from("<IiiIIIII", data, 0)
    if magic != MH_MAGIC_64:
        raise SystemExit("adhoc_sign: not a thin little-endian 64-bit Mach-O (fat files: lipo -thin first)")
    cmds, off = [], 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        cmds.append((cmd, off, size))
        off += size
    return ftype, ncmds, sizeofcmds, cmds


def segments(data, cmds):
    segs = {}
    for cmd, off, _ in cmds:
        if cmd == LC_SEGMENT_64:
            name = data[off + 8:off + 24].rstrip(b"\0").decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, off + 24)
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            segs[name] = (off, vmaddr, vmsize, fileoff, filesize, nsects)
    return segs


def first_section_offset(data, cmds):
    low = None
    for cmd, off, _ in cmds:
        if cmd != LC_SEGMENT_64:
            continue
        nsects = struct.unpack_from("<I", data, off + 64)[0]
        for i in range(nsects):
            s = off + 72 + 80 * i
            soff = struct.unpack_from("<I", data, s + 48)[0]
            ssize = struct.unpack_from("<Q", data, s + 40)[0]
            if soff and ssize and (low is None or soff < low):
                low = soff
    return low


def build_sig(code, ident, exec_base, exec_limit, exec_flags):
    req = struct.pack(">III", CSMAGIC_REQUIREMENTS, 12, 0)
    cms = struct.pack(">II", CSMAGIC_BLOBWRAPPER, 8)
    ident_b = ident.encode() + b"\0"
    nspecial = 2                                  # -1 Info.plist (none: zero hash), -2 requirements
    ncode = (len(code) + PAGE - 1) // PAGE
    ident_off = CD_HEADER
    hash_off = align(ident_off + len(ident_b), 4) + nspecial * 32
    cd_len = hash_off + ncode * 32
    hdr = struct.pack(">IIIIIIIII", CSMAGIC_CODEDIRECTORY, cd_len, 0x20400, CS_ADHOC, hash_off, ident_off,
                      nspecial, ncode, len(code))
    hdr += struct.pack(">BBBBI", 32, 2, 0, 12, 0)                  # SHA-256, platform 0, 4 KiB pages
    hdr += struct.pack(">IIIQ", 0, 0, 0, 0)                         # scatter, team, spare3, codeLimit64
    hdr += struct.pack(">QQQ", exec_base, exec_limit, exec_flags)
    assert len(hdr) == CD_HEADER
    special = hashlib.sha256(req).digest() + b"\0" * 32            # slot -2 first in memory, then slot -1
    body = ident_b + b"\0" * (align(len(ident_b), 4) - len(ident_b)) + special
    body += b"".join(hashlib.sha256(code[i:i + PAGE]).digest() for i in range(0, len(code), PAGE))
    cd = hdr + body
    assert len(cd) == cd_len
    blobs = [(0, cd), (2, req), (0x10000, cms)]
    off = 12 + 8 * len(blobs)
    index, payload = b"", b""
    for typ, b in blobs:
        index += struct.pack(">II", typ, off + len(payload))
        payload += b
    total = 12 + len(index) + len(payload)
    return struct.pack(">III", CSMAGIC_EMBEDDED_SIGNATURE, total, len(blobs)) + index + payload


def sign(data, ident):
    data = bytearray(data)
    ftype, ncmds, sizeofcmds, cmds = parse(data)
    segs = segments(data, cmds)
    if "__LINKEDIT" not in segs or "__TEXT" not in segs:
        raise SystemExit("adhoc_sign: no __TEXT/__LINKEDIT segment")
    cs = [(off, size) for cmd, off, size in cmds if cmd == LC_CODE_SIGNATURE]
    if cs:
        cs_off = cs[0][0]
        dataoff = struct.unpack_from("<I", data, cs_off + 8)[0]
    else:
        low = first_section_offset(data, cmds)
        end = 32 + sizeofcmds
        if low is not None and end + 16 > low:
            raise SystemExit("adhoc_sign: no room for LC_CODE_SIGNATURE after the load commands")
        cs_off = end
        struct.pack_into("<II", data, cs_off, LC_CODE_SIGNATURE, 16)
        struct.pack_into("<II", data, 16, ncmds + 1, sizeofcmds + 16)
        le = segs["__LINKEDIT"]
        dataoff = align(le[3] + le[4], 16)
    del data[dataoff:]
    data += b"\0" * (dataoff - len(data))
    t = segs["__TEXT"]
    exec_flags = CS_EXECSEG_MAIN_BINARY if ftype == MH_EXECUTE else 0
    sigsize = align(len(build_sig(bytes(dataoff), ident, t[3], t[4], exec_flags)), 16)  # size: lengths only
    struct.pack_into("<II", data, cs_off + 8, dataoff, sigsize)
    le_off, _vmaddr, _vmsize, le_fileoff, _filesize, _ = segs["__LINKEDIT"]
    new_filesize = dataoff + sigsize - le_fileoff
    struct.pack_into("<Q", data, le_off + 32, align(new_filesize, PAGE))   # vmsize
    struct.pack_into("<Q", data, le_off + 48, new_filesize)               # filesize
    sig = build_sig(bytes(data[:dataoff]), ident, t[3], t[4], exec_flags)
    return bytes(data) + sig + b"\0" * (sigsize - len(sig))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("macho")
    ap.add_argument("-i", "--identifier")
    ap.add_argument("-o", "--output")
    a = ap.parse_args()
    with open(a.macho, "rb") as f:
        data = f.read()
    out = sign(data, a.identifier or os.path.basename(a.macho))
    dst = a.output or a.macho
    tmp = dst + ".adhoc-new"
    with open(tmp, "wb") as f:
        f.write(out)
    os.chmod(tmp, os.stat(a.macho).st_mode & 0o7777)
    os.replace(tmp, dst)
    print("adhoc_sign: %s: %d bytes, identifier %s" % (dst, len(out), a.identifier or os.path.basename(a.macho)))


if __name__ == "__main__":
    sys.exit(main())
