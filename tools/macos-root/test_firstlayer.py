#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""test_firstlayer.py [SCRATCH_DIR]: tests for tools/macos-root/firstlayer.py on a made-up upper. Nothing is booted and
no macOS file is read. Everything goes into a new mktemp folder under SCRATCH_DIR [$WORK/scratch]; nothing is deleted.
Needs a file system with birth times (ext4, xfs, btrfs) for the symlink records. The tool's rule for free space (25 GiB
and more) is not this machine's business: the tests give the tool a number of their own, and check the rule with it."""
import os, plistlib, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
# firstlayer.py as a program, but free() answers argv[2] GiB
TOOL = "import sys; sys.path.insert(0, sys.argv.pop(1)); import firstlayer; g = int(sys.argv.pop(1)) << 30; " \
       "firstlayer.free = lambda path: g; firstlayer.main()"
base = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(R), "scratch")
os.makedirs(base, exist_ok=True)
D = os.path.realpath(tempfile.mkdtemp(prefix="firstlayer.", dir=base))
sys.path.insert(0, HERE)
import firstlayer  # noqa: E402

n = fails = 0


def check(name, ok, more=""):
    global n, fails
    n += 1
    if not ok:
        fails += 1
        print("FAIL %s: %s" % (name, more))


def run(*args, free=100):
    p = subprocess.run([sys.executable, "-I", "-B", "-c", TOOL, HERE, str(free)] + list(args), capture_output=True,
                       text=True)
    return p.returncode, p.stdout + p.stderr


