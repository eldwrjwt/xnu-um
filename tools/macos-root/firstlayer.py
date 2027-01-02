#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""firstlayer.py: a first-start layer from the upper of one finished seed run (checked copy, owner marks kept).

usage: firstlayer.py ls|wide UPPER LAYER --plan|--write [--lowers=L1:L2:...]
       firstlayer.py stamps FIRST SYSTEMVERSION LAYER --plan|--write
       firstlayer.py verify LAYER [LAYSHA]
       firstlayer.py --selftest

A fresh overlay root pays macOS's first-start work on every boot (LaunchServices registers every bundle, the test
user's first login migrates its home). A seed run does that work once, is left to become quiet and shut down, and is
never booted again; this tool copies what its upper holds, minus everything that is a key, a credential, trust,
privacy, account, location or diagnostic state or belongs to one run, into a lower layer for later fresh runs.

  ls    only LaunchServices' saved databases: every regular *.csstore in
        private/var/folders/*/*/0/com.apple.LaunchServices.dv/ (root's and the test user's lsd), plus the folders
        above them. A folder's owner marks come from UPPER; its user.overlay.opaque is NOT copied (ls adds files
        only and must not hide what lower layers have in those folders).
  wide  everything UPPER holds except macOS 26's userseed rule, unchanged: autologin.user_excluded() =
        mkwarm.EXCLUDE + autologin.USER_EXCLUDE + autologin.USER_PAT + keychains (no keychains, TCC, authorization,
        keybags, trust, accounts, location, diagnostics, per-run files), plus EXTRA_EXCLUDE / EXTRA_PAT below for what
        macOS 27 keeps elsewhere. Folders as in UPPER (mode, owner marks, user.overlay.opaque), symlinks recreated,
        whiteouts hard-linked (an unprivileged program cannot make one).
  stamps  the test user's last-login version stamps, as a small layer above FIRST (a wide layer): see write_stamps.
  verify  LAYER read back against LAYER.list (and the list against LAYSHA); nothing is written.

hostfs's own store (.xnu-um at the export root, docs/hostfs.md) is never walked. What of it belongs to a copied
entry goes along, so that no owner mark is lost:
  - a large Darwin xattr is a file .xnu-um/xattr/ID named by the entry's user.xnu-um.r.NAME: copied, if UPPER has it;
    otherwise it must be in a layer of LOWERS, which stays below the new layer;
  - a symlink's owner, mode and flags are the target of .xnu-um/link/INO.BTIME (the symlink's inode number and birth
    time, hex): the recreated symlink gets a record under its own new number and birth time, with the same text.

