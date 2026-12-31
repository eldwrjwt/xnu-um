#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""guiuser.py: one standard (non-admin) local user, as macOS makes its first account (used by mklayer.py, mklayout.py).

add(exp, out, mkdir_in_out): writes into OUT (a layer or a run root clone, never into EXPORT):
- private/var/db/dslocal/nodes/Default/users/<NAME>.plist, the record sysadminctl / Setup Assistant writes for a
  standard account: name, realname, uid 501, gid 20 (staff, the primary group; staff.plist is not changed, as on a
  Mac), home /Users/<NAME>, shell /bin/zsh, a fixed GeneratedUID (uuid5, so every rebuild gives the same one) and
  the _writers_* attributes that let the user edit its own record. Binary plist, 0600 root:wheel like the export's
  records. No admin group, no password: passwd "*" and no ShadowHashData / authentication_authority, so nothing can
  authenticate as it (an automated test account). No auto-login is configured.
- Users/<NAME>: the home directory (0750, 501:20) with the System/Library/User Template skeleton (Non_localized, then
  English.lproj over it), all 501:20, as createhomedir makes it: the top-level private folders 0700, the rest of the
  template's own modes, then the template's __permissions.plist (Public 0755, Public/Drop Box 0733).
- Users/<NAME>/Library/Preferences/com.apple.SetupAssistant.plist (0600, 501:20): the per-user Setup Assistant
  ("MiniBuddy") steps marked as seen for this OS version, as MDM "skip setup" profiles do, so a first GUI login of
  NAME goes to the desktop instead of the per-user setup panes (the system-wide .AppleSetupDone is run-macos.sh's
  SETUP_DONE). Key names are the DidSee*/LastSeen* strings of Setup Assistant itself; versions come from EXPORT's
  SystemVersion.plist. Nothing is configured for auto-login.
- Users/<NAME>/Library/Preferences/.GlobalPreferences.plist: the template's copy plus GLOBAL_PREFS:
  com.apple.swipescrolldirection false (System Settings > Mouse > Natural scrolling off, the key that switch writes in
  NSGlobalDomain). A VNC viewer already sends the host's scroll direction, and natural scrolling in the guest reversed
  it a second time.
Darwin metadata goes into user.xnu-um.meta (host/dev/hostfs/hostfs.md); EXPORT's other user.* xattrs are kept.
Idempotent: files are replaced (os.replace), nothing is deleted.
"""
import os, plistlib, shutil, stat, uuid

META = "user.xnu-um.meta"
NAME, UID, GID = "user", 501, 20
REALNAME = "User"
HOME_REL = "Users/" + NAME
DS = "private/var/db/dslocal/nodes/Default"
GUID = str(uuid.uuid5(uuid.NAMESPACE_DNS, "user.local-users.xnu-um")).upper()
TPL = "System/Library/User Template"
TEMPLATE = (TPL + "/Non_localized", TPL + "/English.lproj")
PRIVATE_DIRS = ("Desktop", "Documents", "Downloads", "Library", "Movies", "Music", "Pictures")
WRITERS = ("hint", "jpegphoto", "picture", "passwd", "unlockOptions", "UserCertificate")
# per-user Setup Assistant panes (strings of /System/Library/CoreServices/Setup Assistant.app, macOS 26.6.2)
SA_SEEN = ("DidSeeAccessibility", "DidSeeActivationLock", "DidSeeAppStore", "DidSeeAppearanceSetup",
           "DidSeeApplePaySetup", "DidSeeCloudSetup", "DidSeeLockdownMode", "DidSeePrivacy", "DidSeeScreenTime",
           "DidSeeSiriSetup", "DidSeeSyncSetup", "DidSeeSyncSetup2", "DidSeeTermsOfAddress", "DidSeeTouchIDSetup",
           "DidSeeiCloudLoginForStorageServices")
# NSGlobalDomain keys for the user (System Settings' own keys)
GLOBAL_PREFS = {"com.apple.swipescrolldirection": False}
SA_VERSION = ("DidSeeNewFeaturesProductVersion", "LastSeenAgeRangeSelectionProductVersion",
              "LastSeenCloudProductVersion", "LastSeenDiagnosticsProductVersion", "LastSeenIntelligenceProductVersion",
              "LastSeenSiriProductVersion", "LastSeenSyncProductVersion", "LastSeeniCloudStorageServicesProductVersion")


def meta(path, mode, uid=0, gid=0, flags=0):
    os.setxattr(path, META, b"v1 mode=0%o uid=%d gid=%d flags=0x%x" % (mode, uid, gid, flags),
                follow_symlinks=False)


def meta_mode(path, default):
    """the Darwin permission bits recorded in EXPORT's user.xnu-um.meta (default if none)"""
    try:
        for w in os.getxattr(path, META, follow_symlinks=False).decode().split():
            if w.startswith("mode="):
                return int(w[5:], 8) & 0o7777
    except OSError:
        pass
    return default


def copy_xattrs(src, dst):
    for k in os.listxattr(src, follow_symlinks=False):
        if k.startswith("user.") and k != META and not k.startswith("user.overlay."):
            os.setxattr(dst, k, os.getxattr(src, k, follow_symlinks=False), follow_symlinks=False)


