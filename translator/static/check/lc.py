# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# lc.py FILE: header flags and load commands of a thin 64-bit Mach-O file (reads only)
import struct
import sys

NAMES = {0x19: "SEGMENT_64", 0x2: "SYMTAB", 0xb: "DYSYMTAB", 0x5: "UNIXTHREAD", 0xe: "LOAD_DYLINKER", 0xc: "LOAD_DYLIB",
         0x80000028: "MAIN", 0x1b: "UUID", 0x32: "BUILD_VERSION", 0x2a: "SOURCE_VERSION", 0x1d: "CODE_SIGNATURE",
         0x26: "FUNCTION_STARTS", 0x29: "DATA_IN_CODE", 0x80000022: "DYLD_INFO_ONLY", 0x80000034: "CHAINED_FIXUPS"}
data = open(sys.argv[1], "rb").read()
magic, cpu, sub, kind, count, size, flags, _ = struct.unpack_from("<8I", data, 0)
print("magic %#x cpu %#x type %d flags %#x PIE %s DYLDLINK %s" % (magic, cpu, kind, flags, bool(flags & 0x200000), bool(flags & 4)))
at = 32
for _ in range(count):
    cmd, length = struct.unpack_from("<2I", data, at)
    text = ""
    if cmd == 0x19:
        name = data[at + 8:at + 24].rstrip(b"\0").decode()
        text = "%s vm %#x+%#x file %#x+%#x max %d init %d" % ((name,) + struct.unpack_from("<4Q2i", data, at + 24))
    elif cmd == 5:
        regs = struct.unpack_from("<21Q", data, at + 16)
        text = "flavor %d rip %#x rsp %#x" % (struct.unpack_from("<I", data, at + 8)[0], regs[16], regs[7])
    print(NAMES.get(cmd, hex(cmd)), length, text)
    at += length
