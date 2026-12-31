#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""test_mkcmd.py [SCRATCH_DIR]: tests for tools/macos-root/mkcmd.py (rootfs agent).

1. split_cmds(): a CMD line is never cut at ';' (only at top-level newlines); multi-line blocks, quotes and
   backslash-newline stay one piece.
2. End to end: mkcmd.py --cmd-file into a throwaway run root (a new mktemp dir under SCRATCH_DIR [/tmp]; nothing is
   deleted, AGENTS.md), then the generated Library/xnu-um/cmd.sh runs under the host's /bin/sh with --halt none:
   a one-line wait loop must run in one shell (its variable survives), and the marker lines must be exact.
Run: python3 -I -B tools/macos-root/test_mkcmd.py [scratch-dir]. Prints "test_mkcmd: N checks, 0 failures".
"""
import importlib.util, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("mkcmd", os.path.join(HERE, "mkcmd.py"))
mkcmd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mkcmd)

n = fails = 0


def check(name, got, want):
    global n, fails
    n += 1
    if got != want:
        fails += 1
        print("FAIL %s:\n  got  %r\n  want %r" % (name, got, want))


S = mkcmd.split_cmds
check("one line with ;", S("sw_vers; uname -a; ls -la /"), ["sw_vers; uname -a; ls -la /"])
loop = 'i=0; while [ $i -lt 3 ]; do i=$((i+1)); done; echo "i=$i"'
check("wait loop line", S(loop), [loop])
check("lines", S("a\nb; c\n\n  d  \n"), ["a", "b; c", "d"])
check("multi-line if", S("if true; then\n  echo y\nfi\necho z"), ["if true; then\n  echo y\nfi", "echo z"])
check("multi-line while", S("while false\ndo\n  :\ndone; echo w"), ["while false\ndo\n  :\ndone; echo w"])
check("case ;; and )", S("case x in x) echo x;; *) echo o;; esac\necho n"),
      ["case x in x) echo x;; *) echo o;; esac", "echo n"])
check("quoted newline", S("echo 'a\nb'\necho c"), ["echo 'a\nb'", "echo c"])
check("backslash-newline", S("echo a \\\n  b\necho c"), ["echo a \\\n  b", "echo c"])
check("subshell over lines", S("( echo a\n  echo b )\necho c"), ["( echo a\n  echo b )", "echo c"])
check("$(...) over lines", S("x=$(echo a\necho b); echo $x"), ["x=$(echo a\necho b); echo $x"])
check("comment line", S("# note; not run\necho a # tail; ignored"), ["echo a"])

# end to end through the generated runner
base = sys.argv[1] if len(sys.argv) > 1 else None
root = tempfile.mkdtemp(prefix="mkcmd-test.", dir=base)
os.makedirs(os.path.join(root, "private/var/db"))
os.makedirs(os.path.join(root, "Library"))
cmds = loop + "\nfalse; echo after-false\necho two; exit 3\n"
cf = os.path.join(root, "cmds.txt")
with open(cf, "w") as f:
    f.write(cmds)
r = subprocess.run([sys.executable, "-I", "-B", os.path.join(HERE, "mkcmd.py"), root, "--cmd-file", cf,
                    "--timeout", "20", "--halt", "none"], capture_output=True, text=True)
check("mkcmd rc", r.returncode, 0)
sh = os.path.join(root, "Library/xnu-um/cmd.sh")
out = subprocess.run(["/bin/sh", sh], capture_output=True, text=True, timeout=120).stdout
lines = [x for x in out.splitlines() if x.strip()]
check("runner output", lines, [
    "=== xnu-um-cmd BEGIN ===",
    "+ " + loop, "i=3",
    "+ false; echo after-false", "after-false",
    "+ echo two; exit 3", "two", "[rc=3]",
    "=== xnu-um-cmd END rc=1 ==="])
# --merge: nested keys merged into a daemon-owned plist, its other keys and binary format kept, no rewrite when equal
import plistlib
pdir = os.path.join(root, "Library/Preferences")
os.makedirs(pdir)
pm = os.path.join(pdir, "com.apple.PowerManagement.plist")
with open(pm, "wb") as f:
    plistlib.dump({"AC Power": {"System Sleep Timer": 10, "Disk Sleep Timer": 10}, "SystemPowerSettings": {"x": True}},
                  f, fmt=plistlib.FMT_BINARY)
src = os.path.join(HERE, "power-nosleep.plist")
M = lambda: subprocess.run([sys.executable, "-I", "-B", os.path.join(HERE, "mkcmd.py"), root, "--merge", src,
                            "Library/Preferences/com.apple.PowerManagement.plist"], capture_output=True, text=True)
r = M()
check("merge rc", r.returncode, 0)
with open(pm, "rb") as f:
    raw = f.read()
got = plistlib.loads(raw)
check("merge binary kept", raw.startswith(b"bplist"), True)
check("merge other keys kept", got["SystemPowerSettings"], {"x": True})
check("merge timers", [got["AC Power"][k] for k in ("System Sleep Timer", "Disk Sleep Timer", "Display Sleep Timer",
                                                     "Standby Enabled", "AutoPowerOff Enabled", "Hibernate Mode")],
      [0, 0, 0, 0, 0, 0])
r = M()
check("merge idempotent", "already has the keys" in r.stdout, True)
r = subprocess.run([sys.executable, "-I", "-B", os.path.join(HERE, "mkcmd.py"), root, "--merge", src,
                    "Library/Preferences/new.plist"], capture_output=True, text=True)
with open(os.path.join(pdir, "new.plist"), "rb") as f:
    check("merge creates", plistlib.load(f)["AC Power"]["System Sleep Timer"], 0)
# --byhost: the IOPlatformUUID of a system-id, as two run roots' guests named their ByHost files (rootfs us0, us2)
check("host_uuid us0", mkcmd.host_uuid("D075F87B-4948-4C84-A545-9E3CBDD387FD"), "952ABE6E-E142-56AD-A53E-28952917E2F3")
check("host_uuid us2", mkcmd.host_uuid("82b575ec-e937-43b9-9ca0-03a2c37ec4cd"), "E1AB74B5-A267-5AB1-A305-2F73A86A1CA6")
# --merge-user: no user yet -> skipped, rc 0; with a user record and home -> 0700 ByHost dir and 0600 file, 501:20
ss = os.path.join(HERE, "screensaver-idle0.plist")
MU = lambda: subprocess.run([sys.executable, "-I", "-B", os.path.join(HERE, "mkcmd.py"), root, "--byhost",
                             "82B575EC-E937-43B9-9CA0-03A2C37EC4CD", "--merge-user", "user", ss,
                             "Library/Preferences/ByHost/com.apple.screensaver.@BYHOST@.plist"],
                            capture_output=True, text=True)
r = MU()
check("merge-user no user rc", r.returncode, 0)
check("merge-user no user skipped", "not merged" in r.stdout, True)
ud = os.path.join(root, "private/var/db/dslocal/nodes/Default/users")
os.makedirs(ud)
with open(os.path.join(ud, "user.plist"), "wb") as f:
    plistlib.dump({"name": ["user"], "uid": ["501"], "gid": ["20"], "home": ["/Users/user"]}, f)
os.makedirs(os.path.join(root, "Users/user/Library/Preferences"))
r = MU()
check("merge-user rc", r.returncode, 0)
bh = os.path.join(root, "Users/user/Library/Preferences/ByHost")
fp = os.path.join(bh, "com.apple.screensaver.E1AB74B5-A267-5AB1-A305-2F73A86A1CA6.plist")
xa = lambda p: os.getxattr(p, "user.xnu-um.meta", follow_symlinks=False).decode()
check("merge-user dir meta", xa(bh), "v1 mode=040700 uid=501 gid=20 flags=0x0")
check("merge-user file meta", xa(fp), "v1 mode=0100600 uid=501 gid=20 flags=0x0")
with open(fp, "rb") as f:
    check("merge-user idleTime", plistlib.load(f), {"idleTime": 0})
check("merge-user no temp left", [f for f in os.listdir(bh) if f.endswith(".xnu-um-new")], [])
# a file the guest wrote (binary, other keys, its own metadata): idleTime set, the rest and owner/mode kept
with open(fp, "wb") as f:
    plistlib.dump({"idleTime": 1200, "moduleDict": {"moduleName": "Aerial"}}, f, fmt=plistlib.FMT_BINARY)
os.setxattr(fp, "user.xnu-um.meta", b"v1 mode=0100600 uid=501 gid=20 btime=1", follow_symlinks=False)
with open(os.path.join(bh, "com.apple.Spotlight.00000000-0000-5000-8000-000000000000.plist"), "wb") as f:
    plistlib.dump({}, f)
r = MU()
with open(fp, "rb") as f:
    raw = f.read()
check("merge-user binary kept", raw.startswith(b"bplist"), True)
check("merge-user keys", plistlib.loads(raw), {"idleTime": 0, "moduleDict": {"moduleName": "Aerial"}})
check("merge-user owner kept", xa(fp), "v1 mode=0100600 uid=501 gid=20 flags=0x0")
check("merge-user other host noted", "1 other host UUID(s)" in r.stdout, True)
check("merge-user idempotent", "already has the keys" in MU().stdout, True)
print("test_mkcmd: %d checks, %d failures (scratch root %s)" % (n, fails, root))
sys.exit(1 if fails else 0)