def put(path, data=b"x", meta=None, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    os.chmod(path, mode)
    if meta:
        os.setxattr(path, "user.xnu-um.meta", meta.encode())


def mark(path, meta, key="user.xnu-um.meta"):
    os.setxattr(path, key, meta.encode(), follow_symlinks=False)


# a seed run's upper: the stores, a user's home, things that must stay out, hostfs's store
U = os.path.join(D, "ovl/seed/upper")
L = os.path.join(D, "lower")
DV = "private/var/folders/zz/zz0/0/com.apple.LaunchServices.dv"
put(os.path.join(U, DV, "com.apple.LaunchServices-1-v2.csstore"), os.urandom(300000), "v1 mode=0100644 uid=0 gid=0")
mark(os.path.join(U, DV), "v1 mode=040755 uid=0 gid=0 flags=0x0")
mark(os.path.join(U, "private/var/folders/zz/zz0"), "y", "user.overlay.opaque")
for p in ("private", "private/var", "private/var/folders", "private/var/folders/zz", "private/var/folders/zz/zz0",
          "private/var/folders/zz/zz0/0"):
    os.makedirs(os.path.join(L, p), exist_ok=True)
    mark(os.path.join(L, p), "v1 mode=040755 uid=0 gid=0 flags=0x0")
C = os.path.join(U, "Users/user/Library/Caches/x")
put(os.path.join(C, "a.plist"), b"plain", "v1 mode=0100644 uid=501 gid=20 flags=0x0")
put(os.path.join(C, "big.plist"), b"big", "v1 mode=0100644 uid=501 gid=20 flags=0x0")
put(os.path.join(C, "low.plist"), b"low")
put(os.path.join(U, "Users/user/Library/Keychains/login.keychain-db"), b"secret")
put(os.path.join(U, "private/var/db/diagnostics/x/log"), b"log")
put(os.path.join(U, "private/var/containers/Data/P/Library/Application Support/com.apple.TCC/o.plist"), b"tcc")
put(os.path.join(U, "Users/user/Library/Caches/com.apple.routined/Cache.sqlite"), b"where")
put(os.path.join(U, "cores/core.1"), b"core")
put(os.path.join(U, ".xnu-um/xattr/00112233445566aa"), os.urandom(5000))
put(os.path.join(U, ".xnu-um/xattr/ffffffffffffffff"), os.urandom(5000))        # an orphan: stays out
put(os.path.join(L, ".xnu-um/xattr/00112233445566bb"), os.urandom(5000))
mark(os.path.join(C, "big.plist"), "00112233445566aa", "user.xnu-um.r.com.apple.ResourceFork")
mark(os.path.join(C, "low.plist"), "00112233445566bb", "user.xnu-um.r.com.apple.FinderInfo")
os.symlink("a.plist", os.path.join(C, "withrec"))
os.symlink("a.plist", os.path.join(C, "norec"))
os.makedirs(os.path.join(U, ".xnu-um/link"))
rec = firstlayer.link_rec_name(os.path.join(C, "withrec"))
check("host file system keeps birth times", rec is not None)
os.symlink("v1 mode=0120755 uid=501 gid=20 flags=0x0", os.path.join(U, ".xnu-um/link", rec))
os.symlink("v1 mode=0120755 uid=7 gid=7 flags=0x0", os.path.join(U, ".xnu-um/link/1.1"))       # stale: stays out
Y = os.path.join(D, "layer")
os.makedirs(Y)

# ls
rc, out = run("ls", U, Y + "/ls", "--plan")
check("ls: a folder without marks and no lowers is refused", rc == 1 and "no owner mark" in out, out)
rc, out = run("ls", U, Y + "/ls", "--write", "--lowers=" + L, free=27)
check("ls: too little free space is refused, nothing written", rc == 1 and "not enough free space" in out and
      os.listdir(Y) == [], out)
rc, out = run("ls", U, Y + "/ls", "--write", "--lowers=" + L, free=28)
check("ls: written", rc == 0 and "all checked equal" in out, out)
check("ls: folder marks from the lower", os.getxattr(os.path.join(Y, "ls/private/var"), "user.xnu-um.meta") ==
      b"v1 mode=040755 uid=0 gid=0 flags=0x0")
check("ls: no opaque mark", "user.overlay.opaque" not in os.listxattr(os.path.join(Y, "ls/private/var/folders/zz/zz0")))
check("ls: only the store", not os.path.exists(os.path.join(Y, "ls/Users")))
rc, out = run("ls", U, Y + "/ls", "--write", "--lowers=" + L)
check("ls: an existing layer is refused", rc == 1 and "exists" in out, out)

# wide
rc, out = run("wide", U, Y + "/w", "--plan")
check("wide: a sidecar only a lower has needs --lowers", rc == 1 and "neither in UPPER nor in LOWERS" in out, out)
rc, out = run("wide", U, Y + "/w", "--write", "--lowers=" + L)
check("wide: written", rc == 0 and "all checked equal" in out, out)
W = os.path.join(Y, "w")
for p in ("Users/user/Library/Keychains", "private/var/db/diagnostics",
          "private/var/containers/Data/P/Library/Application Support/com.apple.TCC",
          "Users/user/Library/Caches/com.apple.routined", "cores", ".xnu-um/xattr/ffffffffffffffff", ".xnu-um/link/1.1",
          ".xnu-um/xattr/00112233445566bb"):
    check("wide: left out " + p, not os.path.lexists(os.path.join(W, p)))
check("wide: opaque mark kept",
      os.getxattr(os.path.join(W, "private/var/folders/zz/zz0"), "user.overlay.opaque") == b"y")
with open(os.path.join(U, ".xnu-um/xattr/00112233445566aa"), "rb") as a, \
        open(os.path.join(W, ".xnu-um/xattr/00112233445566aa"), "rb") as b:
    check("wide: the named sidecar copied", a.read() == b.read())
nr = firstlayer.link_rec_name(os.path.join(W, "Users/user/Library/Caches/x/withrec"))
check("wide: symlink record under its new name", nr != rec and
      os.readlink(os.path.join(W, ".xnu-um/link", nr)) == "v1 mode=0120755 uid=501 gid=20 flags=0x0")
check("wide: no record for a symlink without one",
      len(os.listdir(os.path.join(W, ".xnu-um/link"))) == 1)
with open(W + ".excluded.txt") as f:
    ex = f.read()
check("wide: the excluded list names the rules", "extra-exclude private/var/db/d" in ex and "extra-pattern" in ex and
      "exclude-list Users/user/Librar" in ex, ex)

# verify
rc, out = run("verify", W)
check("verify: passes", rc == 0 and "equals its list" in out, out)
rc, out = run("verify", W, "00")
check("verify: a wrong LAYSHA is refused", rc == 1, out)
rc, out = run("verify", Y + "/ls")
check("verify: an ls layer passes", rc == 0, out)
with open(os.path.join(W, "Users/user/Library/Caches/x/a.plist"), "ab") as f:
    f.write(b"!")
put(os.path.join(W, "Users/extra"), b"e")
rc, out = run("verify", W)
check("verify: a change and an extra entry are found", rc == 1 and "DIFFERS: F Users/user/Library/Caches/x/a.plist" in
      out and "NOT IN THE LIST: Users/extra" in out, out)

# stamps
F = os.path.join(D, "first")
for p, m in (("Users", "v1 mode=040755 uid=0 gid=80 flags=0x0"),
             ("Users/user", "v1 mode=040750 uid=501 gid=20 flags=0x0"),
             ("Users/user/Library", "v1 mode=040700 uid=501 gid=20 flags=0x0"),
             ("Users/user/Library/Preferences", "v1 mode=040700 uid=501 gid=20 flags=0x0")):
    os.makedirs(os.path.join(F, p))
    mark(os.path.join(F, p), m)
SV = os.path.join(D, "SystemVersion.plist")
with open(SV, "wb") as f:
    plistlib.dump({"ProductVersion": "27.3.1", "ProductBuildVersion": "26C91"}, f)
rc, out = run("stamps", F, SV, Y + "/st", "--write")
check("stamps: refused without the migrated user state", rc == 1 and "no stamps written" in out, out)
put(os.path.join(F, "Users/user/Library/ContainerManager/mcm_migration_status.plist"), b"m")
put(F + ".list", b"")
rc, out = run("stamps", F, os.path.join(D, "none.plist"), Y + "/st", "--write")
check("stamps: an unreadable SystemVersion stops it", rc == 1 and "no stamps written" in out, out)
put(os.path.join(D, "bad.plist"), b"garbage")
rc, out = run("stamps", F, os.path.join(D, "bad.plist"), Y + "/st", "--write")
check("stamps: a broken SystemVersion stops it", rc == 1, out)
rc, out = run("stamps", F, SV, Y + "/st", "--write")
check("stamps: written", rc == 0 and "written: 5 entries" in out, out)
p = os.path.join(Y, "st/Users/user/Library/Preferences/loginwindow.plist")
with open(p, "rb") as f:
    st = plistlib.load(f)
check("stamps: the four keys", st == {"SystemVersionStampAsString": "27.3.1", "SystemVersionStampAsNumber": 453181696,
                                      "BuildVersionStampAsString": "26C91", "BuildVersionStampAsNumber": 54659936}, st)
check("stamps: owner and mode", os.getxattr(p, "user.xnu-um.meta") == b"v1 mode=0100600 uid=501 gid=20 flags=0x0" and
      os.lstat(p).st_mode & 0o7777 == 0o600)
check("stamps: folders as FIRST", os.getxattr(os.path.join(Y, "st/Users/user"), "user.xnu-um.meta") ==
      b"v1 mode=040750 uid=501 gid=20 flags=0x0")
rc, out = run("verify", Y + "/st")
check("stamps: the layer verifies", rc == 0, out)
rc, out = run("stamps", F, SV, Y + "/st", "--write")
check("stamps: an existing layer is refused", rc == 1 and "exists" in out, out)
rc, out = run("--selftest")
check("selftest", rc == 0 and "0 failures" in out, out)

# every path of the macOS 27 additions stays out, one check each; a log folder deeper down stays, empty
EX = ("private/var/db/SystemKey", "private/etc/krb5.keytab", "private/var/db/.configureLocalKDC",
      "private/var/db/lockdown/p.plist", "private/var/db/fpsd/f", "private/var/db/xnu-um/hints/h",
      "Users/user/Library/Caches/com.apple.appleaccountd/c",
      "Users/user/Library/Preferences/com.apple.appleaccountd.plist",
      "Users/user/Library/Caches/com.apple.amsaccountsd/c",
      "Library/Preferences/com.apple.security.systemidentities.plist",
      "Users/user/Library/Group Containers/g/Library/com.apple.kvs/ChangeTokens/t",
      "private/var/containers/Data/ProtectedSystem/U/Data/Library/com.apple.DeviceConfiguration/ExchangeAccounts",
      "private/var/folders/zz/zz0/0/Store/EncryptedDatabase",
      "private/var/folders/zz/zz0/0/com.apple.ScreenTimeAgent/t",
      "private/var/folders/zz/zz0/C/com.apple.trustd/c", "private/var/folders/zz/zz0/0/com.apple.tccd/c",
      "private/var/folders/zz/zz0/0/com.apple.appleaccountd/c",
      "private/var/folders/zz/zz0/T/tmp", "private/var/db/DiagnosticsReporter/current.ale.crash",
      "private/var/db/com.apple.DumpPanic.panicLogPathBreadcrumb", "Library/Application Support/CrashReporter/r",
      "private/var/containers/Data/System/A/Data/Library/Logs/l.log", "private/var/db/appinstalld/Library/Logs/l",
      "Users/user/Library/Group Containers/com.apple.settingshost.diagnostics/d", "private/etc/nologin",
      "System/Volumes/Data/.fseventsd/f",
      "Library/Preferences/com.apple.PowerManagement.0A1B2C3D-0000-1111-2222-334455667788.plist",
      "Users/user/Library/DuetExpertCenter/streams/x.DeviceId.uuid", "private/var/db/diagnostics/p/l",
      "private/var/db/dscsym/s", "cores/core.2", "Users/user/Library/Caches/com.apple.routined/c",
      "private/var/containers/Data/P/Library/Application Support/com.apple.TCC/t")
U2 = os.path.join(D, "ovl/seed2/upper")
for p in EX:
    put(os.path.join(U2, p), b"k")
put(os.path.join(U2, "Users/user/Library/DuetExpertCenter/streams/kept.plist"), b"usage")
os.makedirs(os.path.join(U2, "private/var/db/SystemKeys"))
rc, out = run("wide", U2, Y + "/w2", "--write")
check("additions: written", rc == 0, out)
for p in EX:
    check("additions: left out " + p, not os.path.lexists(os.path.join(Y, "w2", p)))
check("additions: a log folder deeper down stays, empty",
      os.listdir(os.path.join(Y, "w2/private/var/containers/Data/System/A/Data/Library/Logs")) == [])
check("additions: the test user's usage history stays",
      os.path.isfile(os.path.join(Y, "w2/Users/user/Library/DuetExpertCenter/streams/kept.plist")))

# owner records: a symlink copied up in the seed run, one only a lower has, and an unclear case
U3, L3 = os.path.join(D, "ovl/seed3/upper"), os.path.join(D, "lower3")
for b in (U3, L3):
    os.makedirs(os.path.join(b, "private/var"), exist_ok=True)
    os.makedirs(os.path.join(b, "Users/user/Desktop"), exist_ok=True)
os.makedirs(os.path.join(U3, ".xnu-um/link"))
os.symlink("../target", os.path.join(L3, "Users/user/Desktop/up"))           # the lower's link
os.symlink("../target", os.path.join(U3, "Users/user/Desktop/up"))           # its copy-up in the upper
os.symlink("../only", os.path.join(L3, "Users/user/Desktop/low"))            # only the lower has it
li, _ = firstlayer.ino_btime(os.path.join(L3, "Users/user/Desktop/up"))
_, ub = firstlayer.ino_btime(os.path.join(U3, "Users/user/Desktop/up"))
os.symlink("v1 mode=0120755 uid=501 gid=20 flags=0x0", os.path.join(U3, ".xnu-um/link", "%x.%x" % (li, ub)))
lowrec = firstlayer.link_rec_name(os.path.join(L3, "Users/user/Desktop/low"))
os.symlink("v1 mode=0120700 uid=501 gid=20 flags=0x0", os.path.join(U3, ".xnu-um/link", lowrec))
rc, out = run("wide", U3, Y + "/w3", "--write", "--lowers=" + L3)
check("records: written", rc == 0 and "1 records of symlinks in LOWERS carried; 0 records of no symlink" in out, out)
nr = firstlayer.link_rec_name(os.path.join(Y, "w3/Users/user/Desktop/up"))
check("records: a copied-up symlink keeps its record under its new name",
      os.readlink(os.path.join(Y, "w3/.xnu-um/link", nr)) == "v1 mode=0120755 uid=501 gid=20 flags=0x0")
check("records: a lower symlink's record is carried as it is",
      os.readlink(os.path.join(Y, "w3/.xnu-um/link", lowrec)) == "v1 mode=0120700 uid=501 gid=20 flags=0x0")
rc, out = run("verify", Y + "/w3")
check("records: the layer verifies", rc == 0, out)
U4 = os.path.join(D, "ovl/seed4/upper")
os.makedirs(os.path.join(U4, "private/var"))
os.makedirs(os.path.join(U4, ".xnu-um/link"))
os.makedirs(os.path.join(U4, "Users/user/Desktop"))
os.symlink("../t", os.path.join(U4, "Users/user/Desktop/up"))
_, ub4 = firstlayer.ino_btime(os.path.join(U4, "Users/user/Desktop/up"))
os.symlink("v1 mode=0120755 uid=501 gid=20 flags=0x0", os.path.join(U4, ".xnu-um/link", "%x.%x" % (12345, ub4)))
rc, out = run("wide", U4, Y + "/w4", "--plan", "--lowers=" + L3)
check("records: a record that fits only by birth time stops the tool", rc == 1 and "fits no symlink" in out, out)


# the smaller refusals
def refused(name, setup, text):
    u = os.path.join(D, "ovl", name, "upper")
    os.makedirs(os.path.join(u, "private/var"))
    setup(u)
    rc, out = run("wide", u, os.path.join(Y, name), "--plan")
    check("refuses: " + name, rc == 1 and text in out, out)


refused("unreadable", lambda u: (os.makedirs(os.path.join(u, "Users/x")), os.chmod(os.path.join(u, "Users/x"), 0)),
        "cannot read")
refused("newline", lambda u: put(os.path.join(u, "Users/a\nb"), b"n"), "newline")
refused("whiteoutmark", lambda u: (put(os.path.join(u, "Users/w"), b""),
                                   mark(os.path.join(u, "Users/w"), "y", "user.overlay.whiteout")), "whiteout")
os.chmod(os.path.join(D, "ovl/unreadable/upper/Users/x"), 0o755)
U5 = os.path.join(D, "ovl/seed5/upper")
put(os.path.join(U5, "private/var/a"), b"h")
os.link(os.path.join(U5, "private/var/a"), os.path.join(U5, "private/var/b"))
put(os.path.join(U5, "Users/user/Icon\r"), b"icon")
rc, out = run("wide", U5, Y + "/w5", "--write")
check("hard links are counted", rc == 0 and "2 files with more than one name" in out, out)
rc, out = run("verify", Y + "/w5")
check("a name with a carriage return verifies", rc == 0, out)

print("test_firstlayer: %d checks, %d failures (%s)" % (n, fails, D))
sys.exit(1 if fails else 0)
