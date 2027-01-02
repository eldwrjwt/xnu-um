#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""test_run_macos_layers.py [SCRATCH_DIR]: tests for tools/run-macos.sh's overlay layer stack.

A throwaway work folder K (a new mktemp dir under SCRATCH_DIR [$WORK/scratch]; nothing is deleted, AGENTS.md) gets a copy
of tools/ and a layer tree M, as run-macos takes every layer from its own work folder. M has stand-in layers: root, xnu-um-A/B (mount_hostfs + the link), warm-A/B
(.base), autologin-A/B (user.plist, kcpassword, .base). run-macos runs with M=... LAYERS_ONLY=1, which prints the
resolved stack ("run-macos: lowers ...") and stops before anything is written or started.
1. a fresh run gets the current stack (autologin:warm:xnu-um:root);
2. an existing upper keeps the stack in its lowers file when warm/xnu-um are switched to new versions and the
   autologin symlink still points at a layer made on the old ones (the pin is read first, so this must not exit with
   "was made on ...; rebuild it"), and when autologin is switched too;
3. an AUTOLOGIN upper booted without AUTOLOGIN=1 still refuses; OVL_FRESH=1 moves the upper aside (mv) and takes
   the current stack.
Run: python3 -I -B tools/macos-root/test_run_macos_layers.py. Env RUN_MACOS= tests another copy of the script.
Prints "test_run_macos_layers: N checks, 0 failures".
"""
import os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
n = fails = 0


def check(name, got, want):
    global n, fails
    n += 1
    if got != want:
        fails += 1
        print("FAIL %s:\n  got  %r\n  want %r" % (name, got, want))


def touch(path, data=b""):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def link(m, name, target):
    tmp = os.path.join(m, "layer", ".%s.new" % name)
    os.symlink(target, tmp)
    os.replace(tmp, os.path.join(m, "layer", name))


base = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(R), "scratch")
os.makedirs(base, exist_ok=True)
K = os.path.realpath(tempfile.mkdtemp(prefix="rmlayers-test.", dir=base))
shutil.copytree(os.path.join(R, "tools"), os.path.join(K, "xnu-um", "tools"))
SCRIPT = os.path.join(K, "xnu-um", "tools", "run-macos.sh")
if os.environ.get("RUN_MACOS"):
    shutil.copy(os.environ["RUN_MACOS"], SCRIPT)
M = os.path.join(K, "macos26")
L = os.path.join(M, "layer")
os.makedirs(os.path.join(M, "root"))
for v in "AB":
    x = os.path.join(L, "xnu-um-" + v)
    touch(os.path.join(x, "Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs"))
    os.makedirs(os.path.join(x, "usr/lib"))
    os.symlink("x", os.path.join(x, "usr/lib/libLaunchServicesSupport.dylib"))
    os.makedirs(os.path.join(L, "warm-" + v, "private"))
    touch(os.path.join(L, "warm-%s.base" % v), b"xnu-um-%s\n" % v.encode())
    a = os.path.join(L, "autologin-" + v)
    touch(os.path.join(a, "private/var/db/dslocal/nodes/Default/users/user.plist"))
    touch(os.path.join(a, "private/etc/kcpassword"))
    touch(os.path.join(L, "autologin-%s.base" % v), b"warm-%s xnu-um-%s\n" % (v.encode(), v.encode()))
for name in ("xnu-um", "warm", "autologin"):
    link(M, name, name + "-A")


def stack(v):
    return ":".join("/k%s/layer/%s-%s" % (M[len(K):], n_, v) for n_ in ("autologin", "warm", "xnu-um")) + \
        ":/k%s/root" % M[len(K):]


def run(**env):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("OVL", "AUTOLOGIN", "LEAN", "GUI", "RUN"))}
    e.update({"M": M, "LAYERS_ONLY": "1", "RUN": "t", "AUTOLOGIN": "1"})
    e.update(env)
    r = subprocess.run(["bash", SCRIPT], env=e, capture_output=True, text=True, timeout=120)
    out = [x for x in (r.stdout + r.stderr).splitlines() if x.startswith("run-macos: lowers ")]
    return r.returncode, out[0][len("run-macos: lowers "):] if out else (r.stdout + r.stderr)[-400:]


OD = os.path.join(M, "ovl", "t")
check("fresh: current stack", run(), (0, stack("A")))
# the boot that made the upper: a copied-up file and the pin
touch(os.path.join(OD, "upper", "private/var/log/x"))
touch(os.path.join(OD, "lowers"), (stack("A") + "\n").encode())
os.makedirs(os.path.join(OD, "work"))
check("pinned, nothing switched", run(), (0, stack("A")))
# mid-A/B: warm and xnu-um rebuilt, autologin still the old one (made on warm-A): the pin must win
link(M, "xnu-um", "xnu-um-B")
link(M, "warm", "warm-B")
check("pinned, warm+xnu-um switched, autologin stale", run(), (0, stack("A")))
link(M, "autologin", "autologin-B")
check("pinned, all switched", run(), (0, stack("A")))
check("pinned, explicit OVL_AUTOLOGIN_LAYER ignored", run(OVL_AUTOLOGIN_LAYER=os.path.join(L, "autologin-B")),
      (0, stack("A")))
rc, out = run(AUTOLOGIN="0")
check("pinned AUTOLOGIN upper without AUTOLOGIN=1 refuses", (rc, "made with AUTOLOGIN=1" in out), (1, True))
check("OVL_FRESH=1: current stack", run(OVL_FRESH="1"), (0, stack("B")))
check("OVL_FRESH=1: old run moved aside, not deleted",
      len([d for d in os.listdir(os.path.join(M, "ovl")) if d.startswith("t.old-")]), 1)
print("test_run_macos_layers: %d checks, %d failures (%s)" % (n, fails, M))
sys.exit(1 if fails else 0)