UPPER must be the upper of a run that has shut down and is never booted again: a process
whose command line names the run stops the tool. Regular files are COPIED (not linked) with their user.xnu-um.*
xattrs (the owner marks: uid, gid, mode, flags; Darwin xattrs); user.overlay.metacopy / redirect stop the tool.
The write goes to LAYER.part and is renamed to LAYER only after the check pass: every entry read back and compared
with UPPER (type, data sha256, symlink target, every user.xnu-um.* value byte for byte, opaque where copied).
Free space at the start: the layer's size plus 27 GiB if it is below 50 MB, else plus 28 GiB; stop below 25 GiB
during the write.
Writes LAYER.list (one line per entry: kind, size, sha256 of data, sha256 of owner marks, path; its sha256 is the
LAYSHA printed at the end) and LAYER.excluded.txt (wide: each path left out, its size and the rule).
Reads nothing but UPPER, LOWERS and LAYER; no network; prints no file contents."""
import ctypes, hashlib, os, plistlib, re, stat, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import autologin  # noqa: E402

GIB = 1 << 30
STOP_FLOOR = 25 * GIB


def start_need(nbytes):
    """free space a write of NBYTES needs at its start: 2 GiB above the floor for a layer below 50 MB, else 3 GiB"""
    return STOP_FLOOR + (2 * GIB if nbytes < 50 * 1000 * 1000 else 3 * GIB) + nbytes


LS_DV = "com.apple.LaunchServices.dv"
STORE = ".xnu-um"                        # hostfs's store (HOSTFS_STORE_DIR)
XA_SIDECAR = "user.xnu-um.r."           # + Darwin name: value is a 16-hex sidecar id
# wide: paths macOS 26's rule (autologin.user_excluded, unchanged) does not name, as macOS 27 keeps them
EXTRA_EXCLUDE = (
    # keys: the system keychain's unlock key, Kerberos keys, device pairing, FairPlay
    "private/var/db/SystemKey", "private/etc/krb5.keytab", "private/var/db/.configureLocalKDC",
    "private/var/db/lockdown", "private/var/db/fpsd",
    # trust and accounts: identity preferences, media-services and Apple account caches
    "Library/Preferences/com.apple.security.systemidentities.plist",
    "Users/user/Library/Caches/com.apple.amsaccountsd", "Users/user/Library/Caches/com.apple.appleaccountd",
    "Users/user/Library/Preferences/com.apple.appleaccountd.plist",
    # diagnostics: the log store, symbol caches, crash reports, core dumps (process memory)
    "private/var/db/diagnostics", "private/var/db/dscsym", "private/var/db/DiagnosticsReporter",
    "Library/Application Support/CrashReporter", "cores", "private/cores",
    # the translator's hint store: what may fill it is decided on its own, never brought in by a layer
    "private/var/db/xnu-um",
    # one run's or one machine's state: a login block, the data volume's event journal
    "private/etc/nologin", "System/Volumes/Data/.fseventsd")
EXTRA_PAT = re.compile("|".join((
    r"(^|/)com\.apple\.TCC(/|$)",                           # privacy (also under private/var/containers/...)
    r"(^|/)[^/]*(locationd|routined|findmy)[^/]*(/|$)",     # location and Find My
    r"(^|/)com\.apple\.kvs(/|$)",                           # cloud key-value sync and its change tokens
    r"(^|/)com\.apple\.DeviceConfiguration(/|$)",           # managed-device settings (with Exchange accounts)
    r"^private/var/folders/[^/]+/[^/]+/0/(Store|com\.apple\.ScreenTimeAgent)(/|$)",    # Screen Time store, tokens
    r"^private/var/folders/[^/]+/[^/]+/[^/]+/com\.apple\.(trustd|tccd|appleaccountd)(/|$)",  # trust, privacy, account caches
    r"^private/var/folders/[^/]+/[^/]+/T(/|$)",             # per-run temporary files
    r"(^|/)(Logs|CrashReporter|DiagnosticReports)/",        # what log and crash folders hold (the folder stays)
    r"(^|/)com\.apple\.DumpPanic\.panicLogPathBreadcrumb$",
    r"(^|/)com\.apple\.settingshost\.diagnostics(/|$)",
    r"^Library/Preferences/com\.apple\.PowerManagement\.[0-9A-Fa-f-]{36}\.plist$",    # per machine
    r"(^|/)DuetExpertCenter/.*DeviceId[^/]*\.uuid$",                                   # per machine
)), re.I)


def excluded(rel, upper, autologin):
    w = autologin.user_excluded(rel, upper)
    if w:
        return w
    for e in EXTRA_EXCLUDE:
        if rel == e or rel.startswith(e + "/"):
            return "extra-exclude " + e
    return "extra-pattern" if EXTRA_PAT.search(rel) else None


class Statx(ctypes.Structure):
    _fields_ = [("raw", ctypes.c_ubyte * 256)]


_libc = ctypes.CDLL(None, use_errno=True)


def ino_btime(p):
    """(inode, birth time in ns) of p itself (not followed), as hostfs names a symlink's record; None without btime"""
    b = Statx()
    if _libc.statx(-100, os.fsencode(p), 0x100, 0x800 | 0x100, ctypes.byref(b)) != 0:   # AT_FDCWD, NOFOLLOW
        raise OSError(ctypes.get_errno(), "statx", p)
    raw = bytes(b.raw)
    mask, = struct.unpack_from("<I", raw, 0)
    if not mask & 0x800:                                                                    # STATX_BTIME
        return None
    ino, = struct.unpack_from("<Q", raw, 32)
    sec, nsec = struct.unpack_from("<qI", raw, 80)
    return ino, sec * 1000000000 + nsec


def link_rec_name(p):
    ib = ino_btime(p)
    return None if ib is None else "%x.%x" % ib


