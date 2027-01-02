#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""test_run_macos_os27.py [SCRATCH_DIR]: tests for OS27=1, PCI_SLOT and FAST=1 in tools/run-macos.sh. Nothing is booted.

A throwaway work folder (a new mktemp dir under SCRATCH_DIR [$K/scratch]; nothing is deleted) gets a copy of tools/ and
small stand-in files for roots, layers, kexts, kernel and host. A program named docker, first in PATH, writes its
arguments to a file instead of starting a container.
With --against=OLD_SCRIPT the test instead runs settings without FAST=1 through OLD_SCRIPT and this tree's script and
compares messages and container arguments.
"""
import os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.dirname(os.path.dirname(HERE))
args = [a for a in sys.argv[1:] if not a.startswith("--")]
against = [a[len("--against="):] for a in sys.argv[1:] if a.startswith("--against=")]
base = args[0] if args else os.path.join(os.path.dirname(R), "scratch")
os.makedirs(base, exist_ok=True)
K = os.path.realpath(tempfile.mkdtemp(prefix="run-macos-os27.", dir=base))
T = os.path.join(K, "xnu-um")
n = fails = 0


def check(name, ok, more=""):
    global n, fails
    n += 1
    if not ok:
        fails += 1
        print("FAIL %s: %s" % (name, more))


def put(path, data=b"x", mode=0o644):
    path = os.path.join(K, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    os.chmod(path, mode)


KCD = "System/Library/KernelCollections/"
shutil.copytree(os.path.join(R, "tools"), os.path.join(T, "tools"))
put("bin/docker", b'#!/bin/sh\nprintf "%s\\0" "$@" > "$FAKE_DOCKER_OUT"\n', 0o755)
# the launcher asks for the machine: x86_64 on every one; the refusal elsewhere has a check with an answer of its own
put("bin/uname", b"#!/bin/sh\necho x86_64\n", 0o755)
put("osk.txt", b"not a key\n", 0o600)
put("xnu-um/xnu/out/xnu-um.kernel", b"\xcf\xfa um_pcislot um_inproc um_pvlock_park")
HOST = b"\x7fELF smc: Apple SMC present, pci-slot op_lock_park syscall rewrite: %s"
put("xnu-um/host/build/x86_64/xnu-um", HOST, 0o755)
put("xnu-um/host/build/x86_64/fast/xnu-um", HOST + b" the host program is not linked at its fixed address", 0o755)
for k in ("UMPlatform", "UMDisplay", "UMHID", "UMSMC", "UMNet", "UMPCIBridge", "UMIOMFB", "ReimsGraphics"):
    put("xnu-um/build/kexts/%s.kext/Contents/Info.plist" % k)
    put("xnu-um/build/kexts/%s.kext/Contents/MacOS/%s" % (k, k))
for f in ("Boot", "System"):
    put("macos26/root/%s%sKernelExtensions.kc" % (KCD, f))
os.makedirs(os.path.join(K, "macos27/root"))
for m, layer in (("macos26", "xnu-um-A"), ("macos27", "own-A")):
    x = "%s/layer/%s/" % (m, layer)
    put(x + "Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs")
    os.makedirs(os.path.join(K, x, "private"))
    os.setxattr(os.path.join(K, x, "private"), "user.xnu-um.rw", b"1")
    os.symlink(layer, os.path.join(K, m, "layer/xnu-um"))
OWN = "macos27/layer/own-A/"
put(OWN + "usr/libexec/xnu-um/a64run")
put(OWN + "usr/appleinternal/sbin/launchd.um")
LAYERS = ("data27", "sec27", "lang27", "desk27", "cx27e", "cx27d", "cx27", "full27")
for d in LAYERS + ("other",):
    os.makedirs(os.path.join(K, "macos27/layer", d))
SCRIPT = os.path.join(T, "tools/run-macos.sh")
put("mmc", b"1048576\n")   # the launcher's vm.max_map_count, the same on every machine


def run(*extra, **env):
    out = os.path.join(K, "docker-args")
    open(out, "w").close()
    e = {"PATH": os.path.join(K, "bin") + ":/usr/sbin:/usr/bin:/sbin:/bin", "HOME": K, "FAKE_DOCKER_OUT": out,
         "RUN": "t", "PLATFORM_UUID": "random", "XNU_UM_JOB_MB": "8192", "XNU_UM_MMC_FILE": os.path.join(K, "mmc")}
    e.update(env)
    r = subprocess.run(["bash", SCRIPT] + list(extra), env={k: v for k, v in e.items() if v is not None},
                       stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
    with open(out) as f:
        return r.returncode, r.stdout + r.stderr, f.read().split("\0")[:-1]


if against:
    new = open(SCRIPT, "rb").read()
    old = open(against[0], "rb").read()
    sets = [{}, {"GUI": "1"}, {"GUI": "1", "OSK": "1"}, {"NET": "1"}, {"KC": "0"}, {"K_RO": "1"}, {"LEAN": "0"},
            {"CMD": "sw_vers"}, {"SHELL": "1"}, {"KC_SYS": "0"}, {"MEM": "3G", "CPUS": "4", "GUI": "1"},
            {"KEXT_BUNDLES": T + "/build/kexts/UMHID.kext", "KC": "0"}, {"OS27": "0"}, {"XNU_UM_JOB_MB": None},
            {"M": K + "/macos26", "TMO": "5", "XNU_UM_SYSRW": "0"}, {"M": K + "/macos27"}, {"M": K + "/none"},
            {"FAST": "0"}, {"FAST": "0", "OS27": "1"}, {"OS27": "1"},
            {"OS27": "1", "GUI": "1"}, {"GUI": "1", "OSK": "1", "AUTOLOGIN": "0", "K_RO": "1", "CPUS": "3"},
            {"XNU_UM_INPROC": "1", "XNU_UM_INPROC_STATS": "20", "XNU_UM_SHAPE_B": "1"}, {"XNU_UM_SYSRW": "1"},
            {"PCI_SLOT": K + "/bin/docker"}, {"HOSTBIN": T + "/host/build/x86_64/fast/xnu-um"}]
    for s in sets:
        got = []
        for text in (old, new):
            with open(SCRIPT, "wb") as f:
                f.write(text)
            rc, msg, a = run("um_x=1", **s)
            if "CMD" in s:
                msg = re.sub(r"cmd\.\w+\.log", "cmd.log", msg)
            msg = re.sub(r"line \d+:", "line:", re.sub(r"prep [\d.]+ s", "prep", msg))
            got.append((rc, msg, [re.sub(r"^xnu-um-run-t-\d+$", "NAME", x) for x in a]))
        check("with %s" % s, got[0] == got[1], "\n old %r\n new %r" % tuple(got))
        print("with %s: rc %d, %d container arguments" % (s, got[1][0], len(got[1][2])))
else:
    BA = ("launchdsuffix=um um_os27=1 um_cs16k=1 um_a64sr=1 um_a64exec=1 um_a64ent=1 um_a64lv=1 um_a64_memadd=64 "
          "disable_exc_resource=1").split()
    FAM = ["com.apple.iokit." + x for x in ("IOSurface", "IOHIDFamily", "IOGraphicsFamily", "IOPCIFamily")]
    stack = ":".join("/k/macos27/layer/" + x for x in ("own-A",) + LAYERS) + ":/k/macos27/root"

    rc, msg, a = run(OS27="1")
    cmd = a[-1] if a else ""
    check("text: starts", rc == 0 and a, msg[-600:])
    with open(os.path.join(HERE, "mklayer27.py")) as f:
        check("mklayer27.py names the same layers", 'LAYERS = "%s"\n' % " ".join(LAYERS) in f.read())
    check("text: layers", stack in a, a)
    check("text: no network", "--network=none" in a and "--network=bridge" not in a, a)
    check("text: work folder read-only", K + ":/k:ro" in a and K + ":/k" not in a, a)
    check("text: key file hidden", "type=bind,src=/dev/null,dst=/k/osk.txt,readonly" in a, a)
    check("text: own upper writable", "type=bind,src=%s/macos27/ovl/t,dst=/k/macos27/ovl/t" % K in a, a)
    ba = re.search(r'--boot-args "([^"]*)"', cmd).group(1).split() if cmd else []
    check("text: boot-args", all(ba.count(x) == 1 for x in BA) and "um_dtdisp=1" not in ba, ba)
    check("text: kexts", re.findall(r"--kext (\S+)", cmd) == FAM, cmd)
    check("text: kext source", "--kc-boot /k/macos26/root/" + KCD in cmd and "--kext-bundle" not in cmd, cmd)
    check("text: disabled list", "/k/xnu-um/tools/macos-root/os27-disabled.plist" in cmd and
          "lean-headless" not in cmd and "lean-nodsmos" not in cmd, cmd)
    check("text: size and time", "--memory=8192m" in a and "--mem 2G --cpus 2 " in cmd and "timeout 600 " in cmd, a)

    rc, msg, a = run(OS27="1", GUI="1")
    cmd = a[-1] if a else ""
    check("desktop: starts", rc == 0 and a, msg[-600:])
    check("desktop: our kexts", re.findall(r"--kext-bundle \S*/(\w+)\.kext", cmd) ==
          ["UMPCIBridge", "UMDisplay", "UMIOMFB", "ReimsGraphics"], cmd)
    check("desktop: kexts", re.findall(r"--kext (\S+)", cmd) == FAM, cmd)
    check("desktop: rest", "um_dtdisp=1" in cmd and "um_iomfb=1" in cmd and " dk=" not in cmd and
          "--mem 3G" in cmd, cmd)

    kd = T + "/build/kexts/"
    for k in ("UMPCIBridge", "UMDisplay", "UMIOMFB"):
        put("no-reims/%s.kext/Contents/Info.plist" % k)
        put("no-reims/%s.kext/Contents/MacOS/%s" % (k, k))
    rc, msg, a = run(OS27="1", GUI="1", GUI_KEXT_DIR=K + "/no-reims")
    cmd = a[-1] if a else ""
    check("desktop without ReimsGraphics: goes on, one line", rc == 0 and
          msg.count("going on without a graphics driver") == 1 and
          re.findall(r"--kext-bundle \S*/(\w+)\.kext", cmd) == ["UMPCIBridge", "UMDisplay", "UMIOMFB"], msg[-600:])
    rc, msg, a = run(OS27="1", GUI="1", KEXT_BUNDLES=kd + "UMDisplay.kext")
    check("no um_iomfb without UMIOMFB", rc == 0 and "um_iomfb" not in a[-1] and "um_dtdisp=1" in a[-1], msg[-600:])
    rc, msg, a = run(OS27="1", GUI="1", KEXT_BUNDLES=kd + "UMDisplay.kext " + kd + "UMIOMFB.kext/")
    check("um_iomfb with a UMIOMFB of one's own choice", rc == 0 and a[-1].count("um_iomfb=1") == 1, msg[-600:])
    rc, msg, a = run("um_iomfb=0", OS27="1", GUI="1")
    check("explicit um_iomfb wins", rc == 0 and "um_iomfb=0" in a[-1] and "um_iomfb=1" not in a[-1], msg[-600:])
    check("no um_iomfb without GUI", "um_iomfb" not in run(OS27="1", KEXT_BUNDLES=kd + "UMIOMFB.kext")[2][-1])

    # PCI_SLOT, with macOS 26 and 27
    dev = os.path.join(K, "dev/my-device")
    put("dev/my-device", b"\x7fELF", 0o755)
    put("dev/neighbour")
    put("dev/plain")
    for p in ("dev/a b", "dev/x\ny/z", "dev/x,y/z", 'dev/x"y/z'):
        put(p, b"\x7fELF", 0o755)
    put("bin/wrapper", b"#!/bin/sh\nexec /k/xnu-um/host/build/x86_64/xnu-um \"$@\"\n", 0o755)
    put("bin/slot-wrapper", b"#!/bin/sh\nexec /k/xnu-um/host/build/x86_64/xnu-um --pci-slot dev=/x \"$@\"\n", 0o755)
    put("arm/uname", b"#!/bin/sh\necho aarch64\n", 0o755)
    put("key/osk.txt", b"not a key\n", 0o700)
    mount = "type=bind,src=%s,dst=/pci-slot/my-device,readonly" % dev
    for os27 in ("0", "1"):
        t = "slot, OS27=%s: " % os27
        cache = "macos2%s/ovl/t/slot-cache" % ("7" if os27 == "1" else "6")
        rc, msg, a = run(OS27=os27)
        check(t + "off by default", rc == 0 and not re.search("pci-slot|um_pcislot|PCIMEM", " ".join(a)), a)
        rc, msg, a = run(OS27=os27, PCI_SLOT=dev)
        cmd = a[-1] if a else ""
        check(t + "starts", rc == 0 and " --pci-slot dev=/pci-slot/my-device,cache=/k/%s " % cache in cmd and
              cmd.count("um_pcislot=1") == 1, msg[-600:])
        check(t + "only the file, read-only", [x for x in a if K + "/dev" in x] == [mount] and "wsl" not in " ".join(a), a)
        check(t + "no fast mode, no variable", "XNU_UM_INPROC_PCIMEM=1" not in a, a)
        check(t + "still no network, no port", "--network=none" in a and
              not [x for x in a if x in ("-p", "-P") or x.startswith("--publish")], a)
        check(t + "bridge missing is told", "UMPCIBridge.kext is not loaded" in msg, msg[-600:])
        rc, msg, a = run("um_inproc=1", OS27=os27, PCI_SLOT=dev + ",arg=1280x720,proto=vfio-user,start_ms=30000",
                         HOSTBIN=K + "/bin/wrapper", KEXT_BUNDLES=kd + "UMPCIBridge.kext")
        check(t + "fast mode and options", rc == 0 and "-e XNU_UM_INPROC_PCIMEM=1 " in " ".join(a) and
              " --pci-slot dev=/pci-slot/my-device,arg=1280x720,proto=vfio-user,start_ms=30000,cache=/k/%s " % cache
              in a[-1],
              (rc, msg[-600:]))
        check(t + "bridge there, nothing told", "is not loaded: no driver" not in msg and "id pci-slot " in msg,
              msg[-600:])
        check(t + "the run root's cache folder", os.stat(os.path.join(K, cache)).st_mode & 0o7777 == 0o700)
        a = run(OS27=os27, PCI_SLOT=dev, PCI_CACHE="0")[2]
        check(t + "PCI_CACHE=0: no cache", a and " --pci-slot dev=/pci-slot/my-device " in a[-1], a)
        a = run(OS27=os27, PCI_SLOT=dev + ",cache=/k/own")[2]
        check(t + "a cache= of one's own wins", a and " --pci-slot dev=/pci-slot/my-device,cache=/k/own " in a[-1], a)
        os.chmod(os.path.join(K, cache), 0o755)
        rc, msg, a = run(OS27=os27, PCI_SLOT=dev)
        check(t + "a cache folder open to others is not used", rc == 0 and "no cache folder for the device" in msg and
              " --pci-slot dev=/pci-slot/my-device " in a[-1], (rc, msg[-600:]))
        os.chmod(os.path.join(K, cache), 0o700)
        a = run("um_inproc=0", OS27=os27, PCI_SLOT=dev)[2]
        check(t + "um_inproc=0 is not the fast mode", a and "XNU_UM_INPROC_PCIMEM=1" not in a, a)
        for word, extra, env in (
                ("no file", (), {"PCI_SLOT": K + "/dev/none"}), ("no file", (), {"PCI_SLOT": K + "/dev"}),
                ("not executable", (), {"PCI_SLOT": K + "/dev/plain"}),
                ("only letters", (), {"PCI_SLOT": K + "/dev/a b"}), ("no file", (), {"PCI_SLOT": K + "/dev/x,y/z"}),
                ("line break", (), {"PCI_SLOT": K + "/dev/x\ny/z"}), ("quote", (), {"PCI_SLOT": K + '/dev/x"y/z'}),
                ("not key=value", (), {"PCI_SLOT": dev + ",gpu"}), ("not key=value", (), {"PCI_SLOT": dev + ","}),
                ("not key=value", (), {"PCI_SLOT": dev + ",arg=$(id)"}),
                ("not key=value", (), {"PCI_SLOT": dev + ",arg=a;b"}),
                ("not key=value", (), {"PCI_SLOT": dev + ",arg=a b"}),
                ("without dev=", (), {"PCI_SLOT": dev + ",gpu=1,dev=/x"}),
                *([] if os.path.exists("/dev/dxg") else
                  [("no character device /dev/dxg", (), {"PCI_SLOT": dev + ",gpu=1,wsl=1"})]),
                ("um_pcislot=0", ("um_pcislot=0",), {"PCI_SLOT": dev}),
                ("holds a secret", (), {"PCI_SLOT": K + "/key/osk.txt", "XNU_UM_OSK_FILE": K + "/key/osk.txt"}),
                ("gives --pci-slot itself", (), {"PCI_SLOT": dev, "HOSTBIN": K + "/bin/slot-wrapper"}),
                ("has no PCI slot", (), {"PCI_SLOT": dev, "KERNEL": K + "/dev/neighbour"}),
                ("has no PCI slot", (), {"PCI_SLOT": dev, "HOSTBIN": dev}),
                ("x86_64 only", (), {"PCI_SLOT": dev, "PATH": K + "/arm:" + K + "/bin:/usr/sbin:/usr/bin:/sbin:/bin"})):
            rc, msg, a = run(*extra, **dict({"OS27": os27}, **env))
            check(t + "refused: %s %s" % (extra, env), rc != 0 and not a and word in msg, (rc, msg[-400:], len(a)))

    # FAST=1, with macOS 26 and 27
    fast_ba = ("um_shape_b=2 um_inproc=1 um_kb_user=* um_heapf=3 um_sysrw=1 um_pvlock=0 um_ip_prewait=1 um_kb_keep=1 "
               "um_kb_light=1 um_spin_yield=1 um_hosted=1 um_lock_one=1 um_lock_sleep=50 um_enter_share=1").split()
    fast_env = ["XNU_UM_%s=1" % x for x in ("SHAPE_B", "GSBASE_INSN", "SLOT_WAKE1", "INPROC", "INPROC_SYSRW")]
    fast_host = " host/build/x86_64/fast/xnu-um "
    put("bin/fast-wrapper", b"#!/bin/sh\nexec /k/xnu-um/host/build/x86_64/fast/xnu-um \"$@\"\n", 0o755)
    put("dev/old-kernel", b"\xcf\xfa")
    put("dev/fast-no-exec", b"is not linked at its fixed address")

    def bootargs(a):
        return re.search(r'--boot-args "([^"]*)"', a[-1]).group(1).split() if a else []

    def fastenv(a):
        return [y for x, y in zip(a, a[1:]) if x == "-e" and
                re.match("XNU_UM_(INPROC|SHAPE_B|SYSRW|GSBASE_INSN|SLOT_WAKE1)", y)]

    for os27 in ("0", "1"):
        t = "fast, OS27=%s: " % os27
        for off in ({}, {"FAST": "0"}):
            rc, msg, a = run(OS27=os27, **off)
            check(t + "off with %s" % off, rc == 0 and fast_host not in a[-1] and "WEAK" not in msg and
                  not [x for x in bootargs(a) if x in fast_ba and x != "um_sysrw=1"] and
                  not [x for x in fastenv(a) if "SYSRW" not in x], (msg[-300:], a))
        rc, msg, a = run(OS27=os27, FAST="1")
        ba = bootargs(a)
        check(t + "starts, one warning", rc == 0 and a and msg.count("isolation is WEAK") == 1, msg[-600:])
        check(t + "host program", a and fast_host in a[-1], a)
        check(t + "boot-args, each once", all(ba.count(x) == 1 for x in fast_ba) and
              len({x.split("=")[0] for x in ba}) == len(ba), ba)
        more = "um_(fs|fs_ro|fs_priv|native_anon|hand|shm|ip_reuse)="
        check(t + "nothing that is not proven", not re.search(more, " ".join(ba)), ba)
        check(t + "host variables, no other", sorted(fastenv(a)) == sorted(fast_env), fastenv(a))
        check(t + "still no network", "--network=none" in a, a)
        rc, msg, a = run("um_heapf=0", "um_sysrw=0", "um_kb_user=perl", OS27=os27, FAST="1", XNU_UM_GSBASE_INSN="0",
                         XNU_UM_INPROC_STATS="20", FAST_HOSTBIN=K + "/bin/fast-wrapper")
        ba = bootargs(a)
        check(t + "other values", rc == 0 and [x for x in ba if re.match("um_(heapf|sysrw|kb_user)=", x)] ==
              ["um_heapf=0", "um_sysrw=0", "um_kb_user=perl"] and "um_kb_keep=1" in ba, (msg[-300:], ba))
        want = [x for x in fast_env if "GSBASE" not in x] + ["XNU_UM_GSBASE_INSN=0", "XNU_UM_INPROC_STATS=20"]
        check(t + "other variables", sorted(fastenv(a)) == sorted(want), fastenv(a))
        check(t + "other host program", a and " /k/bin/fast-wrapper " in a[-1], a)
        rc, msg, a = run("um_sysrw=1", OS27=os27, FAST="1", XNU_UM_SYSRW="1")
        check(t + "both rewrites on request", rc == 0 and bootargs(a).count("um_sysrw=1") == 1 and
              "XNU_UM_SYSRW=1" in fastenv(a), (msg[-300:], a))
        rc, msg, a = run(OS27=os27, FAST="1", PCI_SLOT=dev)
        check(t + "with the PCI slot", rc == 0 and "XNU_UM_INPROC_PCIMEM=1" in fastenv(a) and
              "um_pcislot=1" in bootargs(a), (msg[-300:], a))
        rc, msg, a = run(OS27=os27, FAST="1", GUI="1")
        check(t + "desktop", rc == 0 and fast_host in a[-1] and all(x in bootargs(a) for x in fast_ba), msg[-600:])
        for word, extra, env in (
                ("0 or 1", (), {"FAST": "2"}),
                ("x86_64 only", (), {"PATH": K + "/arm:" + K + "/bin:/usr/sbin:/usr/bin:/sbin:/bin"}),
                ("FAST_HOSTBIN", (), {"HOSTBIN": T + "/host/build/x86_64/fast/xnu-um"}),
                ("no fast host program", (), {"FAST_HOSTBIN": K + "/bin/none"}),
                ("no fast host program", (), {"FAST_HOSTBIN": K + "/dev/fast-no-exec"}),
                ("is not a fast host program", (), {"FAST_HOSTBIN": T + "/host/build/x86_64/xnu-um"}),
                ("no fast mode in the kernel", (), {"KERNEL": K + "/dev/old-kernel"}),
                ("ring engine", (), {"SKAS_RUN": "ptrace"}), ("ring engine", (), {"XNU_UM_MODE": "coloc"}),
                ("XNU_UM_INPROC=0", (), {"XNU_UM_INPROC": "0"}), ("XNU_UM_SHAPE_B=0", (), {"XNU_UM_SHAPE_B": "0"}),
                ("um_inproc=0", ("um_inproc=0",), {}), ("um_shape_b=1", ("um_shape_b=1",), {}),
                ("um_pvlock=1", ("um_pvlock=1",), {}), ("um_kb_user=", ("um_kb_user=",), {})):
            rc, msg, a = run(*extra, **dict({"OS27": os27, "FAST": "1"}, **env))
            check(t + "refused: %s %s" % (extra, env), rc != 0 and not a and word in msg and msg.count("\n") == 1,
                  (rc, msg[-400:], len(a)))
    rc, msg, a = run(FAST="1", NET="1")
    check("fast: with NET=1", rc == 0 and "--net slirp" in a[-1] and "--network=bridge" in a and fast_host in a[-1],
          (rc, msg[-600:]))
    rc, msg, a = run(FAST="1", NET="1", NET_NETWORK="inner")
    check("fast: NET_NETWORK", rc == 0 and "--network=inner" in a and "--network=bridge" not in a, (rc, msg[-400:]))
    for name in ("host", "container:x", "a b"):
        rc, msg, a = run(NET="1", NET_NETWORK=name)
        check("NET_NETWORK=%s refused" % name, rc != 0 and not a and "a docker network name" in msg, (rc, msg[-400:]))
    rc, msg, a = run(FAST="1", GUI="1", OSK="1")
    check("fast: with OSK=1", rc == 0 and "--smc osk=/k/osk.txt" in a[-1] and fast_host in a[-1], msg[-600:])

    check("explicit boot-arg wins", "um_a64_memadd=0" in run("um_a64_memadd=0", OS27="1")[2][-1] and
          "um_a64_memadd=64" not in run("um_a64_memadd=0", OS27="1")[2][-1])
    check("no kexts with KC=0", "--k" "c" not in run(OS27="1", KC="0")[2][-1])
    check("other layers", "/k/macos27/layer/own-A:/k/macos27/layer/other:/k/macos27/root" in
          run(OS27="1", OS27_LAYERS="other")[2])
    check("no layers", "/k/macos27/layer/own-A:/k/macos27/root" in run(OS27="1", OS27_LAYERS="")[2])

    for env, word in (({"NET": "1"}, "NET=1"), ({"OSK": "1"}, "OSK=1"), ({"AUTOLOGIN": "1"}, "AUTOLOGIN=1"),
                      ({"SLIDE_SHARE": "1"}, "SLIDE_SHARE=1"), ({"K_RO": "0"}, "K_RO=1"),
                      ({"RUN": None, "RUNROOT": K + "/macos27/root"}, "RUNROOT"), ({"OS27": "2"}, "0 or 1"),
                      ({"XNU_UM_JOB_MB": "2048"}, "XNU_UM_JOB_MB=3072"), ({"XNU_UM_JOB_MB": None}, "XNU_UM_JOB_MB=3072"),
                      ({"GUI": "1", "XNU_UM_JOB_MB": "6655"}, "XNU_UM_JOB_MB=6656"),
                      ({"OS27_LAYERS": "none"}, "no folder"), ({"OS27_LAYERS": "/usr/lib"}, "must be under"),
                      ({"KC_ROOT": "/usr"}, "must be under"), ({"KC_ROOT": K + "/macos27/root"}, "BootKernelExtensions"),
                      ({"GUI": "1", "GUI_KEXT_DIR": K + "/bin"}, "UMPCIBridge.kext"),
                      ({"OVL_LAYER": K + "/macos26/layer/xnu-um"}, "a64run"), ({"M": K + "/macos26/layer"}, "no macOS 27 root")):
        rc, msg, a = run(**dict({"OS27": "1"}, **env))
        check("refused: %s" % env, rc != 0 and not a and word in msg, (rc, msg[-400:], len(a)))

    up = os.path.join(K, "macos27/ovl/p/upper/private/x")
    run(OS27="1", RUN="p")
    put("macos27/ovl/p/upper/private/x")
    os.setxattr(os.path.dirname(up), "user.xnu-um.rw", b"1")
    rc, msg, a = run(OS27="1", RUN="p", OS27_LAYERS="other")
    check("an upper keeps its layers", rc == 0 and stack in a and "keeps the layers" in msg, msg[-600:])
    os.rename(os.path.join(K, "macos27/ovl/p/lowers"), os.path.join(K, "macos27/ovl/p/lowers.away"))
    rc, msg, a = run(OS27="1", RUN="p")
    check("an upper without a layer list is refused", rc != 0 and not a and "OVL_FRESH=1" in msg, msg[-400:])
    rc, msg, a = run(OS27="1", RUN="p", OVL_FRESH="1")
    check("OVL_FRESH=1 starts over", rc == 0 and stack in a, msg[-400:])
print("test_run_macos_os27: %d checks, %d failures (%s)" % (n, fails, K))
sys.exit(1 if fails else 0)
