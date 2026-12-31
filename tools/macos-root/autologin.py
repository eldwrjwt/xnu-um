#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""autologin.py: the auto-login layer for tools/run-macos.sh AUTOLOGIN=1 (built by `mkroot.sh autologin`).

usage: autologin.py record LAYER LOWER...          user's record with an empty password, into LAYER
       autologin.py collect LAYER UPPER LOWER...   the files the stock auto-login setter wrote in a build boot
       autologin.py wallpaper LAYER IMAGE LOWER... the user's desktop picture: a still IMAGE (a path in the guest,
                                                   under /System/Library/Desktop Pictures) instead of the aerial
       autologin.py uaprefs LAYER LOWER...         the user's Accessibility preferences: "Reduce transparency" on
                                                   (com.apple.universalaccess reduceTransparency, opaque menu bar,
                                                   Dock and sidebars: no glass/blur materials for the software
                                                   compositor to render; GPU agent boot 254)
       autologin.py ourfile LAYER SRC REL MODE SHA256 LOWER...
                                                   one of our own files (built under $K, never an Apple binary) at REL,
                                                   root:wheel MODE (octal), only if SRC's sha256 is SHA256 and no LOWER
                                                   has REL (e.g. the GPU agent's umclipd LaunchAgent)
       autologin.py webkitseed LAYER UPPER[,UPPER...] LOWER...
                                                   WebKit's compiled sandbox profiles (the user's DARWIN_USER_CACHE_DIR
                                                   com.apple.WebKit.*.Sandbox/CompiledSandbox) from a seed boot's UPPER
                                                   (Safari launched once), with their directories' metadata (perf P-PERF18)
       autologin.py iconseed LAYER UPPER LOWER...  iconservices' icon store (/Library/Caches/com.apple.iconservices.store
                                                   records, *.isdata) and the user's icon caches (DARWIN_USER_CACHE_DIR
                                                   com.apple.iconservices/{store.index,__cache_info__}, com.apple.dock.iconcache)
                                                   from a seed boot's UPPER (one login + a Finder pass over the app folders), so
                                                   a first login does not render every icon again (metal agent, coordinator)
       autologin.py userseed LAYER UPPER REPORT    the user state of a seed boot's UPPER after the first-login wave
                                                   (everything but secrets, security policy, identity / per-device
                                                   state and per-run files: USER_EXCLUDE), hard-linked; LAYER's own
                                                   files win; REPORT = the paths left out (rootfs us0/us1, 25 Dec)
       autologin.py gpubundle LAYER BUNDLE EXPORT  drivers/UMMetal's UMMetal.bundle at /Library/GPUBundles (desktop
                                                   only: in the xnu-um layer SecurityAgent loads it and the login
                                                   window restarts every ~10 s; mklayer.gpu_bundle)

macOS's own auto-login, nothing patched: loginwindow logs in `autoLoginUser` (/Library/Preferences/
com.apple.loginwindow.plist) with the password in /etc/kcpassword. guiuser.py's `user` has no password at all
(passwd "*", no authentication_authority), which opendirectoryd cannot authenticate, so the layer gives it the empty
password the way dslocal stores one:
- record: the topmost LOWER's users/user.plist plus `authentication_authority` ";ShadowHash;HASHLIST:<SALTED-SHA512-
  PBKDF2>", `ShadowHashData` (a binary plist {SALTED-SHA512-PBKDF2: {entropy = PBKDF2-HMAC-SHA512("", salt,
  iterations, 128 bytes), salt (32 random bytes), iterations}}) and `passwd` "********", the format opendirectoryd
  writes itself. Written offline because the stock setters fail under xnu-um: `dscl . -passwd` takes opendirectoryd's
  change-password path, which verifies an old password the record does not have ("no ShadowHash data"), and
  `sysadminctl -addUser` hits a kernel fault (STATUS.md). The build boot checks the result with stock
  `dscl . -authonly user ''`.
- collect: after the build boot ran stock `sysadminctl -autologin set -userName user -password ''` (loginwindow's
  SessionAgent writes /etc/kcpassword; sysadminctl sets autoLoginUser), COLLECT is copied from UPPER into LAYER.
  The user's record is also taken from UPPER if opendirectoryd rewrote it there.