def link_leftovers(upper, lowers, recs, used, nobt):
    """the owner records in UPPER's store that no copied symlink found under its own inode and birth time. Two kinds
    still belong to a symlink the guest saw, and neither may be dropped without a word:
    a) a symlink the seed run copied up (an owner change is enough; one it then renamed stops the tool, as its path no
       longer matches a lower): through the overlay it had the LOWER's inode number with
       the upper's birth time, and hostfs named its record so. Found by the birth time and the lower's inode at the
       same path; added to RECS (the new layer gets it under the new symlink's own name). Links made in one clock tick
       share a birth time, so a leftover record may also stop the tool through an unrelated link; both stops are safe.
    b) a symlink only a lower has, whose owner the seed run changed: hostfs wrote only a record, under the lower
       symlink's inode and birth time. Carried as it is: the new layer lies above that lower.
    Returns (record names to carry, count of records of no symlink: of links the seed run removed)."""
    ld = os.path.join(upper, STORE, "link")
    left = {}
    for rn in (os.listdir(ld) if os.path.isdir(ld) else []):
        m = re.fullmatch(r"([0-9a-f]+)\.([0-9a-f]+)", rn)
        if rn not in used and m and os.path.islink(os.path.join(ld, rn)):
            left[rn] = (int(m[1], 16), int(m[2], 16))
    bybt = {}
    for rn, (ino, bt) in left.items():
        bybt.setdefault(bt, []).append(rn)
    for r, bt in nobt:
        cand = [rn for rn in bybt.get(bt, ()) if rn in left and
                any(os.path.islink(os.path.join(l, r)) and os.lstat(os.path.join(l, r)).st_ino == left[rn][0]
                    for l in lowers)]
        if len(cand) > 1:
            die("%s: %d owner records fit its birth time and a lower's inode" % (r, len(cand)))
        if cand:
            recs[r] = os.readlink(os.path.join(ld, cand[0]))
            del left[cand[0]]
        elif any(rn in left for rn in bybt.get(bt, ())):
            die("%s has no owner record, and a record with its birth time fits no symlink in LOWERS" % r)
    carried = []
    want = {}
    for rn, (ino, bt) in left.items():
        want.setdefault(ino, []).append(rn)
    for l in lowers if want else ():
        stack = [l]
        while stack:
            d = stack.pop()
            try:
                it = list(os.scandir(d))
            except OSError as e:
                die("cannot read %s: %s" % (d, e.strerror))
            for e in it:
                if e.is_symlink() and e.inode() in want:
                    ib = ino_btime(e.path)
                    for rn in want[e.inode()]:
                        if rn in left and ib == left[rn]:
                            carried.append(rn)
                            del left[rn]
                elif e.is_dir(follow_symlinks=False):
                    stack.append(e.path)
    return sorted(carried), len(left)


def die(msg):
    sys.exit("firstlayer: " + msg)


def walk_error(e):
    """os.walk would skip a folder it cannot read, and its entries would be missing without a word"""
    die("cannot read %s: %s" % (e.filename, e.strerror))


def sha_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def marks(p, opaque):
    """every user.xnu-um.* value (owner record, Darwin xattrs, sidecar ids, the rw mark; on a sidecar its
    user.xnu-um.of, the name of the file it was written for: out of date in a copy, which only means that hostfs does
    not remove that sidecar with its file, costing room, never data), and user.overlay.opaque if OPAQUE"""
    out = {}
    for k in os.listxattr(p, follow_symlinks=False):
        if k.startswith("user.xnu-um.") or (opaque and k == "user.overlay.opaque"):
            out[k] = os.getxattr(p, k, follow_symlinks=False)
    return out


def marks_sha(m):
    h = hashlib.sha256()
    for k in sorted(m):
        h.update(k.encode() + b"\0" + m[k] + b"\0")
    return h.hexdigest()


def refuse_data_elsewhere(p):
    for k in os.listxattr(p, follow_symlinks=False):
        if k in ("user.overlay.metacopy", "user.overlay.redirect", "user.overlay.whiteout"):
            die("%s has %s (data or a whiteout lives elsewhere): refusing" % (p, k))


def free(path):
    s = os.statvfs(path)
    return s.f_bavail * s.f_frsize


def run_in_use(upper):
    run = os.path.basename(os.path.dirname(os.path.abspath(upper)))
    me = str(os.getpid())
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or pid == me:
            continue
        try:
            with open("/proc/%s/cmdline" % pid, "rb") as f:
                cl = f.read().replace(b"\0", b" ").decode("utf-8", "replace")
        except OSError:
            continue
        if ("ovl/" + run) in cl or ("OVL=" + run) in cl or ("out-" + run) in cl:
            return pid, cl[:160]
    return None


def select_ls(upper):
    ents = []                            # (kind, rel)
    base = "private/var/folders"
    bp = os.path.join(upper, base)
    for a in sorted(os.listdir(bp)) if os.path.isdir(bp) else []:
        for b in sorted(os.listdir(os.path.join(bp, a))):
            dv = os.path.join(base, a, b, "0", LS_DV)
            if not os.path.isdir(os.path.join(upper, dv)) or os.path.islink(os.path.join(upper, dv)):
                continue
            for n in sorted(os.listdir(os.path.join(upper, dv))):
                p = os.path.join(upper, dv, n)
                if n.endswith(".csstore") and stat.S_ISREG(os.lstat(p).st_mode):
                    ents.append(("F", os.path.join(dv, n)))
    if not ents:
        die("no LaunchServices store under %s" % bp)
    dirs = set()
    for _, rel in ents:
        parts = rel.split("/")[:-1]
        for i in range(1, len(parts) + 1):
            dirs.add("/".join(parts[:i]))
    return [("D", d) for d in sorted(dirs, key=lambda d: (d.count("/"), d))] + ents, {}


