#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""apfsx.py IMAGE STAGE MTREE [--forks DIR] [--prefix PATH] [--volume N] [--list]

Read-only APFS extractor (pure Python, written from Apple's public "Apple File System Reference").
Walks the container (latest valid checkpoint superblock, container object map), one volume (volume
object map, file-system B-tree, and for sealed volumes the fext tree) and writes every object through
stage.py (data + user.* xattrs + flat mtree) under STAGE/PREFIX.

decmpfs-compressed files (UF_COMPRESSED + com.apple.decmpfs) are written decompressed:
  - forks reconstructed by ridiff.py (--forks DIR: forks.json + forks.bin, keyed by the resource fork's
    first physical extent) are taken uncompressed from forks.bin (this is how the LZBITMAP type 13/14
    files of installer cryptexes are recovered: no LZBITMAP decoder exists or is needed);
  - other types via tools/hostfs-import's decmpfs decoder (zlib, LZVN, LZFSE, raw).
Encrypted volumes are not supported (installer cryptexes are not encrypted).
"""
import argparse, importlib.machinery, importlib.util, json, os, stat, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import stage  # noqa: E402


def load_hostfs_import():
    path = os.path.join(HERE, "..", "hostfs-import")
    loader = importlib.machinery.SourceFileLoader("hostfs_import", path)
    spec = importlib.util.spec_from_loader("hostfs_import", loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


OBJ_PHYSICAL = 0x40000000
OBJ_EPHEMERAL = 0x80000000
OBJ_STORAGE_MASK = 0xC0000000
BTNODE_ROOT, BTNODE_LEAF, BTNODE_FIXED, BTNODE_HASHED = 1, 2, 4, 8
OBJ_ID_MASK = (1 << 60) - 1
J_INODE, J_XATTR, J_SIBLING, J_DSTREAM_ID, J_EXTENT, J_DREC = 3, 4, 5, 6, 8, 9
XATTR_DATA_STREAM, XATTR_DATA_EMBEDDED, XATTR_FS_OWNED = 1, 2, 4
INCOMPAT_CASE_INSENSITIVE, INCOMPAT_NORM_INSENSITIVE, INCOMPAT_SEALED = 0x1, 0x8, 0x20
ROOT_DIR_INO = 2
UF_COMPRESSED = 0x20
DT_TO_IFMT = {1: stat.S_IFIFO, 2: stat.S_IFCHR, 4: stat.S_IFDIR, 6: stat.S_IFBLK, 8: stat.S_IFREG,
              10: stat.S_IFLNK, 12: stat.S_IFSOCK}


def fletcher64(b):
    s1 = s2 = 0
    for (w,) in struct.iter_unpack("<I", b[8:]):
        s1 = (s1 + w) % 0xFFFFFFFF
        s2 = (s2 + s1) % 0xFFFFFFFF
    c1 = 0xFFFFFFFF - ((s1 + s2) % 0xFFFFFFFF)
    c2 = 0xFFFFFFFF - ((s1 + c1) % 0xFFFFFFFF)
    return (c2 << 32) | c1


class APFS:
    def __init__(self, path):
        self.f = open(path, "rb")
        b0 = self.f.read(4096)
        if b0[32:36] != b"NXSB":
            raise SystemExit("not an APFS container (no NXSB at block 0)")
        self.bs = struct.unpack_from("<I", b0, 36)[0]
        nx = self.read(0)
        # latest valid superblock in the checkpoint descriptor area
        desc_blocks, _, desc_base = struct.unpack_from("<IIQ", nx, 104)
        best = nx
        if not desc_blocks & 0x80000000:
            for i in range(desc_blocks & 0x7FFFFFFF):
                b = self.read(desc_base + i)
                if b[32:36] == b"NXSB" and (struct.unpack_from("<I", b, 24)[0] & 0xFFFF) == 1 and \
                        struct.unpack_from("<Q", b, 0)[0] == fletcher64(b) and \
                        struct.unpack_from("<Q", b, 16)[0] > struct.unpack_from("<Q", best, 16)[0]:
                    best = b
        self.nx = best
        self.xid = struct.unpack_from("<Q", best, 16)[0]
        self.omap = self.load_omap(struct.unpack_from("<Q", best, 160)[0])
        self.fs_oids = [o for o in struct.unpack_from("<100Q", best, 184) if o]

    def read(self, paddr, n=1):
        self.f.seek(paddr * self.bs)
        b = self.f.read(self.bs * n)
        if len(b) != self.bs * n:
            raise ValueError("short read at block %d" % paddr)
        return b

    def read_bytes(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    # ---- B-trees ----
    def node_records(self, node, fixed_kv=None):
        flags, level, nkeys = struct.unpack_from("<HHI", node, 32)
        toff, tlen = struct.unpack_from("<HH", node, 40)
        toc = 56 + toff
        kstart = toc + tlen
        vend = self.bs - (40 if flags & BTNODE_ROOT else 0)
        out = []
        for i in range(nkeys):
            if flags & BTNODE_FIXED:
                ko, vo = struct.unpack_from("<HH", node, toc + 4 * i)
                kl, vl = fixed_kv
                if not flags & BTNODE_LEAF:
                    vl = 8
                k = node[kstart + ko:kstart + ko + kl]
                v = node[vend - vo:vend - vo + vl] if vo != 0xFFFF else None
            else:
                ko, kl, vo, vl = struct.unpack_from("<HHHH", node, toc + 8 * i)
                k = node[kstart + ko:kstart + ko + kl]
                v = node[vend - vo:vend - vo + vl] if vo != 0xFFFF else None
            out.append((k, v))
        return flags, level, out

    def walk_tree(self, root_paddr, fixed_kv=None, resolve=None, root_oid=0):
        """Yield all leaf (key, value) records. resolve(oid) -> paddr for virtual child oids.
        In hashed (sealed-volume) virtual trees the index values {child, sha256} store the child's
        virtual oid relative to the tree's root oid (observed on macOS 26 cryptex images: every child
        resolves through the volume omap as root_oid + value, and nowhere else)."""
        stack = [root_paddr]
        while stack:
            paddr = stack.pop()
            node = self.read(paddr)
            flags, level, recs = self.node_records(node, fixed_kv)
            if flags & BTNODE_LEAF:
                for kv in recs:
                    yield kv
            else:
                kids = [struct.unpack_from("<Q", v, 0)[0] for _, v in recs]
                if flags & BTNODE_HASHED and resolve:
                    kids = [root_oid + k for k in kids]
                for c in reversed(kids):
                    stack.append(resolve(c) if resolve else c)

    def load_omap(self, omap_paddr):
        om = self.read(omap_paddr)
        tree = struct.unpack_from("<Q", om, 48)[0]
        m = {}
        for k, v in self.walk_tree(tree, (16, 16)):
            oid, xid = struct.unpack_from("<QQ", k, 0)
            flags, size, paddr = struct.unpack_from("<IIQ", v, 0)
            if xid <= self.xid and (oid not in m or m[oid][0] < xid):
                m[oid] = (xid, paddr, flags)
        return m


class Volume:
    def __init__(self, c, index):
        self.c = c
        vo = c.fs_oids[index]
        self.sb = sb = c.read(c.omap[vo][1])
        if sb[32:36] != b"APSB":
            raise SystemExit("volume %d: bad APSB" % index)
        self.incompat = struct.unpack_from("<Q", sb, 56)[0]
        root_type = struct.unpack_from("<I", sb, 116)[0]
        self.omap = c.load_omap(struct.unpack_from("<Q", sb, 128)[0])
        root_oid = struct.unpack_from("<Q", sb, 136)[0]
        self.name = sb[704:960].split(b"\0")[0].decode("utf-8", "replace")
        self.role = struct.unpack_from("<H", sb, 964)[0]
        fext_oid = struct.unpack_from("<Q", sb, 1032)[0]
        self.hashed = bool(self.incompat & (INCOMPAT_CASE_INSENSITIVE | INCOMPAT_NORM_INSENSITIVE))
        if root_type & OBJ_STORAGE_MASK == OBJ_PHYSICAL:
            self.resolve = None
            root_paddr = root_oid
        else:
            self.resolve = lambda oid: self.omap[oid][1]
            root_paddr = self.resolve(root_oid)
        self.inodes, self.drecs, self.xattrs, self.extents = {}, {}, {}, {}
        for k, v in c.walk_tree(root_paddr, None, self.resolve, root_oid):
            hdr = struct.unpack_from("<Q", k, 0)[0]
            oid, typ = hdr & OBJ_ID_MASK, hdr >> 60
            if typ == J_INODE:
                self.inodes[oid] = v
            elif typ == J_DREC:
                if self.hashed:
                    nl = struct.unpack_from("<I", k, 8)[0] & 0x3FF
                    name = k[12:12 + nl]
                else:
                    nl = struct.unpack_from("<H", k, 8)[0]
                    name = k[10:10 + nl]
                name = name.rstrip(b"\0")
                fid, added, dflags = struct.unpack_from("<QQH", v, 0)
                self.drecs.setdefault(oid, []).append((name, fid, dflags & 0xF))
            elif typ == J_XATTR:
                nl = struct.unpack_from("<H", k, 8)[0]
                name = k[10:10 + nl].rstrip(b"\0").decode("utf-8", "surrogateescape")
                self.xattrs.setdefault(oid, {})[name] = v
            elif typ == J_EXTENT:
                la = struct.unpack_from("<Q", k, 8)[0]
                lf, pb = struct.unpack_from("<QQ", v, 0)
                self.extents.setdefault(oid, []).append((la, lf & 0x00FFFFFFFFFFFFFF, pb))
        if fext_oid:
            for k, v in c.walk_tree(fext_oid, (16, 16)):
                pid, la = struct.unpack_from("<QQ", k, 0)
                lf, pb = struct.unpack_from("<QQ", v, 0)
                self.extents.setdefault(pid, []).append((la, lf & 0x00FFFFFFFFFFFFFF, pb))
        for l in self.extents.values():
            l.sort()

    def inode(self, ino):
        v = self.inodes[ino]
        (parent, private, ctime, mtime, chtime, atime, iflags, nlink, _pc, _wg, bsd_flags, uid, gid,
         mode) = struct.unpack_from("<QQQQQQQiIIIIIH", v, 0)
        usize = struct.unpack_from("<Q", v, 84)[0] if len(v) >= 92 else 0
        xf = {}
        if len(v) > 92:
            n, used = struct.unpack_from("<HH", v, 92)
            hdrs = [struct.unpack_from("<BBH", v, 96 + 4 * i) for i in range(n)]
            p = 96 + 4 * n
            for t, _fl, sz in hdrs:
                xf[t] = v[p:p + sz]
                p += (sz + 7) & ~7
        size = struct.unpack_from("<Q", xf[8], 0)[0] if 8 in xf else 0
        rdev = struct.unpack_from("<I", xf[14], 0)[0] if 14 in xf else None
        return dict(parent=parent, private=private, btime=ctime, mtime=mtime, atime=atime, nlink=nlink,
                    flags=bsd_flags, uid=uid, gid=gid, mode=mode, size=size, rdev=rdev, iflags=iflags,
                    usize=usize)

    def stream_extents(self, sid):
        return self.extents.get(sid, [])

    def read_stream(self, sid, size, out=None):
        """Read a data stream of logical `size`. Returns bytes, or writes to out (file object)."""
        bs = self.c.bs
        buf = [] if out is None else None
        pos = 0
        for la, ln, pb in self.stream_extents(sid):
            if pos >= size:
                break
            if la > pos:                       # hole
                gap = min(la, size) - pos
                if out is None:
                    buf.append(bytes(gap))
                else:
                    out.seek(gap, os.SEEK_CUR)
                pos += gap
            n = min(ln, size - pos)
            off = 0
            while off < n:
                k = min(n - off, 1 << 24)
                b = bytes(k) if pb == 0 else self.c.read_bytes(pb * bs + off, k)
                if len(b) != k:
                    raise ValueError("short extent read")
                if out is None:
                    buf.append(b)
                else:
                    out.write(b)
                off += k
            pos += n
        if pos < size:
            if out is None:
                buf.append(bytes(size - pos))
            else:
                out.seek(size - pos, os.SEEK_CUR)
        if out is not None:
            out.truncate(size)
            return None
        return b"".join(buf)

    def xattr_value(self, v):
        flags, xlen = struct.unpack_from("<HH", v, 0)
        if flags & XATTR_DATA_EMBEDDED:
            return flags, v[4:4 + xlen], None
        xoid = struct.unpack_from("<Q", v, 4)[0]
        size = struct.unpack_from("<Q", v, 12)[0]
        return flags, None, (xoid, size)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("stage")
    ap.add_argument("mtree")
    ap.add_argument("--forks")
    ap.add_argument("--prefix", default="")
    ap.add_argument("--volume", type=int, default=0)
    ap.add_argument("--list", action="store_true", help="only print volume info and the file count")
    a = ap.parse_args()
    c = APFS(a.image)
    vol = Volume(c, a.volume)
    print("container xid=%d bs=%d volumes=%d; volume %d %r role=%#x incompat=%#x sealed=%s inodes=%d extents=%d"
          % (c.xid, c.bs, len(c.fs_oids), a.volume, vol.name, vol.role, vol.incompat,
             bool(vol.incompat & INCOMPAT_SEALED), len(vol.inodes), sum(len(x) for x in vol.extents.values())))
    if a.list:
        return
    forkmap = {}
    forkbin = None
    if a.forks:
        meta = json.load(open(os.path.join(a.forks, "forks.json")))
        for fk in meta["forks"]:
            forkmap[fk["extents"][0][0]] = fk
        forkbin = open(os.path.join(a.forks, "forks.bin"), "rb")
    hi = load_hostfs_import()
    st = stage.Stage(a.stage, a.mtree)
    prefix = a.prefix.strip("/")
    # parent directories of the prefix
    acc = ""
    for comp in [x for x in prefix.split("/") if x][:-1]:
        acc = acc + "/" + comp if acc else comp
        if not os.path.isdir(st.path(acc)[0]):
            st.add(acc, stat.S_IFDIR | 0o755, 0, 0, 0)
    done = {}          # inode -> staged rel path (hard links)
    counts = {"forkdata": 0, "decmpfs": 0, "errors": 0}
    errors = []
    dir_times = []

    def join(rel, name):
        return (rel + "/" + name) if rel else name

    def emit(ino, rel):
        info = vol.inode(ino)
        mode = info["mode"]
        fmt = stat.S_IFMT(mode)
        xr = vol.xattrs.get(ino, {})
        xattrs = {}
        symlink = None
        rsrc_ref = None
        for name, v in xr.items():
            flags, emb, ref = vol.xattr_value(v)
            if name == "com.apple.fs.symlink":
                symlink = (emb if emb is not None else vol.read_stream(ref[0], ref[1])).rstrip(b"\0")
                continue
            if flags & XATTR_FS_OWNED:
                continue
            if name == "com.apple.ResourceFork" and ref is not None:
                rsrc_ref = ref
            xattrs[name] = (emb, ref)
        flags = info["flags"]
        if fmt == stat.S_IFLNK:
            st.add(rel, mode, info["uid"], info["gid"], flags, link=symlink or b"")
            return
        if fmt == stat.S_IFDIR:
            vals = {k: (e if e is not None else vol.read_stream(r[0], r[1])) for k, (e, r) in xattrs.items()}
            st.add(rel, mode, info["uid"], info["gid"], flags, btime_ns=info["btime"], xattrs=vals)
            dir_times.append((rel, info["mtime"]))
            return
        if fmt == stat.S_IFREG and ino in done:
            # same inode as the first name, which was written decompressed below: the metadata (one record per
            # inode in the hostfs export) must not get UF_COMPRESSED back from this name's mtree line
            if flags & UF_COMPRESSED and "com.apple.decmpfs" in xattrs:
                flags &= ~UF_COMPRESSED
            st.add(rel, mode, info["uid"], info["gid"], flags, btime_ns=info["btime"], hardlink_to=done[ino])
            return
        data = None
        src = None
        if fmt == stat.S_IFREG and flags & UF_COMPRESSED and "com.apple.decmpfs" in xattrs:
            e, r = xattrs.pop("com.apple.decmpfs")
            hdr = e if e is not None else vol.read_stream(r[0], r[1])
            ctype, usize = struct.unpack_from("<IQ", hdr, 4)
            fk = None
            if rsrc_ref is not None:
                ex = vol.stream_extents(rsrc_ref[0])
                if ex:
                    fk = forkmap.get(ex[0][2] * c.bs)
            try:
                if fk is not None:
                    if fk["size"] != usize:
                        raise ValueError("fork size %d != decmpfs size %d" % (fk["size"], usize))
                    forkbin.seek(fk["data_offset"])
                    data = forkbin.read(usize)
                    counts["forkdata"] += 1
                else:
                    rs = vol.read_stream(rsrc_ref[0], rsrc_ref[1]) if rsrc_ref is not None else None
                    data = hi.decmpfs_decode(hdr, rs)
                    counts["decmpfs"] += 1
                xattrs.pop("com.apple.ResourceFork", None)
                flags &= ~UF_COMPRESSED
            except Exception as ex:   # keep going, report
                counts["errors"] += 1
                errors.append("/%s: decmpfs type %d: %s" % (rel, ctype, ex))
                data = b""
        elif fmt == stat.S_IFREG:
            def src(f, _sid=info["private"], _size=info["size"]):
                vol.read_stream(_sid, _size, f)
        vals = {k: (e if e is not None else vol.read_stream(r[0], r[1])) for k, (e, r) in xattrs.items()}
        st.add(rel, mode, info["uid"], info["gid"], flags, mtime_ns=info["mtime"], btime_ns=info["btime"],
               xattrs=vals, data=data, src=src, rdev=info["rdev"])
        if fmt == stat.S_IFREG:
            done[ino] = rel

    def walk(ino, rel):
        emit(ino, rel)
        for name, fid, dt in sorted(vol.drecs.get(ino, [])):
            nm = name.decode("utf-8", "surrogateescape")
            if "/" in nm or nm in (".", "..", ""):
                errors.append("bad name %r in /%s" % (nm, rel))
                continue
            child = join(rel, nm)
            if DT_TO_IFMT.get(dt) == stat.S_IFDIR:
                walk(fid, child)
            else:
                emit(fid, child)

    sys.setrecursionlimit(10000)
    walk(ROOT_DIR_INO, prefix)
    for rel, mt in reversed(dir_times):
        st.set_dir_times(rel, mt)
    st.close()
    for e in errors:
        print("apfsx: error: " + e, file=sys.stderr)
    print("apfsx: " + " ".join("%s=%d" % kv for kv in sorted({**st.stats, **counts}.items())))
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