- wallpaper: the user's wallpaper store, `~/Library/Application Support/com.apple.wallpaper/Store/Index.plist`, in the
  format WallpaperAgent writes itself when a system picture is chosen (provider com.apple.wallpaper.choice.image, an
  ImageChoiceConfiguration {type systemDesktopPicture, url} and the picker options as binary plists), plus the agent's preferences
  (com.apple.wallpaper.plist: store migration done), so the first login starts with a still picture: no aerial
  video (the default) is downloaded, decoded or composited. Config only; any later choice in System Settings
  overwrites it in the run's upper.
Every copy keeps the source's user.xnu-um.* xattrs (Darwin mode/owner/flags, quarantine). Each parent directory is
created with the xattrs of the topmost source that has it, so the merged directory keeps its Darwin metadata and
sealed-mode marks. overlayfs-internal xattrs (user.overlay.*) are not copied; metacopy, redirect and whiteout sources
are refused. Nothing is deleted or overwritten: LAYER must not already have the file.
"""
import datetime, hashlib, os, plistlib, stat, sys, urllib.parse

USER_REL = "private/var/db/dslocal/nodes/Default/users/user.plist"
WP_STORE = "Users/user/Library/Application Support/com.apple.wallpaper/Store/Index.plist"
WP_PREFS = "Users/user/Library/Preferences/com.apple.wallpaper.plist"
WP_DIRS = {"Users/user/Library/Application Support/com.apple.wallpaper",
           "Users/user/Library/Application Support/com.apple.wallpaper/Store"}   # created as WallpaperAgent does
UMETA = "v1 mode=0%o uid=501 gid=20 flags=0x0"
RMETA = "v1 mode=0%o uid=0 gid=0 flags=0x0"
OUR_DIRS = {"Library/xnu-um"}   # our own directories, created root:wheel 0755 (no lower has them)
COLLECT = ("private/etc/kcpassword", "Library/Preferences/com.apple.loginwindow.plist")
AUTH = ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"
ITERATIONS = 40000


def xattrs(path):
    return {k: os.getxattr(path, k, follow_symlinks=False)
            for k in os.listxattr(path, follow_symlinks=False) if k.startswith("user.xnu-um.")}


def check_src(path):
    st = os.lstat(path)
    if stat.S_ISCHR(st.st_mode) and st.st_rdev == 0:
        sys.exit("autologin: %s is an overlayfs whiteout" % path)
    if not stat.S_ISREG(st.st_mode):
        sys.exit("autologin: %s is not a regular file" % path)
    for k in os.listxattr(path, follow_symlinks=False):
        if k in ("user.overlay.metacopy", "user.overlay.redirect"):
            sys.exit("autologin: %s has %s (data lives elsewhere): refusing" % (path, k))


def ensure_dirs(layer, rel, srcs):
    parts = os.path.dirname(rel).split("/")
    for i in range(1, len(parts) + 1):
        d = "/".join(parts[:i])
        out = os.path.join(layer, d)
        if os.path.isdir(out):
            continue
        src = next((os.path.join(s, d) for s in srcs if os.path.isdir(os.path.join(s, d))), None)
        if src is None and d not in WP_DIRS and d not in OUR_DIRS:
            sys.exit("autologin: no source has the directory %s" % d)
        os.mkdir(out, 0o755)
        if src is None and d in OUR_DIRS:
            os.setxattr(out, "user.xnu-um.meta", (RMETA % 0o40755).encode(), follow_symlinks=False)
            continue
        if src is None:
            os.setxattr(out, "user.xnu-um.meta", (UMETA % 0o40755).encode(), follow_symlinks=False)
            continue
        for k, v in xattrs(src).items():
            os.setxattr(out, k, v, follow_symlinks=False)


def put(layer, rel, data, meta_src, srcs, meta=None):
    """meta_src: copy its user.xnu-um.* xattrs; or meta: the Darwin metadata string for the new file"""
    out = os.path.join(layer, rel)
    if os.path.lexists(out):
        sys.exit("autologin: %s exists" % out)
    ensure_dirs(layer, rel, srcs)
    fd = os.open(out, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(data)
    for k, v in (xattrs(meta_src).items() if meta is None else [("user.xnu-um.meta", meta.encode())]):
        os.setxattr(out, k, v, follow_symlinks=False)


def topmost(rel, srcs):
    for s in srcs:
        p = os.path.join(s, rel)
        if os.path.lexists(p):
            check_src(p)
            return p
    sys.exit("autologin: no source has %s" % rel)


def record(layer, lowers):
    src = topmost(USER_REL, lowers)
    with open(src, "rb") as f:
        rec = plistlib.load(f)
    if rec.get("name") != ["user"] or rec.get("uid") != ["501"]:
        sys.exit("autologin: %s is not guiuser.py's user (uid 501)" % src)
    if "ShadowHashData" in rec:
        sys.exit("autologin: %s already has ShadowHashData" % src)
    salt = os.urandom(32)
    shd = {"SALTED-SHA512-PBKDF2": {"entropy": hashlib.pbkdf2_hmac("sha512", b"", salt, ITERATIONS, 128),
                                    "iterations": ITERATIONS, "salt": salt}}
    rec["ShadowHashData"] = [plistlib.dumps(shd, fmt=plistlib.FMT_BINARY)]
    rec["authentication_authority"] = [AUTH]
    rec["passwd"] = ["********"]
    put(layer, USER_REL, plistlib.dumps(rec, fmt=plistlib.FMT_BINARY), src, lowers)
    print("autologin: %s: user from %s + empty password (%s, %d iterations)" % (USER_REL, src, AUTH, ITERATIONS))


def collect(layer, upper, lowers):
    srcs = [upper] + lowers
    for rel in COLLECT:
        p = os.path.join(upper, rel)
        if not os.path.lexists(p):
            sys.exit("autologin: the build boot wrote no %s (the stock setter failed)" % rel)
        check_src(p)
        with open(p, "rb") as f:
            put(layer, rel, f.read(), p, srcs)
        print("autologin: %s from the build boot" % rel)
    p = os.path.join(upper, USER_REL)
    if os.path.lexists(p):
        check_src(p)
        with open(p, "rb") as f:
            data = f.read()
        if "ShadowHashData" not in plistlib.loads(data):
            sys.exit("autologin: the build boot's %s lost ShadowHashData" % USER_REL)
        out = os.path.join(layer, USER_REL)
        tmp = out + ".xnu-um-new"
        put(layer, USER_REL + ".xnu-um-new", data, p, srcs)
        os.replace(tmp, out)           # replaces only the record this tool wrote itself in `record`
        print("autologin: %s as opendirectoryd rewrote it in the build boot" % USER_REL)


def wallpaper(layer, image, lowers):
    pfx = "/System/Library/Desktop Pictures/"
    if not image.startswith(pfx) or ".." in image.split("/") or not os.path.isfile(lowers[-1] + image):
        sys.exit("autologin: wallpaper: %s is not a file under %s" % (image, pfx))
    for rel in (WP_STORE, WP_PREFS):
        if any(os.path.lexists(os.path.join(s, rel)) for s in lowers):
            sys.exit("autologin: wallpaper: a lower already has %s" % rel)
    url = "file://" + urllib.parse.quote(image)
    when = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None, microsecond=0)

    def linked(choice, options):
        return {"Type": "linked", "Linked": {"LastSet": when, "LastUse": when, "Content": {
            "Choices": [choice], "Shuffle": "$null", "EncodedOptionValues": options}}}
    bp = lambda x: plistlib.dumps(x, fmt=plistlib.FMT_BINARY)
    # as WallpaperAgent itself stores a picture from /System/Library/Desktop Pictures (captured from the agent after
    # NSWorkspace setDesktopImageURL, 23 Dec): ImageChoiceConfiguration systemDesktopPicture (an `imageFile` choice
    # fails to decode, NSCocoaErrorDomain 4865, and falls back to the aerial), no Files, and the picker's options
    # (fill colour, placement Crop). Linked: the same picture as desktop and idle wallpaper, so no aerial is loaded
    image_choice = {"Provider": "com.apple.wallpaper.choice.image", "Files": [],
                    "Configuration": bp({"type": "systemDesktopPicture", "url": {"relative": url}})}
    options = bp({"values": {
        "color": {"color": {"_0": {"color": {"colorSpace": bp("kCGColorSpaceGenericRGB"),
                                             "components": [0.2549019607843137, 0.4117647058823529,
                                                            0.6666666666666666, 1.0]}}}},
        "placement": {"picker": {"_0": {"id": "Crop"}}}}})
    store = {"AllSpacesAndDisplays": linked(image_choice, options), "SystemDefault": linked(image_choice, options),
             "Spaces": {}, "Displays": {}}
    put(layer, WP_STORE, plistlib.dumps(store, fmt=plistlib.FMT_BINARY), None, lowers, UMETA % 0o100644)
    prefs = {"StoreIndexMigrationVersion": 10, "SonomaFirstRunMigrationPerformed": True}
    put(layer, WP_PREFS, plistlib.dumps(prefs, fmt=plistlib.FMT_BINARY), None, lowers, UMETA % 0o100600)
    print("autologin: %s: %s (still image); %s" % (WP_STORE, url, WP_PREFS))


def webkitseed(layer, uppers, lowers):
    """uppers: the seed boot's upper first, then other runs' uppers for the caches it could not make (the GPU
    process is often killed before it writes one; the file has no per-boot content: same bytes across boots)"""
    base = "private/var/folders"
    found = {}
    for upper in uppers:
        if not os.path.isdir(os.path.join(upper, base)):
            continue
        for a in sorted(os.listdir(os.path.join(upper, base))):
            for b in sorted(os.listdir(os.path.join(upper, base, a))):
                c = os.path.join(base, a, b, "C")
                if not os.path.isdir(os.path.join(upper, c)):
                    continue
                for d in sorted(os.listdir(os.path.join(upper, c))):
                    rel = os.path.join(c, d, "CompiledSandbox")
                    if (d.startswith("com.apple.WebKit.") and d.endswith(".Sandbox") and rel not in found
                            and os.path.isfile(os.path.join(upper, rel))):
                        found[rel] = upper
    if not found:
        sys.exit("autologin: webkitseed: no WebKit CompiledSandbox under %s in %s" % (base, " ".join(uppers)))
    for rel, upper in sorted(found.items()):
        p = os.path.join(upper, rel)
        check_src(p)
        with open(p, "rb") as f:
            put(layer, rel, f.read(), p, [upper] + lowers)
        print("autologin: /%s (%d bytes, from %s)" % (rel, os.path.getsize(p), upper))


UA_PREFS = "Users/user/Library/Preferences/com.apple.universalaccess.plist"


def uaprefs(layer, lowers):
    """The user's own preferences file, as System Settings > Accessibility > Display > Reduce transparency writes it
    (cfprefsd reads it at the first login; universalaccessd adds its own keys later, in the run's upper)"""
    if any(os.path.lexists(os.path.join(s, UA_PREFS)) for s in lowers):
        sys.exit("autologin: uaprefs: a lower already has %s" % UA_PREFS)
    put(layer, UA_PREFS, plistlib.dumps({"reduceTransparency": True}, fmt=plistlib.FMT_BINARY), None, lowers,
        UMETA % 0o100600)
    print("autologin: %s: reduceTransparency = 1" % UA_PREFS)


ICON_STORE = "Library/Caches/com.apple.iconservices.store"
ICON_USER = ("com.apple.iconservices/store.index", "com.apple.iconservices/__cache_info__", "com.apple.dock.iconcache")


def iconseed(layer, upper, lowers):
    """Records are named by a name-based UUID of their icon descriptor. Correction (rootfs, 28 Dec): NOT the same names
    or bytes in two boots of one stack: two fresh roots on build B rendered the same 26-image family at Safari's launch
    with 1 of 25 names in common and no byte-identical image, and missed the B store's copies of it; the descriptor
    holds some per-boot or per-root input (open, scratch/rootfs/is.P4m2 icon tests). Hits go through the user's index.
    __cache_info__ keys the user's index to ProductBuildVersion and language only. Half-written *.tmp, whiteouts and
    anything but regular files are skipped"""
    rels = []
    sd = os.path.join(upper, ICON_STORE)
    for n in sorted(os.listdir(sd)) if os.path.isdir(sd) else []:
        p = os.path.join(sd, n)
        if not stat.S_ISREG(os.lstat(p).st_mode):
            continue
        if n.endswith(".isdata"):
            rels.append(ICON_STORE + "/" + n)
        elif n == "store-info.plist":
            low = next((os.path.join(l, ICON_STORE, n) for l in lowers if os.path.lexists(os.path.join(l, ICON_STORE, n))), None)
            if low is None or open(low, "rb").read() != open(p, "rb").read():
                rels.append(ICON_STORE + "/" + n)
    nrec = len(rels)
    if nrec == 0:
        sys.exit("autologin: iconseed: no icon records under %s" % sd)
    base = "private/var/folders"
    for a in sorted(os.listdir(os.path.join(upper, base))) if os.path.isdir(os.path.join(upper, base)) else []:
        for b in sorted(os.listdir(os.path.join(upper, base, a))):
            for u in ICON_USER:
                rel = os.path.join(base, a, b, "C", u)
                p = os.path.join(upper, rel)
                if os.path.lexists(p) and stat.S_ISREG(os.lstat(p).st_mode):
                    rels.append(rel)
    # the LaunchServices databases of the same boot (metal, 24 Dec: icon unit names derive from LS records, so the
    # store, its index and the csstores must come from one boot to match)
    nuser = len(rels)
    for a in sorted(os.listdir(os.path.join(upper, base))) if os.path.isdir(os.path.join(upper, base)) else []:
        for b in sorted(os.listdir(os.path.join(upper, base, a))):
            dv = os.path.join(base, a, b, "0", "com.apple.LaunchServices.dv")
            if not os.path.isdir(os.path.join(upper, dv)):
                continue
            for n in sorted(os.listdir(os.path.join(upper, dv))):
                p = os.path.join(upper, dv, n)
                if n.endswith(".csstore") and stat.S_ISREG(os.lstat(p).st_mode):
                    rels.append(os.path.join(dv, n))
    total = 0
    for rel in rels:
        p = os.path.join(upper, rel)
        check_src(p)
        with open(p, "rb") as f:
            data = f.read()
        put(layer, rel, data, p, [upper] + lowers)
        total += len(data)
    print("autologin: iconseed: %d icon records + %s + %d LaunchServices csstores (%s) from %s, %d bytes" %
          (nrec, ", ".join(r.split("/C/")[-1] for r in rels[nrec:nuser]) or "no user caches", len(rels) - nuser,
           ", ".join("/".join(r.split("/")[2:4]) for r in rels[nuser:]) or "none", upper, total))


# userseed (coordinator, 25 Dec: rootfs us0/us1): the first-login state of the seed boots, so a fresh overlay does not
# run the first-login wave again (UserAccountUpdater plugins, Settings' IndexSettings, iconservicesagent filling the
# store, IntelligencePlatform, corespotlightd). Left out, as never shared between VMs: (1) mkwarm.py's per-run EXCLUDE
# (cmd jobs, LEAN seed, logs, tmp, run state); (2) secrets and security policy (keychains, TCC, SystemPolicyConfiguration,
# dslocal, keybags, Kerberos, trust, configuration profiles); (3) account / identity / per-device state (IDS, iMessage,
# Accounts, akd, AMS, CloudKit, Trial, analytics, Siri, apsd, ByHost = keyed by the platform UUID, Keychains/<UUID>);
# (4) the swapfile; (5) loginwindow's preferences and kcpassword (the layer's own, from collect)
USER_EXCLUDE = (
    "System/Volumes/VM", "private/var/vm", "private/etc/kcpassword",
    "Library/Keychains", "Users/user/Library/Keychains", "private/var/root",
    "private/var/db/SystemPolicyConfiguration", "private/var/db/dslocal", "private/var/db/keybags",
    "private/var/db/heim-credential-store.archive", "private/var/protected", "private/var/db/mds", "private/var/db/crls",
    "private/var/db/ManagedConfigurationFiles", "private/var/db/ConfigurationProfiles", "private/var/db/analyticsd",
    "private/var/db/locationd", "private/var/db/com.apple.xpc.launchd", "private/var/db/apsd", "private/var/db/TrialArchivingService",
    "Library/Application Support/com.apple.TCC", "Users/user/Library/Application Support/com.apple.TCC",
    "Users/user/Library/IdentityServices", "Users/user/Library/Accounts", "Users/user/Library/AppleMediaServices",
    "Users/user/Library/Caches/com.apple.akd", "Users/user/Library/HTTPStorages/com.apple.akd",
    "Users/user/Library/Caches/CloudKit", "Users/user/Library/Application Support/CloudDocs",
    "Users/user/Library/Application Support/com.apple.ProtectedCloudStorage", "Users/user/Library/Trial",
    "Users/user/Library/Preferences/ByHost", "Users/user/Library/Messages", "Users/user/Library/Assistant",
    "Users/user/Library/Biome/sync", "Library/Preferences/com.apple.loginwindow.plist",
    # (6) per-run diagnostics caches: coresymbolicationd's symbol cache is 112 KB after a quiet first login (cv1) but
    # 657 MB after a seed boot whose stalls were spindumped (autologin-20261225-065220)
    "System/Library/Caches/com.apple.coresymbolicationd", "private/var/db/spindump",
    "private/var/db/DumpPanic", "private/var/db/reportmemoryexception", "private/var/db/systemstats",
    "private/var/db/uuidtext", "Library/OSAnalytics",
    # (7) security policy and key material at system level (rootfs audit of autologin-20261225-065220, 25 Dec):
    # the system keychain's key, authorization db, SecurityAgent, kext / system-extension policy and the AuxKC that
    # kernelmanagerd builds, Background Task Management's approvals, MDM / managed client state
    "private/var/db/SystemKeys", "private/var/db/auth.db", "private/var/db/auth.db-shm", "private/var/db/auth.db-wal",
    "private/var/db/securityagent", "private/var/db/KernelExtensionManagement", "Library/KernelCollections",
    "Library/SystemExtensions", "private/var/db/com.apple.backgroundtaskmanagement",
    "Library/Preferences/com.apple.mdmclient.plist", "Library/Preferences/com.apple.MCX.plist",
    # (8) per-VM / per-install: the entropy seed, network identity (interfaces with MACs, leases, NE uuid cache,
    # networkd's ByHost), the fsevents journal (volume UUID), opendirectory's cache
    "private/var/db/prng.seed", "Library/Preferences/SystemConfiguration", "private/var/db/dhcpclient",
    "private/var/networkd", "Library/Preferences/com.apple.networkextension.uuidcache.plist", "private/var/db/fseventsd",
    "private/var/db/caches/opendirectory",
    # (9) account / identity / payment / sync / device pairing state of the user, and loginwindow's user prefs
    "private/var/db/applepay", "private/var/db/ExtensibleSSO",
    "Users/user/Library/HomeKit", "Users/user/Library/Passes", "Users/user/Library/Mail", "Users/user/Library/Sharing",
    "Users/user/Library/StatusKit", "Users/user/Library/Cookies", "Users/user/Library/HTTPStorages",
    "Users/user/Library/Safari", "Users/user/Library/com.apple.bluetooth.services.cloud", "Users/user/Library/com.apple.iTunesCloud",
    "Users/user/Library/Preferences/com.apple.loginwindow.plist", "Users/user/Library/Preferences/loginwindow.plist",
)
USER_PAT = (r"(^|/)(com\.apple\.(identityservicesd|ids\.|imservice|madrid|imessage|imagent|iChat|MobileSMS|CloudKit|cloudd|"
            r"accountsd|assistant|AppleMediaServices|amsengagementd|itunescloud|commcenter|security|akd|apsd|GEO|icloud|iCloud|"
            r"ProtectedCloudStorage|rapport|sharingd|cloudpaird|findmy|passd|Passwords|messages|sms|imdpersistence|imdsmsrecordstore|"
            r"transparencyd|syncdefaultsd|sociallayerd|CallHistorySyncHelper|ipTelephony|dataaccess|SafariBookmarksSyncAgent|"
            r"Safari\.PasswordBreachAgent|homed)[^/]*\.plist$)|"
            r"(^|/)systemgroup\.com\.apple\.icloud\.searchpartyd[^/]*\.plist$|"
            r"\.keychain(-db)?(-shm|-wal)?$|TCC\.db|\.(pem|p12|cer|crt|key)$|"
            r"(^|/)ByHost(/|$)|(^|/)platform-uuid$")


def user_excluded(rel, src_root):
    """userseed's rule for REL (a path under SRC_ROOT): the reason it stays out, or None"""
    import re
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import mkwarm
    for e in tuple(mkwarm.EXCLUDE) + USER_EXCLUDE:
        if rel == e or rel.startswith(e + "/"):
            return "exclude-list " + e
    if re.search(USER_KC, rel) and not (rel.endswith("/Keychains") and os.path.islink(os.path.join(src_root, rel))):
        return "keychains"
    return "pattern" if re.search(USER_PAT, rel, re.I) else None
# any Keychains directory and what is in it (container ones too); a container's skeleton symlink named Keychains
# (Data/Library/Keychains -> ../../../../Keychains, containermanagerd's layout) holds nothing and stays
USER_KC = r"(^|/)Keychains(/|$)"


def userseed(layer, upper, report):
    """Everything UPPER (the seed run's upper, not booted again) holds, minus USER_EXCLUDE / USER_PAT, into LAYER:
    files and whiteouts hard-linked, symlinks recreated, new directories with UPPER's mode, user.xnu-um.* xattrs and
    user.overlay.opaque. What LAYER already has (the record, kcpassword, wallpaper, uaprefs, iconseed, webkitseed) stays
    as it is. REPORT lists every path left out, with its size and the rule"""
    def why(rel):
        return user_excluded(rel, upper)

    def dirx(s, d):
        for k in os.listxattr(s, follow_symlinks=False):
            if k.startswith("user.xnu-um.") or k == "user.overlay.opaque":
                os.setxattr(d, k, os.getxattr(s, k, follow_symlinks=False), follow_symlinks=False)

    def size(p):
        if os.path.isdir(p) and not os.path.islink(p):
            return sum(os.lstat(os.path.join(r, f)).st_size for r, _, fs in os.walk(p) for f in fs)
        return os.lstat(p).st_size
    skip, kept, made = {}, 0, []
    nf = nb = nwo = nsl = 0
    for root, ds, fs in os.walk(upper):
        rr = os.path.relpath(root, upper)
        rr = "" if rr == "." else rr
        keep = []
        for dn in sorted(ds):
            rel = os.path.join(rr, dn)
            w = why(rel)
            if w:
                skip[rel] = w
                continue
            p, out = os.path.join(root, dn), os.path.join(layer, rel)
            if os.path.islink(p):
                if os.path.lexists(out):
                    kept += 1
                else:
                    os.symlink(os.readlink(p), out)
                    nsl += 1
                continue
            for k in ("user.overlay.redirect", "user.overlay.metacopy"):
                if k in os.listxattr(p, follow_symlinks=False):
                    sys.exit("autologin: userseed: %s has %s: refusing" % (p, k))
            if not os.path.lexists(out):
                os.mkdir(out)
                os.chmod(out, os.stat(p).st_mode & 0o7777)
                dirx(p, out)
                made.append(rel)
            elif not os.path.isdir(out) or os.path.islink(out):
                kept += 1
                continue
            keep.append(dn)
        ds[:] = keep
        for fn in sorted(fs):
            rel = os.path.join(rr, fn)
            w = why(rel)
            if w:
                skip[rel] = w
                continue
            p, out = os.path.join(root, fn), os.path.join(layer, rel)
            if os.path.lexists(out):
                kept += 1
                continue
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                os.symlink(os.readlink(p), out)
                nsl += 1
                continue
            if stat.S_ISCHR(st.st_mode) and st.st_rdev == 0:
                nwo += 1
            elif not stat.S_ISREG(st.st_mode):
                skip[rel] = "not a regular file"
                continue
            else:
                for k in ("user.overlay.metacopy", "user.overlay.redirect"):
                    if k in os.listxattr(p, follow_symlinks=False):
                        sys.exit("autologin: userseed: %s has %s (data lives elsewhere): refusing" % (p, k))
            os.link(p, out)
            nf += 1
            nb += st.st_size
    for rel in reversed(made):         # directory mtimes as in UPPER (after their entries went in)
        st = os.stat(os.path.join(upper, rel))
        os.utime(os.path.join(layer, rel), ns=(st.st_atime_ns, st.st_mtime_ns))
    tmp = report + ".xnu-um-new"
    with open(tmp, "w") as fh:
        fh.write("# autologin.py userseed %s: paths of %s left out of %s\n" % (
            datetime.datetime.now().strftime("%F %T"), upper, layer))
        for rel in sorted(skip):
            fh.write("%10d  %-28s %s\n" % (size(os.path.join(upper, rel)), skip[rel][:28], rel))
    os.replace(tmp, report)
    print("autologin: userseed: %d files hard-linked (%.1f MB, %d whiteouts), %d symlinks, %d directories from %s; "
          "%d kept as the layer has them; %d paths left out (%s, %.1f MB)" % (
              nf, nb / 1048576.0, nwo, nsl, len(made), upper, kept, len(skip), report,
              sum(size(os.path.join(upper, r)) for r in skip) / 1048576.0))


def ourfile(layer, src, rel, mode, sha, lowers):
    if rel.startswith("/") or ".." in rel.split("/"):
        sys.exit("autologin: ourfile: bad path %s" % rel)
    with open(src, "rb") as f:
        data = f.read()
    got = hashlib.sha256(data).hexdigest()
    if got != sha:
        sys.exit("autologin: ourfile: %s has sha256 %s, not the pinned %s" % (src, got, sha))
    if any(os.path.lexists(os.path.join(s, rel)) for s in lowers):
        sys.exit("autologin: ourfile: a lower already has %s" % rel)
    put(layer, rel, data, None, [layer] + lowers, RMETA % (0o100000 | mode))
    os.chmod(os.path.join(layer, rel), mode)
    print("autologin: /%s from %s (sha256 %s..., root:wheel %o)" % (rel, src, sha[:12], mode))


SEED_DENYLIST = os.path.join(os.path.dirname(os.path.abspath(__file__)), "seed-denylist.txt")


def seed_denied(paths, listf=SEED_DENYLIST):
    """[(path, run, reason)] for each seed source under an ovl/<run>/ that seed-denylist.txt names (coordinator
    25 Dec: a run root that had a metald kill may hold blank icons and must never feed a layer). Lines: RUN reason"""
    deny = {}
    try:
        for l in open(listf):
            l = l.split("#", 1)[0].strip()
            if l:
                r, _, why = l.partition(" ")
                deny[r] = why.strip() or "denied"
    except OSError:
        return []
    out = []
    for p in paths:
        parts = os.path.abspath(p).split("/")
        for i in range(len(parts) - 1):
            if parts[i] == "ovl" and parts[i + 1] in deny:
                out.append((p, parts[i + 1], deny[parts[i + 1]]))
                break
    return out


def refuse_denied(paths):
    bad = seed_denied(paths)
    for p, r, why in bad:
        print("autologin: REFUSED seed source %s: run root %s is in seed-denylist.txt (%s)" % (p, r, why))
    if bad:
        sys.exit(2)


def main():
    a = sys.argv[1:]
    if len(a) >= 3 and a[0] in ("webkitseed", "iconseed", "userseed"):
        refuse_denied(a[2].split(",") if a[0] == "webkitseed" else [a[2]])
    if len(a) >= 3 and a[0] == "record":
        record(os.path.abspath(a[1]), [os.path.abspath(p) for p in a[2:]])
    elif len(a) >= 4 and a[0] == "collect":
        collect(os.path.abspath(a[1]), os.path.abspath(a[2]), [os.path.abspath(p) for p in a[3:]])
    elif len(a) >= 4 and a[0] == "wallpaper":
        wallpaper(os.path.abspath(a[1]), a[2], [os.path.abspath(p) for p in a[3:]])
    elif len(a) >= 3 and a[0] == "uaprefs":
        uaprefs(os.path.abspath(a[1]), [os.path.abspath(p) for p in a[2:]])
    elif len(a) >= 3 and a[0] == "webkitseed":
        webkitseed(os.path.abspath(a[1]), [os.path.abspath(u) for u in a[2].split(",")], [os.path.abspath(p) for p in a[3:]])
    elif len(a) >= 3 and a[0] == "iconseed":
        iconseed(os.path.abspath(a[1]), os.path.abspath(a[2]), [os.path.abspath(p) for p in a[3:]])
    elif len(a) == 4 and a[0] == "userseed":
        userseed(os.path.abspath(a[1]), os.path.abspath(a[2]), os.path.abspath(a[3]))
    elif len(a) >= 7 and a[0] == "ourfile":
        ourfile(os.path.abspath(a[1]), os.path.abspath(a[2]), a[3], int(a[4], 8), a[5], [os.path.abspath(p) for p in a[6:]])
    elif len(a) == 4 and a[0] == "gpubundle":
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mklayer
        lay = os.path.abspath(a[1])
        if os.path.lexists(os.path.join(lay, mklayer.GPU_BUNDLE_REL)):
            sys.exit("autologin: %s already has %s" % (lay, mklayer.GPU_BUNDLE_REL))
        print("autologin: " + mklayer.gpu_bundle(os.path.abspath(a[3]), lay, os.path.abspath(a[2])))
    else:
        sys.exit(__doc__.split("\n\n")[1])


if __name__ == "__main__":
    main()
