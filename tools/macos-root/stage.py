#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""stage.py: write an extracted Darwin tree as a *staging* directory that tools/hostfs-import consumes.

  - file data / directories / symlinks / hard links: native objects (data already decompressed)
  - Darwin xattrs: Linux 'user.<darwin-name>' xattrs; values the host fs refuses (too big) go into an
    AppleDouble '._<name>' companion (copyfile(3) ATTR block), which hostfs-import merges
  - owner, mode (incl. setuid/sticky), st_flags, birth time, device type/rdev: one flat mtree(5) manifest
    line per object ("./path type=.. uid=.. gid=.. mode=.. flags=.. birthtime=.."), fed to
    `hostfs-import --mtree`
  - device nodes / fifos / sockets: empty regular files, real type in the manifest
"""
import errno, os, stat, struct

FLAG_BITS = [  # Darwin st_flags -> mtree names understood by hostfs-import
    (0x1, "nodump"), (0x2, "uchg"), (0x4, "uappnd"), (0x8, "opaque"), (0x20, "compressed"),
    (0x40, "tracked"), (0x80, "datavault"), (0x8000, "hidden"), (0x10000, "arch"), (0x20000, "schg"),
    (0x40000, "sappnd"), (0x80000, "restricted"), (0x100000, "sunlnk"), (0x800000, "firmlink"),
    (0x40000000, "dataless")]
UF_COMPRESSED = 0x20
SAFE = set(b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-+,@:%=~^()[]{}!$&'")
TYPES = {stat.S_IFREG: "file", stat.S_IFDIR: "dir", stat.S_IFLNK: "link", stat.S_IFCHR: "char",
         stat.S_IFBLK: "block", stat.S_IFIFO: "fifo", stat.S_IFSOCK: "socket"}


def vis(path_bytes):
    out = []
    for c in path_bytes:
        if c in SAFE or c == 0x2F:
            out.append(chr(c))
        else:
            out.append("\\%03o" % c)
    return "".join(out)


def flag_names(flags):
    names = []
    rest = flags
    for bit, nm in FLAG_BITS:
        if flags & bit:
            names.append(nm)
            rest &= ~bit
    if rest:
        names.append("0x%x" % rest)
    return ",".join(names) if names else "none"


def appledouble(xattrs):
    """copyfile(3)-style AppleDouble with FinderInfo + ATTR block holding all xattrs (except FinderInfo)."""
    fi = xattrs.get("com.apple.FinderInfo", b"\0" * 32)[:32].ljust(32, b"\0")
    items = [(k, v) for k, v in xattrs.items() if k not in ("com.apple.FinderInfo", "com.apple.ResourceFork")]
    rsrc = xattrs.get("com.apple.ResourceFork")
    hdr_len = 26 + 12 * (2 if rsrc is not None else 1)
    fi_off = hdr_len
    attr_off = fi_off + 32 + 2
    # entry table
    ents = b""
    p = attr_off + 36
    names = []
    for k, v in items:
        nb = k.encode("utf-8", "surrogateescape") + b"\0"
        elen = (11 + len(nb) + 3) & ~3
        names.append((nb, v, elen))
        p += elen
    data_start = p
    blobs = b""
    off = data_start
    for nb, v, elen in names:
        e = struct.pack(">IIHB", off, len(v), 0, len(nb)) + nb
        ents += e.ljust(elen, b"\0")
        blobs += v
        off += len(v)
    total = data_start + len(blobs)
    attr = b"ATTR" + struct.pack(">IIII", 0, total, data_start, len(blobs)) + b"\0" * 12 + \
        struct.pack(">HH", 0, len(names))
    fin = fi + b"\0\0" + attr + ents + blobs
    entries = [(9, fi_off, len(fin))]
    tail = b""
    if rsrc is not None:
        entries.append((2, fi_off + len(fin), len(rsrc)))
        tail = rsrc
    head = struct.pack(">II", 0x00051607, 0x00020000) + b"\0" * 16 + struct.pack(">H", len(entries))
    for eid, eo, el in entries:
        head += struct.pack(">III", eid, eo, el)
    assert len(head) == hdr_len
    return head + fin + tail


class Stage:
    def __init__(self, root, mtree_path, inline_max=32768):
        self.root = os.path.abspath(root)
        os.makedirs(self.root, exist_ok=True)
        self.mt = open(mtree_path, "w", encoding="utf-8")
        self.mt.write("#mtree\n# written by xnu-um tools/macos-root/stage.py (flat form)\n")
        self.inline_max = inline_max
        self.stats = {"dirs": 0, "files": 0, "links": 0, "hardlinks": 0, "special": 0, "xattrs": 0,
                      "appledouble": 0, "bytes": 0}

    def path(self, rel):
        rel = rel.strip("/") if isinstance(rel, str) else rel.decode("utf-8", "surrogateescape").strip("/")
        parts = [c for c in rel.split("/") if c]
        for c in parts:
            if c in (".", ".."):
                raise ValueError("unsafe path component in %r" % rel)
            if c.startswith("._"):
                self.stats["dotunderscore"] = self.stats.get("dotunderscore", 0) + 1
        return os.path.join(self.root, *parts) if parts else self.root, "/".join(parts)

    def manifest(self, rel, mode, uid, gid, flags, btime_ns=None, rdev=None):
        t = TYPES[stat.S_IFMT(mode)]
        line = "./%s type=%s" % (vis(rel.encode("utf-8", "surrogateescape")), t) if rel else ". type=dir"
        if t != "link":
            line += " uid=%d gid=%d mode=%04o flags=%s" % (uid, gid, stat.S_IMODE(mode), flag_names(flags))
        if btime_ns is not None and t != "link":
            line += " birthtime=%d.%09d" % (btime_ns // 1000000000, btime_ns % 1000000000)
        if rdev is not None and t in ("char", "block"):
            line += " device=%d,%d" % ((rdev >> 24) & 0xFF, rdev & 0xFFFFFF)
        self.mt.write(line + "\n")

    def xattrs(self, p, xattrs):
        big = {}
        for k, v in sorted(xattrs.items()):
            if len(v) > self.inline_max:
                big[k] = v
                continue
            try:
                os.setxattr(p, "user." + k, v, follow_symlinks=False)
                self.stats["xattrs"] += 1
            except OSError as e:
                if e.errno not in (errno.E2BIG, errno.ENOSPC, errno.ERANGE):
                    raise
                big[k] = v
        if big:
            d, n = os.path.split(p)
            with open(os.path.join(d, "._" + n), "wb") as f:
                f.write(appledouble(big))
            self.stats["appledouble"] += 1
            self.stats["xattrs"] += len(big)

    def add(self, rel, mode, uid=0, gid=0, flags=0, mtime_ns=None, btime_ns=None, xattrs=None,
            data=None, src=None, link=None, rdev=None, hardlink_to=None):
        """data: bytes; src: callable(fileobj) that writes the data; link: symlink target (bytes/str)."""
        p, rel = self.path(rel)
        fmt = stat.S_IFMT(mode)
        # an existing object at p (a re-run over the same STAGE) is overwritten with os.replace, never deleted
        # (AGENTS.md); only a non-directory in the way of a directory is moved aside (see _aside)
        tmp = p + ".stage-new"
        if hardlink_to is not None:
            tp, _ = self.path(hardlink_to)
            os.makedirs(os.path.dirname(p), 0o755, exist_ok=True)
            os.link(tp, tmp)
            os.replace(tmp, p)
            self.stats["hardlinks"] += 1
            self.manifest(rel, mode, uid, gid, flags, btime_ns, rdev)
            return
        if fmt == stat.S_IFDIR:
            if not os.path.isdir(p) or os.path.islink(p):
                if os.path.lexists(p):
                    self._aside(p)
                os.makedirs(p, 0o755, exist_ok=True)
            os.chmod(p, (mode & 0o777) | 0o700)
            self.stats["dirs"] += 1
        elif fmt == stat.S_IFLNK:
            os.makedirs(os.path.dirname(p), 0o755, exist_ok=True)
            os.symlink(link, tmp)
            os.replace(tmp, p)
            self.stats["links"] += 1
            self.manifest(rel, mode, uid, gid, flags)
            return
        else:
            if os.path.isdir(p) and not os.path.islink(p):
                self._aside(p)
            os.makedirs(os.path.dirname(p), 0o755, exist_ok=True)
            with open(tmp, "wb") as f:
                if fmt == stat.S_IFREG:
                    if data is not None:
                        f.write(data)
                    elif src is not None:
                        src(f)
                    self.stats["bytes"] += f.tell()
            os.replace(tmp, p)
            os.chmod(p, (mode & 0o777) | 0o600 if fmt == stat.S_IFREG else 0o600)
            self.stats["files" if fmt == stat.S_IFREG else "special"] += 1
        if xattrs:
            self.xattrs(p, xattrs)
        self.manifest(rel, mode, uid, gid, flags, btime_ns, rdev)
        if mtime_ns is not None:
            os.utime(p, ns=(mtime_ns, mtime_ns), follow_symlinks=False)

    def _aside(self, p):
        """move an object of the wrong type out of the way (into STAGE/.stage-aside/); nothing is deleted"""
        d = os.path.join(self.root, ".stage-aside")
        os.makedirs(d, 0o755, exist_ok=True)
        n = 0
        while os.path.lexists(os.path.join(d, "%d" % n)):
            n += 1
        os.rename(p, os.path.join(d, "%d" % n))
        print("stage: moved %s aside to %s/%d (clean up with tools/trash.sh)" % (p, d, n))

    def set_dir_times(self, rel, mtime_ns):
        p, _ = self.path(rel)
        os.utime(p, ns=(mtime_ns, mtime_ns), follow_symlinks=False)

    def close(self):
        self.mt.close()