def select_wide(upper, autologin):
    ents, skip = [], {}
    for root, ds, fs in os.walk(upper, onerror=walk_error):
        rr = os.path.relpath(root, upper)
        rr = "" if rr == "." else rr
        keep = []
        for dn in sorted(ds):
            rel = os.path.join(rr, dn)
            if rel == STORE:
                continue                        # hostfs's store: only what copied entries refer to, see main()
            w = excluded(rel, upper, autologin)
            if w:
                skip[rel] = w
                continue
            p = os.path.join(root, dn)
            if os.path.islink(p):
                ents.append(("L", rel))
                continue
            refuse_data_elsewhere(p)
            ents.append(("D", rel))
            keep.append(dn)
        ds[:] = keep
        for fn in sorted(fs):
            rel = os.path.join(rr, fn)
            if rel == STORE:
                skip[rel] = "hostfs store, not a folder"
                continue
            w = excluded(rel, upper, autologin)
            if w:
                skip[rel] = w
                continue
            st = os.lstat(os.path.join(root, fn))
            if stat.S_ISLNK(st.st_mode):
                ents.append(("L", rel))
            elif stat.S_ISCHR(st.st_mode) and st.st_rdev == 0:
                ents.append(("W", rel))
            elif stat.S_ISREG(st.st_mode):
                refuse_data_elsewhere(os.path.join(root, fn))
                ents.append(("F", rel))
            else:
                skip[rel] = "not a regular file"
    return ents, skip


def size_of(p):
    if os.path.isdir(p) and not os.path.islink(p):
        return sum(os.lstat(os.path.join(r, f)).st_size for r, _, fs in os.walk(p, onerror=walk_error) for f in fs)
    return os.lstat(p).st_size


def verify(layer, want):
    """firstlayer.py verify LAYER [LAYSHA]: LAYER read back against LAYER.list (and the list against LAYSHA)"""
    with open(layer + ".list", "rb") as f:
        body = f.read()
    got = hashlib.sha256(body).hexdigest()
    if want and got != want:
        die("%s.list has sha256 %s, not %s" % (layer, got, want))
    bad, seen = 0, set()
    lines_ = body.decode().split("\n")
    if lines_[-1] != "":
        die("%s.list does not end with a newline" % layer)
    for ln in lines_[:-1]:
        k, f1, f2, f3, rel = ln.split(" ", 4)
        seen.add(rel)
        d = os.path.join(layer, rel)
        try:
            st = os.lstat(d)
            if k in "FS":
                ok = stat.S_ISREG(st.st_mode) and "%d %s %s" % (st.st_size, sha_file(d), marks_sha(marks(d, False))) \
                    == "%s %s %s" % (f1, f2, f3)
            elif k == "D":
                ok = stat.S_ISDIR(st.st_mode) and "%o" % (st.st_mode & 0o7777) == f1 and \
                    marks_sha(marks(d, True)) == f3
            elif k == "L":
                rn = link_rec_name(d)
                rp = os.path.join(layer, STORE, "link", rn) if rn else None
                if rp and os.path.islink(rp):
                    seen.add(os.path.join(STORE, "link", rn))
                rec = hashlib.sha256(os.readlink(rp).encode()).hexdigest() if rp and os.path.islink(rp) else "-"
                ok = stat.S_ISLNK(st.st_mode) and hashlib.sha256(os.readlink(d).encode()).hexdigest() == f2 and \
                    rec == f3
            elif k == "R":
                ok = stat.S_ISLNK(st.st_mode) and hashlib.sha256(os.readlink(d).encode()).hexdigest() == f2
            else:
                ok = stat.S_ISCHR(st.st_mode) and st.st_rdev == 0
        except OSError as e:
            ok = False
            print("firstlayer: %s: %s" % (rel, e))
        if not ok:
            bad += 1
            print("firstlayer: DIFFERS: %s %s" % (k, rel))
    extra = []
    for root, ds, fs in os.walk(layer, onerror=walk_error):
        for n in ds + fs:
            rel = os.path.relpath(os.path.join(root, n), layer)
            if rel not in seen and rel not in (STORE, STORE + "/xattr", STORE + "/link"):
                extra.append(rel)
    for r in extra[:20]:
        print("firstlayer: NOT IN THE LIST: %s" % r)
    if bad or extra:
        die("%s: %d entries differ, %d not in the list" % (layer, bad, len(extra)))
    print("firstlayer: %s equals its list: %d entries; LAYSHA %s" % (layer, len(lines_) - 1, got))


HOME = "Users/user"                     # guiuser.py's test user
ST_DIRS = ("Users", HOME, HOME + "/Library", HOME + "/Library/Preferences")
ST_FILE = HOME + "/Library/Preferences/loginwindow.plist"
ST_MIGRATED = HOME + "/Library/ContainerManager/mcm_migration_status.plist"
ST_META = b"v1 mode=0100600 uid=501 gid=20 flags=0x0"