def put_plist(out, rel, data):
    """binary plist at OUT/rel, mode 0600 root:wheel (as dslocal's records)"""
    p = os.path.join(out, rel)
    tmp = p + ".xnu-um-new"
    with open(tmp, "wb") as f:
        plistlib.dump(data, f, fmt=plistlib.FMT_BINARY)
    os.chmod(tmp, 0o600)
    meta(tmp, 0o100600)
    os.replace(tmp, p)


def copy_template(exp, home):
    """User Template -> home (Non_localized, then English.lproj over it), all owned by UID:GID"""
    n = 0
    for t in TEMPLATE:
        base = os.path.join(exp, t)
        if not os.path.isdir(base):
            continue
        for dp, ds, fs in os.walk(base):
            rel = os.path.relpath(dp, base)
            dd = home if rel == "." else os.path.join(home, rel)
            if not os.path.isdir(dd):
                os.mkdir(dd, 0o755)
            if rel != ".":
                mode = 0o700 if rel in PRIVATE_DIRS else meta_mode(dp, 0o755)
                meta(dd, stat.S_IFDIR | mode, UID, GID)
                n += 1
            for fn in fs:
                s, d = os.path.join(dp, fn), os.path.join(dd, fn)
                if os.path.islink(s):
                    if not os.path.lexists(d):
                        os.symlink(os.readlink(s), d)
                    meta(d, 0o120755, UID, GID)
                elif os.path.isfile(s):
                    tmp = d + ".xnu-um-new"
                    shutil.copyfile(s, tmp)
                    os.chmod(tmp, 0o644)
                    copy_xattrs(s, tmp)
                    meta(tmp, stat.S_IFREG | meta_mode(s, 0o644), UID, GID)
                    os.replace(tmp, d)
                n += 1
    # createhomedir applies the template's __permissions.plist (CHMOD / CHGRP of home-relative paths)
    pp = os.path.join(exp, TPL, "__permissions.plist")
    if os.path.isfile(pp):
        with open(pp, "rb") as f:
            for e in plistlib.load(f):
                if e.get("Command") != "CHMOD":
                    continue          # CHGRP _qtss /Sites/Streaming: no Sites in this template
                for rel in e.get("Paths", []):
                    p = os.path.join(home, rel.lstrip("/"))
                    if os.path.isdir(p) and not os.path.islink(p):
                        meta(p, stat.S_IFDIR | int(e["Argument"], 8), UID, GID)
    return n


def add(exp, out, mkdir_in_out):
    """mkdir_in_out(rel) -> absolute directory OUT/rel, created (with EXPORT's attributes) if needed"""
    if os.path.exists(os.path.join(exp, DS, "users", NAME + ".plist")):
        raise SystemExit("guiuser: EXPORT already has a user %r" % NAME)
    mkdir_in_out(DS + "/users")
    rec = {
        "name": [NAME], "realname": [REALNAME], "uid": [str(UID)], "gid": [str(GID)],
        "home": ["/" + HOME_REL], "shell": ["/bin/zsh"], "generateduid": [GUID], "passwd": ["*"],
    }
    for w in WRITERS:
        rec["_writers_" + w] = [NAME]
    put_plist(out, DS + "/users/%s.plist" % NAME, rec)
    home = os.path.join(mkdir_in_out("Users"), NAME)
    if not os.path.isdir(home):
        os.mkdir(home, 0o755)
    meta(home, 0o40750, UID, GID)
    n = copy_template(exp, home)
    with open(os.path.join(exp, "System/Library/CoreServices/SystemVersion.plist"), "rb") as f:
        sv = plistlib.load(f)
    sa = {k: True for k in SA_SEEN}
    sa.update({k: sv["ProductVersion"] for k in SA_VERSION})
    sa["LastSeenBuddyBuildVersion"] = sv["ProductBuildVersion"]
    prefs = os.path.join(home, "Library/Preferences")
    p = os.path.join(prefs, "com.apple.SetupAssistant.plist")
    with open(p + ".xnu-um-new", "wb") as f:
        plistlib.dump(sa, f, fmt=plistlib.FMT_BINARY)
    os.chmod(p + ".xnu-um-new", 0o600)
    meta(p + ".xnu-um-new", 0o100600, UID, GID)
    os.replace(p + ".xnu-um-new", p)
    g = os.path.join(prefs, ".GlobalPreferences.plist")
    gp = {}
    if os.path.isfile(g):
        with open(g, "rb") as f:
            gp = plistlib.load(f)
    gp.update(GLOBAL_PREFS)
    with open(g + ".xnu-um-new", "wb") as f:
        plistlib.dump(gp, f, fmt=plistlib.FMT_BINARY)
    os.chmod(g + ".xnu-um-new", 0o644)
    meta(g + ".xnu-um-new", 0o100644, UID, GID)
    os.replace(g + ".xnu-um-new", g)
    return ("user %s uid %d gid %d (staff, standard, no password), GeneratedUID %s, /%s with %d template objects, "
            "Setup Assistant panes seen for %s %s, global prefs %s" % (NAME, UID, GID, GUID, HOME_REL, n,
                                                                         sv["ProductVersion"], sv["ProductBuildVersion"],
                                                                         sorted(GLOBAL_PREFS)))
