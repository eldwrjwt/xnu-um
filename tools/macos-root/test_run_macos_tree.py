#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""test_run_macos_tree.py [SCRATCH_DIR]: tests for the tree's folder name and XNU_UM_DUMP_ON_TERM in
tools/run-macos.sh. Nothing is booted.

For each folder name (xnu-um and another one) a throwaway work folder (a new mktemp dir under SCRATCH_DIR [$K/scratch];
nothing is deleted) gets a copy of tools/ under that name and small stand-in files for the root, a layer, kexts, kernel
and host. A program named docker, first in PATH, writes its arguments to a file instead of starting a container.
1. the container works in /k/NAME, takes the tools (and with GUI=1 the kexts) from there, and no argument names
   /k/xnu-um unless NAME is xnu-um;
2. XNU_UM_DUMP_ON_TERM unset or 1 passes -e XNU_UM_DUMP_ON_TERM=1, 0 passes no such variable, anything else is refused;
3. a folder name that is not a plain name is refused before anything starts.
Run: python3 -I -B tools/macos-root/test_run_macos_tree.py. Prints "test_run_macos_tree: N checks, 0 failures".
"""
import os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
args = [a for a in sys.argv[1:] if not a.startswith("--")]
base = args[0] if args else os.path.join(os.path.dirname(R), "scratch")
os.makedirs(base, exist_ok=True)
KCD = "System/Library/KernelCollections/"
n = fails = 0


def check(name, ok, more=""):
    global n, fails
    n += 1
    if not ok:
        fails += 1
        print("FAIL %s: %s" % (name, more))


def work(name):
    """A new work folder K holding a stand-in tree K/name; returns (K, path of its run-macos.sh)."""
    K = os.path.realpath(tempfile.mkdtemp(prefix="run-macos-tree.", dir=base))

    def put(path, data=b"x", mode=0o644):
        path = os.path.join(K, path)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        os.chmod(path, mode)

    shutil.copytree(os.path.join(R, "tools"), os.path.join(K, name, "tools"))
    put("bin/docker", b'#!/bin/sh\nprintf "%s\\0" "$@" > "$FAKE_DOCKER_OUT"\n', 0o755)
    put(name + "/xnu/out/xnu-um.kernel", b"\xcf\xfa")
    put(name + "/host/build/x86_64/xnu-um", b"\x7fELF smc: Apple SMC present", 0o755)
    for k in ("UMPlatform", "UMDisplay", "UMHID", "UMSMC"):
        put("%s/build/kexts/%s.kext/Contents/Info.plist" % (name, k))
        put("%s/build/kexts/%s.kext/Contents/MacOS/%s" % (name, k, k))
    for f in ("Boot", "System"):
        put("macos26/root/%s%sKernelExtensions.kc" % (KCD, f))
    x = "macos26/layer/xnu-um-A/"
    put(x + "Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs")
    os.makedirs(os.path.join(K, x, "private"))
    os.setxattr(os.path.join(K, x, "private"), "user.xnu-um.rw", b"1")
    os.symlink("xnu-um-A", os.path.join(K, "macos26/layer/xnu-um"))
    return K, os.path.join(K, name, "tools/run-macos.sh")


def run(K, script, **env):
    out = os.path.join(K, "docker-args")
    open(out, "w").close()
    e = {"PATH": os.path.join(K, "bin") + ":/usr/sbin:/usr/bin:/sbin:/bin", "HOME": K, "FAKE_DOCKER_OUT": out,
         "RUN": "t", "PLATFORM_UUID": "random", "XNU_UM_JOB_MB": "4096", "LEAN": "0"}
    e.update(env)
    r = subprocess.run(["bash", script], env={k: v for k, v in e.items() if v is not None},
                       stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
    with open(out) as f:
        return r.returncode, r.stdout + r.stderr, f.read().split("\0")[:-1]


def envs(a):
    return [a[i + 1] for i in range(len(a) - 1) if a[i] == "-e"]


for name in ("xnu-um", "um-tree.2"):
    K, script = work(name)
    rc, msg, a = run(K, script)
    check("%s: starts" % name, rc == 0 and a, msg[-600:])
    w = [a[i + 1] for i in range(len(a) - 1) if a[i] == "-w"]
    check("%s: works in /k/%s" % (name, name), w == ["/k/" + name], w)
    if name != "xnu-um":
        check("%s: no /k/xnu-um" % name, not [x for x in a if "/k/xnu-um/" in x or x.endswith("/k/xnu-um")], a)
    check("%s: tree's own tools" % name, a and "'/k/%s/tools/macos-root/mkcmd.py'" % name in a[-1], a[-1:])
    rc, msg, a = run(K, script, GUI="1", XNU_UM_LOW_MAPS="1")
    check("%s: desktop: tree's own kexts" % name, rc == 0 and a and "--kext-bundle /k/%s/build/kexts/" % name in a[-1],
          msg[-600:])
    check("%s: dump by default" % name, envs(a).count("XNU_UM_DUMP_ON_TERM=1") == 1, envs(a))
    rc, msg, a = run(K, script, XNU_UM_DUMP_ON_TERM="1")
    check("%s: dump with 1" % name, rc == 0 and envs(a).count("XNU_UM_DUMP_ON_TERM=1") == 1, envs(a))
    rc, msg, a = run(K, script, XNU_UM_DUMP_ON_TERM="0")
    check("%s: no dump with 0" % name, rc == 0 and a and not [x for x in a if "XNU_UM_DUMP_ON_TERM" in x], a)
    for bad in ("2", "yes", ""):
        rc, msg, a = run(K, script, XNU_UM_DUMP_ON_TERM=bad)
        if bad == "":   # empty is the same as unset: ${X:-1}
            check("%s: dump with an empty value" % name, rc == 0 and envs(a).count("XNU_UM_DUMP_ON_TERM=1") == 1, a)
        else:
            check("%s: refuses XNU_UM_DUMP_ON_TERM=%s" % (name, bad),
                  rc != 0 and not a and "XNU_UM_DUMP_ON_TERM must be 0 or 1" in msg, msg[-300:])

K, script = work("bad name")
rc, msg, a = run(K, script)
check("folder name with a space: refused", rc != 0 and not a and "must be a plain name" in msg, msg[-300:])

print("test_run_macos_tree: %d checks, %d failures" % (n, fails))
sys.exit(1 if fails else 0)
