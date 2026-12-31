#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""mkwarm.py: freeze the upper directory of one booted overlay run as the shared "warm" lower layer (P-MR5).

usage: mkwarm.py UPPER WARM [LINK]

A fresh overlay root (tools/run-macos.sh OVL=<name> OVL_FRESH=1) is a never-booted macOS: every run pays the first-boot
work again (LaunchServices database, logd's dyld-cache uuidtext, XProtect / syspolicy staging, analytics and trust
databases, ...), about 140 CPU-seconds on 2 vCPUs and a load average near 100 for the first 2-3 minutes. A boot of one
fresh run, frozen, gives every later run that state as a read-only layer, shared by all VMs like the pristine export:
  lowerdir=WARM:LAYER:EXPORT   (tools/run-macos.sh; WARM = $M/layer/warm -> warm-<stamp>)

What happens (renames only; nothing is copied or deleted):
- UPPER (the booted run's upper/, on the same filesystem) is renamed to WARM. overlayfs whiteouts (0/0 char devices) and
  user.overlay.opaque directories stay valid in a lower layer (same userxattr mount).
- Run-specific state is moved out of WARM into WARM.excluded/ (same relative paths), so the lower layers show the
  pristine version again: the xnu-um CMD/SHELL jobs (they must not run in every later boot), logs and diagnostics
  (logd's Persist/Special stores, /var/log, crash reports) and temporary directories. logd's uuidtext (the expensive
  part) stays.
- LINK, if given, is pointed at WARM with an atomic symlink replace (mkroot.sh warm omits it and switches
  $M/layer/warm itself, after recording the xnu-um layer version WARM was made on).
Uppers created on top of an older warm layer are invalid afterwards (overlayfs records lower origins): run-macos.sh
notices the changed layer stack and moves such an upper aside.
"""
import glob, os, sys

EXCLUDE = (
    "Library/xnu-um",                                               # mkcmd.py job scripts
    "private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchDaemons/org.xnu-um.cmd.plist",
    "private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchDaemons/org.xnu-um.shell.plist",
    "Library/LaunchDaemons/org.xnu-um.cmd.plist",
    "Library/LaunchDaemons/org.xnu-um.shell.plist",
    "Library/Preferences/SystemConfiguration/preferences.plist",    # NET=1 seed (P-N4) or configd's set: per run
    "private/var/db/com.apple.xpc.launchd/disabled.plist",          # LEAN seed: per run (LEAN=0 must mean defaults)
    # uid 501's LEAN user list (run-macos merges lean-disabled-user.plist into it every LEAN=1 boot): per run too, so the
    # layer bakes in no LEAN state (coordinator, 28 Dec: warm-20261224-041338 had the 24 Dec list, -20261228-* the 27 Dec one)
    "private/var/db/com.apple.xpc.launchd/disabled.501.plist",
    "private/var/db/diagnostics/Persist",
    "private/var/db/diagnostics/Special",
    "private/var/db/diagnostics/HighVolume",
    "private/var/db/diagnostics/Signpost",
    "private/var/log",
    "Library/Logs",
    "private/var/root/Library/Logs",
    "Users/user/Library/Logs",                                      # guiuser.py's user (warm seeds its LaunchServices)
    "private/var/db/sudo",                                          # sudo's per-run timestamps (launchctl asuser + sudo)
    "private/tmp",
    "private/var/tmp",
    "private/var/run",              # this boot's state: *.didRunThisBoot markers (logind's stops loginwindow), pids, sockets
    "private/var/db/.AppleSetupDone",                               # SETUP_DONE seed: per run (run-macos.sh)
    "private/var/db/.AppleDiagnosticsSetupDone",
    # the seed boot's AuxKC (warm-20261224-041338 shipped one, 917504 bytes): kernelmanagerd rejects it on every fresh
    # root's first boot ("Kexts in auxKC not all approved") and removes it (rootfs AppleMobileDevice A/B, 26 Dec)
    "Library/KernelCollections/AuxiliaryKernelExtensions.kc",
    # coresymbolicationd's symbol cache, written when ReportCrash symbolicates a crash in the warm boot
    # (warm-20261227-110622: 122 MB after logind's SOStartSessionWithOptions crash); per run, never shared
    "System/Library/Caches/com.apple.coresymbolicationd",
    "Library/Caches/com.apple.coresymbolicationd",
    # standing rule: layers never contain keychains. The whole directory, as autologin.py USER_EXCLUDE does, so stock
    # macOS creates the login keychain at the user's first login (warm-20261224-041338 and -20261227-110622 had 5 files)
    "Users/*/Library/Keychains",
    # coordinator, 27 Dec: the other security / per-machine classes stay out of the shared layer too, whole paths,
    # moved unopened. Stock macOS creates each at first boot; we never create, seed or edit them
    "Library/Keychains",                                            # system keychains
    "Library/Application Support/com.apple.TCC",                    # tccd's database
    "private/var/db/auth.db*",                                      # authd's database (+ -wal, -shm)
    "private/var/root/Library/Preferences/ByHost",                  # keyed by the warm boot's platform UUID
    "private/var/networkd/Library/Preferences/ByHost",
)


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__.split("\n\n")[1])
    upper, warm = (os.path.abspath(p) for p in sys.argv[1:3])
    link = os.path.abspath(sys.argv[3]) if len(sys.argv) == 4 else None
    if not os.path.isdir(upper) or os.path.islink(upper):
        sys.exit("mkwarm: %s is not a directory" % upper)
    if not os.path.isdir(os.path.join(upper, "private/var/db")):
        sys.exit("mkwarm: %s has no private/var/db: not the upper of a booted run" % upper)
    if os.path.lexists(warm) or os.path.lexists(warm + ".excluded"):
        sys.exit("mkwarm: %s exists" % warm)
    os.rename(upper, warm)
    moved = []
    for pat in EXCLUDE:     # an entry with * matches one path component (glob; hidden names not matched)
        rels = ([os.path.relpath(p, warm) for p in sorted(glob.glob(os.path.join(glob.escape(warm), pat)))]
                if "*" in pat else [pat])
        for rel in rels:
            src = os.path.join(warm, rel)
            if not os.path.lexists(src):
                continue
            dst = os.path.join(warm + ".excluded", rel)
            os.makedirs(os.path.dirname(dst), 0o755, exist_ok=True)
            os.rename(src, dst)
            moved.append(rel)
    n = sum(len(fs) + len(ds) for _, ds, fs in os.walk(warm))
    print("mkwarm: %s: %d objects; moved out to %s.excluded: %s" % (warm, n, warm, " ".join(moved) or "nothing"))
    if link:
        tmp = link + ".xnu-um-new"
        os.symlink(os.path.relpath(warm, os.path.dirname(link)), tmp)     # relative: valid on the host and in /m
        os.replace(tmp, link)
        print("mkwarm: %s -> %s" % (link, os.readlink(link)))


if __name__ == "__main__":
    main()
