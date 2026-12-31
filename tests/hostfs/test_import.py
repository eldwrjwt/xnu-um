#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""
End-to-end test of tools/hostfs-import on a synthetic macOS-like tree, verified THROUGH the hostfs
backend (hfsls uses the same hfs_* ops the kernel uses).
Usage: test_import.py <hfsls> <hostfs-import> <scratch-parent>
Needs liblzfse (xnu-um-hostfs image) for genuine LZVN/LZFSE vectors; without it those cases are skipped.
"""
import ctypes
import ctypes.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HFSLS, IMPORTER, PARENT = sys.argv[1], sys.argv[2], sys.argv[3]
fails = 0
checks = 0


def check(cond, what):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
        print("FAIL:", what)


def fnv(b):
    h = 2166136261
    for c in b:
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return "%08x" % h


# ---------------- builders ----------------

def appledouble(finfo=b"", xattrs=None, rsrc=b""):
    """copyfile(3)-style AppleDouble with FinderInfo + ATTR block + resource fork."""
    xattrs = xattrs or {}
    hdr_len = 4 + 4 + 16 + 2 + 2 * 12          # 50
    fi_off = hdr_len
    attr_hdr = fi_off + 32 + 2                 # 84
    entries = b""
    names = list(xattrs.items())
    ent_len = 0
    for nm, _ in names:
        n = nm.encode() + b"\0"
        ent_len += (11 + len(n) + 3) & ~3
    data_start = attr_hdr + 36 + ent_len
    data = b""
    p_entries = []
    for nm, val in names:
        p_entries.append((data_start + len(data), len(val), nm))
        data += val
    for off, ln, nm in p_entries:
        n = nm.encode() + b"\0"
        e = struct.pack(">IIHB", off, ln, 0, len(n)) + n
        e += b"\0" * (((len(e) + 3) & ~3) - len(e))
        entries += e
    attr_block = b"ATTR" + struct.pack(">IIII", 0, data_start + len(data), data_start, len(data)) + \
        b"\0" * 12 + struct.pack(">HH", 0, len(names))
    fi_len = 32 + 2 + len(attr_block) + len(entries) + len(data)
    rsrc_off = fi_off + fi_len
    hdr = struct.pack(">II", 0x00051607, 0x00020000) + b"Mac OS X        " + struct.pack(">H", 2)
    hdr += struct.pack(">III", 9, fi_off, fi_len) + struct.pack(">III", 2, rsrc_off, len(rsrc))
    finfo = (finfo + b"\0" * 32)[:32]
    return hdr + finfo + b"\0\0" + attr_block + entries + data + rsrc


def decmpfs_hdr(ctype, usize, payload=b""):
    return b"fpmc" + struct.pack("<IQ", ctype, usize) + payload


def zlib_rsrc(data):
    """decmpfs type 4 resource fork: 256-byte BE header, data length, LE block table, zlib blocks."""
    blocks = [data[i:i + 0x10000] for i in range(0, len(data), 0x10000)]
    comp = [zlib.compress(b) for b in blocks]
    comp[-1] = b"\xff" + blocks[-1]           # last block stored raw (0xFF marker)
    table = struct.pack("<I", len(comp))
    off = 4 + 8 * len(comp)
    for c in comp:
        table += struct.pack("<II", off, len(c))
        off += len(c)
    body = table + b"".join(comp)
    hdr = struct.pack(">IIII", 0x100, 0x100 + 4 + len(body), len(body) + 4, 50) + b"\0" * (0x100 - 16)
    return hdr + struct.pack(">I", len(body)) + body + b"\0" * 50


def table_rsrc(chunks):
    """decmpfs types 8/10/12 resource fork: LE u32 offset table followed by chunks."""
    n = len(chunks)
    off = 4 * (n + 1)
    tab = b""
    for c in chunks:
        tab += struct.pack("<I", off)
        off += len(c)
    tab += struct.pack("<I", off)
    return tab + b"".join(chunks)


lz = None
name = ctypes.util.find_library("lzfse")
if name:
    lz = ctypes.CDLL(name)
    lz.lzfse_encode_buffer.restype = ctypes.c_size_t
    lz.lzfse_encode_buffer.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
                                       ctypes.c_void_p]


def lzfse_enc(data):
    out = ctypes.create_string_buffer(len(data) * 2 + 4096)
    n = lz.lzfse_encode_buffer(out, len(out), data, len(data), None)
    assert n > 0
    return out.raw[:n]


def lzvn_raw(data):
    """Genuine Apple-encoder LZVN stream: lzfse emits a 'bvxn' block for inputs < 4096 bytes."""
    s = lzfse_enc(data)
    assert s[:4] == b"bvxn", s[:4]
    nraw, npay = struct.unpack_from("<II", s, 4)
    assert nraw == len(data)
    return s[12:12 + npay]


def sample(n, seed):
    # compressible but non-trivial content: repeated words with varying distances
    words = [b"dyld", b"shared", b"cache", b"launchd", b"System", b"Library", b"Frameworks", b"\x00\x01\x02"]
    out = bytearray()
    x = seed
    while len(out) < n:
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out += words[x % len(words)]
        if x % 5 == 0:
            out += bytes([x & 0xFF])
    return bytes(out[:n])


# ---------------- tree ----------------

base = tempfile.mkdtemp(prefix="hostfs-import-", dir=PARENT)
src = os.path.join(base, "src")
data = os.path.join(base, "data")
dst = os.path.join(base, "export")


def w(rel, content=b"", root=src):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(content)
    return p


expect = {}   # path -> dict of expected substrings

w("usr/bin/su", b"#!su\n")
os.chmod(os.path.join(src, "usr/bin/su"), 0o755)
expect["/usr/bin/su"] = ["file", "mode=04755", "uid=0", "gid=0", "flags=0x20000", "fnv=" + fnv(b"#!su\n")]
w("bin/ls", b"LS" * 1000)
os.link(os.path.join(src, "bin/ls"), os.path.join(src, "bin/[") )
w("private/etc/passwd", b"root:*:0:0::0:0:System Administrator:/var/root:/bin/sh\n")
os.symlink("private/etc", os.path.join(src, "etc"))
expect["/etc"] = ["link", "-> private/etc"]
w("dev/console")                         # declared a char device by the manifest
os.makedirs(os.path.join(src, "private/tmp"))
os.chmod(os.path.join(src, "private/tmp"), 0o777)
os.mkfifo(os.path.join(src, "private/tmp/fifo"), 0o640)
expect["/private/tmp/fifo"] = ["fifo", "mode=0640", "size=0"]
expect["/private/tmp"] = ["dir", "mode=01777"]
expect["/dev/console"] = ["char", "mode=0600", "rdev=0x0"]
# sparse file
with open(w("private/var/vm/sleepimage"), "r+b") as f:
    f.seek(64 << 20)
    f.write(b"E")
expect["/private/var/vm/sleepimage"] = ["file", "size=%d" % ((64 << 20) + 1)]

# AppleDouble companion: FinderInfo, xattrs (one large -> sidecar), resource fork
plist = b"<?xml version='1.0'?><plist/>"
w("Applications/App.app/Contents/Info.plist", plist)
big = sample(5000, 7)
w("Applications/App.app/Contents/._Info.plist",
  appledouble(b"TEXTttxt", {"com.apple.quarantine": b"0081;5f;Safari;", "com.example.big": big}, b"RSRC-DATA"))
expect["/Applications/App.app/Contents/Info.plist"] = [
    "xattrs=", "com.apple.FinderInfo:32", "com.apple.quarantine:15", "com.example.big:5000",
    "com.apple.ResourceFork:9", "fnv=" + fnv(plist)]
# native Linux-side user.* xattr
p = w("Library/Spotlight/x.mdimporter", b"x")
os.setxattr(p, "user.com.apple.metadata:kMDItemWhereFroms", b"bplist00")
expect["/Library/Spotlight/x.mdimporter"] = ["com.apple.metadata:kMDItemWhereFroms:8"]

# decmpfs-compressed files (empty data fork + xattrs in AppleDouble), flags=compressed in manifest
z3 = sample(3000, 1)
w("usr/lib/z3")
w("usr/lib/._z3", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(3, len(z3), zlib.compress(z3))}))
expect["/usr/lib/z3"] = ["size=%d" % len(z3), "fnv=" + fnv(z3), "flags=0x0"]
z3r = b"tiny"
w("usr/lib/z3raw")
w("usr/lib/._z3raw", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(3, 4, b"\x0f" + z3r)}))
expect["/usr/lib/z3raw"] = ["size=4", "fnv=" + fnv(z3r)]
z4 = sample(150000, 2)
w("usr/lib/z4")
w("usr/lib/._z4", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(4, len(z4))}, zlib_rsrc(z4)))
expect["/usr/lib/z4"] = ["size=%d" % len(z4), "fnv=" + fnv(z4)]
r1 = b"type1-inline-data"
w("usr/lib/r1")
w("usr/lib/._r1", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(1, len(r1), r1)}))
expect["/usr/lib/r1"] = ["size=%d" % len(r1), "fnv=" + fnv(r1)]
# types 9/10: uncompressed chunks behind a 0xCC marker byte (as found in macOS 26 cryptex images)
r9 = b"APPLsfri"
w("usr/lib/r9")
w("usr/lib/._r9", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(9, len(r9), b"\xcc" + r9)}))
expect["/usr/lib/r9"] = ["size=%d" % len(r9), "fnv=" + fnv(r9)]
r10 = sample(0x10000 + 777, 8)
w("usr/lib/r10")
w("usr/lib/._r10", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(10, len(r10))},
                               table_rsrc([b"\xcc" + r10[:0x10000], b"\xcc" + r10[0x10000:]])))
expect["/usr/lib/r10"] = ["size=%d" % len(r10), "fnv=" + fnv(r10)]
if lz:
    v7 = sample(3500, 3)
    w("usr/lib/v7")
    w("usr/lib/._v7", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(7, len(v7), lzvn_raw(v7))}))
    expect["/usr/lib/v7"] = ["size=%d" % len(v7), "fnv=" + fnv(v7)]
    v8 = sample(0x10000 + 3000, 4)
    # chunk 0: 64 KiB in pieces < 4096 is impossible for one LZVN stream from lzfse, so chunk 0 is
    # stored raw (0x06 marker) and chunk 1 is a genuine LZVN stream
    w("usr/lib/v8")
    w("usr/lib/._v8", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(8, len(v8))},
                                  table_rsrc([b"\x06" + v8[:0x10000], lzvn_raw(v8[0x10000:])])))
    expect["/usr/lib/v8"] = ["size=%d" % len(v8), "fnv=" + fnv(v8)]
    f11 = sample(200000, 5)
    w("usr/lib/f11")
    w("usr/lib/._f11", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(11, len(f11), lzfse_enc(f11))}))
    expect["/usr/lib/f11"] = ["size=%d" % len(f11), "fnv=" + fnv(f11)]
    f12 = sample(0x20000 + 100, 6)
    w("usr/lib/f12")
    w("usr/lib/._f12", appledouble(b"", {"com.apple.decmpfs": decmpfs_hdr(12, len(f12))},
                                   table_rsrc([lzfse_enc(f12[:0x10000]), lzfse_enc(f12[0x10000:0x20000]),
                                               lzfse_enc(f12[0x20000:])])))
    expect["/usr/lib/f12"] = ["size=%d" % len(f12), "fnv=" + fnv(f12)]
else:
    print("note: liblzfse not found, skipping LZVN/LZFSE vectors")

# numeric mtree flag bits (0x200000 has no mtree name)
w("usr/lib/tagged", b"t")
expect["/usr/lib/tagged"] = ["flags=0x280000"]

# firmlinks + Data volume
w("usr/share/firmlinks", b"/Users\tUsers\n/Library\tLibrary\n/private/var/db\tprivate/var/db\n")
w("Users/alice/notes.txt", b"hello", root=data)
os.chmod(os.path.join(data, "Users/alice"), 0o700)
w("Library/Preferences/com.apple.loginwindow.plist", b"prefs", root=data)
w("private/var/db/.AppleSetupDone", b"", root=data)
expect["/Users/alice/notes.txt"] = ["uid=0", "fnv=" + fnv(b"hello")]   # host uid mapped by --uid-map
expect["/Users/alice"] = ["dir", "mode=0700"]
expect["/Library/Preferences/com.apple.loginwindow.plist"] = ["file", "uid=0"]
expect["/private/var/db/.AppleSetupDone"] = ["file", "size=0"]
expect["/System/Volumes/Data"] = ["link", "-> ../../.."]

# case collision (warning only)
w("usr/share/Doc", b"1")
w("usr/share/doc", b"2")

myuid, mygid = os.getuid(), os.getgid()
with open(os.path.join(base, "root.mtree"), "w") as f:
    f.write("#mtree\n/set type=file uid=0 gid=0\n")
    f.write(". type=dir mode=0755\n")
    f.write("usr type=dir mode=0755\n")
    f.write("    bin type=dir mode=0755\n")
    f.write("        su mode=04755 flags=schg\n")
    f.write("    ..\n")
    f.write("    lib type=dir\n")
    for nm in ("z3", "z3raw", "z4", "r1", "r9", "r10", "v7", "v8", "f11", "f12"):
        f.write("        %s mode=0755 flags=compressed\n" % nm)
    f.write("        tagged mode=0644 flags=restricted,0x200000\n")
    f.write("    ..\n..\n")
    f.write("./dev/console type=char mode=0600 device=0,0\n")
    f.write("./private/tmp type=dir mode=01777\n")
    f.write("./bin/ls mode=0555 uid=0 gid=0\n")

# ---------------- run ----------------

cmd = [sys.executable, "-I", IMPORTER, "--mtree", os.path.join(base, "root.mtree"), "--data", data,
       "--uid-map", "%d:0" % myuid, "--gid-map", "%d:0" % mygid, "--case-check", "warn", src, dst]
r = subprocess.run(cmd, capture_output=True, text=True)
print(r.stdout.strip())
if r.stderr.strip():
    print(r.stderr.strip())
check(r.returncode == 0, "importer exit code %d" % r.returncode)
check("case collision in /usr/share" in r.stderr, "case collision warning")

ls = subprocess.run([HFSLS, dst], capture_output=True, text=True)
check(ls.returncode == 0, "hfsls exit code %d (%s)" % (ls.returncode, ls.stderr.strip()))
lines = {}
for line in ls.stdout.splitlines():
    p, _, rest = line.partition(" ")
    lines[p] = rest
for p, subs in sorted(expect.items()):
    got = lines.get(p)
    if got is None:
        check(False, "missing %s" % p)
        continue
    for s in subs:
        check(s in got, "%s: expected %r in %r" % (p, s, got))
# hard links preserved
ino = lambda p: lines.get(p, "ino=?").split("ino=")[1].split()[0]
check(ino("/bin/ls") == ino("/bin/["), "hard link /bin/[ shares inode with /bin/ls")
check("nlink=2" in lines["/bin/ls"] and "mode=0555" in lines["/bin/ls"], "/bin/ls nlink/mode")
# AppleDouble files were consumed, store hidden, setuid never on the host inode
check(not any("/._" in p for p in lines), "no ._ files in the export")
check(not any(".xnu-um" in p for p in lines), "store hidden")
st = os.stat(os.path.join(dst, "usr/bin/su"))
check((st.st_mode & 0o7000) == 0, "host inode of /usr/bin/su has no setuid bit")
check(os.path.getsize(os.path.join(dst, "private/var/vm/sleepimage")) == (64 << 20) + 1, "sparse size")
check(os.stat(os.path.join(dst, "private/var/vm/sleepimage")).st_blocks < 1024, "sparse blocks")
check(len(os.listdir(os.path.join(dst, ".xnu-um/xattr"))) == 1, "one sidecar (com.example.big)")
# no decmpfs leftovers
check(not any("com.apple.decmpfs" in v for v in lines.values()), "decmpfs xattrs dropped")

# re-import of an export is lossless (user.xnu-um.* and the sidecar are carried over)
dst2 = os.path.join(base, "export2")
r2 = subprocess.run([sys.executable, "-I", IMPORTER, dst, dst2], capture_output=True, text=True)
check(r2.returncode == 0, "re-import exit %d %s" % (r2.returncode, r2.stderr))
ls2 = subprocess.run([HFSLS, dst2], capture_output=True, text=True)
strip = lambda out: sorted(" ".join(w for w in l.split() if not w.startswith("ino=")) for l in out.splitlines())
a1, a2 = strip(ls.stdout), strip(ls2.stdout)
check(a1 == a2, "re-import listing identical: " + repr([x for x in a1 if x not in a2][:3]) + " vs " +
      repr([x for x in a2 if x not in a1][:3]))

# --decmpfs fail
r3 = subprocess.run([sys.executable, "-I", IMPORTER, "--decmpfs", "fail", src, os.path.join(base, "e3")],
                    capture_output=True, text=True)
check(r3.returncode == 1 and "decmpfs-compressed" in r3.stderr, "--decmpfs fail")

if fails:
    print(ls.stdout)
else:
    print("sample listing:")
    for p in ("/usr/bin/su", "/dev/console", "/private/tmp", "/etc", "/usr/lib/z4",
              "/Applications/App.app/Contents/Info.plist", "/System/Volumes/Data"):
        print("  ", p, lines.get(p))
shutil.rmtree(base)
print("test_import: %d checks, %d failures" % (checks, fails))
sys.exit(1 if fails else 0)