def stamps(version, build):
    """loginwindow's last-login stamps for ProductVersion VERSION and ProductBuildVersion BUILD (ValueError on another
    form). System: major << 24 | minor << 16 | patch << 8. Build (26C91, 26E5a): major << 21 | train letter (A = 0)
    << 16 | number << 5 | suffix letter (a = 1, none = 0)."""
    m = re.fullmatch(r"(\d+)(?:\.(\d+))?(?:\.(\d+))?", version)
    if not m:
        raise ValueError("ProductVersion %r" % version)
    v = [int(x) if x else 0 for x in m.groups()]
    if v[0] > 127 or v[1] > 255 or v[2] > 255:
        raise ValueError("ProductVersion %r out of range" % version)
    b = re.fullmatch(r"(\d+)([A-Z])(\d+)([a-z]?)", build)
    if not b:
        raise ValueError("ProductBuildVersion %r" % build)
    bm, bn, bs = int(b[1]), int(b[3]), (ord(b[4]) - 96) if b[4] else 0
    if bm > 1023 or bn > 2047:
        raise ValueError("ProductBuildVersion %r out of range" % build)
    return {"SystemVersionStampAsString": version, "SystemVersionStampAsNumber": v[0] << 24 | v[1] << 16 | v[2] << 8,
            "BuildVersionStampAsString": build,
            "BuildVersionStampAsNumber": bm << 21 | (ord(b[2]) - 65) << 16 | bn << 5 | bs}


def write_stamps(first, svp, layer, act):
    """loginwindow keeps in the user's Library/Preferences/loginwindow.plist the system version of the last login, four
    keys and nothing else. Without them it takes the login for the first one on this system and runs UserAccountUpdater
    before it starts the Dock. The keys are written here from the guest's SystemVersion.plist (ProductVersion,
    ProductBuildVersion), never copied from a boot, and only above FIRST, a wide layer with the migrated user state they
    claim (its .list and the container manager's migration status), into their own LAYER: the user's folders with
    FIRST's host mode and marks (no opaque mark) and the file (binary plist, 0600, owner 501:20)."""
    if not os.path.isfile(first + ".list") or not os.path.isfile(os.path.join(first, ST_MIGRATED)):
        die("%s is not a first-start layer with the migrated user state: no stamps written" % first)
    for d in ST_DIRS:
        p = os.path.join(first, d)
        if os.path.islink(p) or not os.path.isdir(p) or \
                "user.xnu-um.meta" not in os.listxattr(p, follow_symlinks=False):
            die("%s: %s missing or without an owner mark" % (first, d))
    if os.path.lexists(os.path.join(first, ST_FILE)):
        die("%s already has %s" % (first, ST_FILE))
    try:
        with open(svp, "rb") as f:
            sv = plistlib.load(f)
        st = stamps(sv["ProductVersion"], sv["ProductBuildVersion"])
    except (OSError, ValueError, KeyError, TypeError, plistlib.InvalidFileException) as e:
        die("%s: %s: no stamps written" % (svp, e))
    data = plistlib.dumps(st, fmt=plistlib.FMT_BINARY)
    print("firstlayer: stamps %s" % ", ".join("%s=%s" % kv for kv in sorted(st.items())))
    part = layer + ".part"
    for p in (layer, part, layer + ".list"):
        if os.path.lexists(p):
            die("%s exists" % p)
    fr = free(os.path.dirname(layer))
    print("firstlayer: free %.1f GiB; need %.1f GiB to start" % (fr / GIB, start_need(len(data)) / GIB))
    if fr < start_need(len(data)):
        die("not enough free space to start")
    if act == "--plan":
        return
    os.mkdir(part, 0o755)
    for d in ST_DIRS:
        s, t = os.path.join(first, d), os.path.join(part, d)
        os.mkdir(t)
        os.chmod(t, os.lstat(s).st_mode & 0o7777)
        for k, v in marks(s, False).items():
            os.setxattr(t, k, v, follow_symlinks=False)
    f = os.path.join(part, ST_FILE)
    fd = os.open(f, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as fo:
        fo.write(data)
        fo.flush()
        os.fsync(fo.fileno())
    os.chmod(f, 0o600)
    os.setxattr(f, "user.xnu-um.meta", ST_META, follow_symlinks=False)
    for d in reversed(ST_DIRS):
        s = os.lstat(os.path.join(first, d))
        os.utime(os.path.join(part, d), ns=(s.st_atime_ns, s.st_mtime_ns))
    lines = []
    for d in ST_DIRS:
        s, t = os.path.join(first, d), os.path.join(part, d)
        if marks(s, False) != marks(t, True) or (os.lstat(s).st_mode & 0o7777) != (os.lstat(t).st_mode & 0o7777):
            die("check failed: %s; %s left as it is" % (d, part))
        lines.append("D %o - %s %s" % (os.lstat(t).st_mode & 0o7777, marks_sha(marks(t, True)), d))
    with open(f, "rb") as fi:
        got = fi.read()
    if got != data or plistlib.loads(got) != st or marks(f, False) != {"user.xnu-um.meta": ST_META} or \
            stat.S_IMODE(os.lstat(f).st_mode) != 0o600:
        die("check failed: %s; %s left as it is" % (ST_FILE, part))
    lines.append("F %d %s %s %s" % (len(got), hashlib.sha256(got).hexdigest(), marks_sha(marks(f, False)), ST_FILE))
    body = "".join(x + "\n" for x in lines)
    with open(layer + ".list", "w") as fl:
        fl.write(body)
    os.rename(part, layer)
    print("firstlayer: %s written: %d entries; LAYSHA %s" % (
        layer, len(lines), hashlib.sha256(body.encode()).hexdigest()))


def selftest():
    """the stamps' number forms and refusals"""
    n = bad = 0

    def check(name, ok):
        nonlocal n, bad
        n += 1
        if not ok:
            bad += 1
            print("FAIL " + name)
    s = stamps("27.3.1", "26C91")
    check("27.3.1 system number", s["SystemVersionStampAsNumber"] == 453181696)
    check("26C91 build number", s["BuildVersionStampAsNumber"] == 54659936)
    check("strings kept", s["SystemVersionStampAsString"] == "27.3.1" and s["BuildVersionStampAsString"] == "26C91")
    o = stamps("27.4", "26E5a")
    check("27.4 above 27.3.1", o["SystemVersionStampAsNumber"] == (27 << 24 | 4 << 16) and
          o["SystemVersionStampAsNumber"] > s["SystemVersionStampAsNumber"])
    check("26E5a above 26C91", o["BuildVersionStampAsNumber"] == (26 << 21 | 4 << 16 | 5 << 5 | 1) and
          o["BuildVersionStampAsNumber"] > s["BuildVersionStampAsNumber"])
    check("26 system number", stamps("26", "25A354")["SystemVersionStampAsNumber"] == 26 << 24)
    for v, b in (("27.x", "26C91"), ("27.3.1", "c91"), ("27.3.1.1", "26C91"), ("27.3.1", "26C9999")):
        try:
            stamps(v, b)
            check("refuses %s %s" % (v, b), False)
        except ValueError:
            check("refuses %s %s" % (v, b), True)
    print("firstlayer selftest: %d checks, %d failures" % (n, bad))
    return 1 if bad else 0


def main():
    a = sys.argv[1:]
    if a[:1] == ["verify"] and len(a) in (2, 3):
        return verify(os.path.abspath(a[1]), a[2] if len(a) == 3 else None)
    if a[:1] == ["stamps"] and len(a) == 5 and a[4] in ("--plan", "--write"):
        return write_stamps(*map(os.path.abspath, a[1:4]), a[4])
    if a == ["--selftest"]:
        sys.exit(selftest())
    if len(a) not in (4, 5) or a[0] not in ("ls", "wide") or a[3] not in ("--plan", "--write") or \
            (len(a) == 5 and not a[4].startswith("--lowers=")):
        die(__doc__.split("\n\n")[1])
    mode, upper, layer, act = a[0], *map(os.path.abspath, a[1:3]), a[3]
    # LOWERS (colon list, topmost first, the run's lower stack). ls: a folder that has no owner mark in UPPER takes
    # the marks of the topmost lower that has it, as the guest saw it in the seed boot. Both: a sidecar that UPPER
    # does not have must be in one of them (an overlay copy-up keeps the lower file's sidecar ids)
    lowers = [os.path.abspath(x) for x in a[4][len("--lowers="):].split(":")] if len(a) == 5 else []
    if not os.path.isdir(os.path.join(upper, "private/var")) or os.path.islink(upper):
        die("%s is not a run's upper" % upper)
    u = run_in_use(upper)
    if u:
        die("the run is still in use: pid %s: %s" % u)
    part = layer + ".part"
    for p in (layer, part, layer + ".list", layer + ".excluded.txt"):
        if os.path.lexists(p):
            die("%s exists" % p)
    ents, skip = select_ls(upper) if mode == "ls" else select_wide(upper, autologin)
    opaque = mode == "wide"
    # no mark may be lost: every entry's owner mark is there in UPPER (ls: all of them must have
    # one, as the layer's folders then decide what the guest sees for private/var/...); sqlite stores go with
    # their -wal / -shm partners or not at all
    taken = {r for _, r in ents}
    msrc = {}                                   # rel -> where its owner marks come from (default UPPER)
    nomark = [r for k, r in ents if k in "DF" and "user.xnu-um.meta" not in
              os.listxattr(os.path.join(upper, r), follow_symlinks=False)]
    print("firstlayer: entries without user.xnu-um.meta in UPPER: %d%s" % (
        len(nomark), (" (first: %s)" % ", ".join(nomark[:5])) if nomark else ""))
    if nomark and mode == "ls":
        for r in nomark:
            lp = next((os.path.join(l, r) for l in lowers if os.path.isdir(os.path.join(l, r)) and
                       not os.path.islink(os.path.join(l, r)) and "user.xnu-um.meta" in
                       os.listxattr(os.path.join(l, r), follow_symlinks=False)), None)
            if lp is None or not os.path.isdir(os.path.join(upper, r)):
                die("ls: %s has no owner mark in UPPER or any lower layer given" % r)
            msrc[r] = lp
            print("firstlayer:   marks of %s from %s" % (r, lp[:len(lp) - len(r) - 1]))
    # hostfs's store: large xattrs (sidecars) of copied entries, symlink records of copied symlinks
    side, side_low, recs, used, nobt = [], 0, {}, set(), []
    for k, r in ents:
        p = os.path.join(upper, r)
        if k in "DF":
            for x in os.listxattr(p, follow_symlinks=False):
                if not x.startswith(XA_SIDECAR):
                    continue
                sid = os.getxattr(p, x, follow_symlinks=False).decode("ascii", "replace")
                if not re.fullmatch(r"[0-9a-f]{16}", sid):
                    die("%s: %s is not a sidecar id" % (r, x))
                sr = "%s/xattr/%s" % (STORE, sid)
                if os.path.isfile(os.path.join(upper, sr)) and not os.path.islink(os.path.join(upper, sr)):
                    side.append(sr)
                elif any(os.path.isfile(os.path.join(l, sr)) for l in lowers):
                    side_low += 1
                else:
                    die("%s: sidecar %s of %s is neither in UPPER nor in LOWERS" % (r, sid, x))
        elif k == "L":
            ib = ino_btime(p)
            if ib is None:
                continue
            rn = "%x.%x" % ib
            if os.path.islink(os.path.join(upper, STORE, "link", rn)):
                recs[r] = os.readlink(os.path.join(upper, STORE, "link", rn))
                used.add(rn)
            else:
                nobt.append((r, ib[1]))
    # ls copies no symlink: the records of symlinks it does not copy stay out with them
    carried, nleft = link_leftovers(upper, lowers, recs, used, nobt) if mode == "wide" else ([], 0)
    side = sorted(set(side))
    ents += [("S", sr) for sr in side] + [("R", "%s/link/%s" % (STORE, rn)) for rn in carried]
    print("firstlayer: hostfs store: %d sidecars copied, %d found in LOWERS; %d of %d symlinks have an owner record; "
          "%d records of symlinks in LOWERS carried; %d records of no symlink left out" % (
              len(side), side_low, len(recs), sum(1 for k, _ in ents if k == "L"), len(carried), nleft))
    hard = sum(1 for k, r in ents if k == "F" and os.lstat(os.path.join(upper, r)).st_nlink > 1)
    print("firstlayer: %d files with more than one name in UPPER become files of their own" % hard)
    nl = [r for _, r in ents if "\n" in r]
    if nl:
        die("%d names hold a newline, which the list cannot keep (first: %r)" % (len(nl), nl[0]))
    split = []
    for k, r in ents:
        base = r[:-4] if r.endswith(("-wal", "-shm")) else r
        for p in (base, base + "-wal", base + "-shm"):
            if p != r and os.path.lexists(os.path.join(upper, p)) and p not in taken:
                split.append("%s without %s" % (r, p))
    if split:
        die("sqlite partners would be split: %s" % "; ".join(split[:5]))
    nbytes = sum(os.lstat(os.path.join(upper, r)).st_size for k, r in ents if k in "FS")
    kinds = {k: sum(1 for x, _ in ents if x == k) for k in "DFLWSR"}
    print("firstlayer: %s: %d entries (D %d, F %d, L %d, W %d, S %d, R %d), %.1f MB of file data; %d paths left out "
          "(%.1f MB)" % (mode, len(ents), kinds["D"], kinds["F"], kinds["L"], kinds["W"], kinds["S"], kinds["R"],
                         nbytes / 1e6, len(skip), sum(size_of(os.path.join(upper, r)) for r in skip) / 1e6))
    fr = free(os.path.dirname(layer))
    print("firstlayer: free %.1f GiB; need %.1f GiB to start" % (fr / GIB, start_need(nbytes) / GIB))
    if fr < start_need(nbytes):
        die("not enough free space to start")
    if act == "--plan":
        for k, r in ents[:40]:
            print("  %s %s" % (k, r))
        if len(ents) > 40:
            print("  ... %d more" % (len(ents) - 40))
        for r in sorted(skip)[:40]:
            print("  left out: %-30s %s" % (skip[r][:30], r))
        return
    os.mkdir(part, 0o755)
    written = 0
    for k, rel in ents:
        s, d = os.path.join(upper, rel), os.path.join(part, rel)
        if k == "D":
            os.mkdir(d)
            os.chmod(d, os.lstat(s).st_mode & 0o7777)
            for x, v in marks(msrc.get(rel, s), opaque).items():
                os.setxattr(d, x, v, follow_symlinks=False)
        elif k == "L":
            os.symlink(os.readlink(s), d)
            if rel in recs:
                rn = link_rec_name(d)
                if rn is None:
                    die("%s keeps no birth times: the owner record of %s would be lost" % (part, rel))
                os.makedirs(os.path.join(part, STORE, "link"), 0o700, exist_ok=True)
                os.symlink(recs[rel], os.path.join(part, STORE, "link", rn))
        elif k == "R":                          # a lower symlink's record, as it is
            os.makedirs(os.path.dirname(d), 0o700, exist_ok=True)
            os.symlink(os.readlink(s), d)
        elif k == "W":
            os.link(s, d, follow_symlinks=False)
        else:
            if k == "S":
                os.makedirs(os.path.dirname(d), 0o700, exist_ok=True)
            fd = os.open(d, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with open(s, "rb") as fi, os.fdopen(fd, "wb") as fo:
                for b in iter(lambda: fi.read(1 << 20), b""):
                    fo.write(b)
                    written += len(b)
                    if written % (64 << 20) < len(b) and free(part) < STOP_FLOOR:
                        die("free space below 25 GiB during the write; %s left as it is" % part)
                fo.flush()
                os.fsync(fo.fileno())
            os.chmod(d, os.lstat(s).st_mode & 0o7777)
            for x, v in marks(s, False).items():
                os.setxattr(d, x, v, follow_symlinks=False)
            st = os.lstat(s)
            os.utime(d, ns=(st.st_atime_ns, st.st_mtime_ns))
    for k, rel in reversed(ents):              # folder times as in UPPER, after their entries went in
        if k == "D":
            st = os.lstat(os.path.join(upper, rel))
            os.utime(os.path.join(part, rel), ns=(st.st_atime_ns, st.st_mtime_ns))
    # check pass: read every entry back and compare with UPPER
    lines, bad = [], 0
    for k, rel in ents:
        s, d = os.path.join(upper, rel), os.path.join(part, rel)
        ss, ds_ = os.lstat(s), os.lstat(d)
        if k in "FS":
            ok = stat.S_ISREG(ds_.st_mode) and sha_file(s) == sha_file(d) and marks(s, False) == marks(d, False)
            lines.append("%s %d %s %s %s" % (k, ds_.st_size, sha_file(d), marks_sha(marks(d, False)), rel))
        elif k == "D":
            ok = stat.S_ISDIR(ds_.st_mode) and marks(msrc.get(rel, s), opaque) == marks(d, opaque) and \
                (ss.st_mode & 0o7777) == (ds_.st_mode & 0o7777)
            lines.append("D %o - %s %s" % (ds_.st_mode & 0o7777, marks_sha(marks(d, opaque)), rel))
        elif k == "L":
            ok = stat.S_ISLNK(ds_.st_mode) and os.readlink(s) == os.readlink(d)
            rec = "-"
            if rel in recs:
                rn = link_rec_name(d)
                rp = os.path.join(part, STORE, "link", rn) if rn else None
                ok = ok and rp is not None and os.path.islink(rp) and os.readlink(rp) == recs[rel]
                rec = hashlib.sha256(recs[rel].encode()).hexdigest()
            lines.append("L - %s %s %s" % (hashlib.sha256(os.readlink(d).encode()).hexdigest(), rec, rel))
        elif k == "R":
            ok = stat.S_ISLNK(ds_.st_mode) and os.readlink(s) == os.readlink(d)
            lines.append("R - %s - %s" % (hashlib.sha256(os.readlink(d).encode()).hexdigest(), rel))
        else:
            ok = stat.S_ISCHR(ds_.st_mode) and ds_.st_rdev == 0
            lines.append("W - - - %s" % rel)
        if not ok:
            bad += 1
            print("firstlayer: CHECK FAILED: %s %s" % (k, rel))
    if bad:
        die("%d entries differ from UPPER; %s left as it is, not renamed" % (bad, part))
    body = "".join(x + "\n" for x in lines)
    with open(layer + ".list", "w") as f:
        f.write(body)
    if mode == "wide":
        with open(layer + ".excluded.txt", "w") as f:
            for r in sorted(skip):
                f.write("%12d  %-30s %s\n" % (size_of(os.path.join(upper, r)), skip[r][:30], r))
    os.rename(part, layer)
    print("firstlayer: %s written: %d entries, %.1f MB; all checked equal to UPPER; LAYSHA %s" % (
        layer, len(ents), written / 1e6, hashlib.sha256(body.encode()).hexdigest()))


if __name__ == "__main__":
    main()
