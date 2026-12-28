"""Read-only APFS: every file, directory and link of one volume of an Apple disk image, in plain Python.

Replaces apfs-fuse, which exists only where FUSE does. The disk images in an IPSW hold a bare APFS
container (block 0 is the NXSB superblock) with one volume, sealed or not. `read_volume()` walks the
file-system tree once, in key order, and returns the tree as `mkapfs.Node`s whose content is still in the
image: a file is read when it is copied out, straight from its extents, so nothing is unpacked first.

What a file is made of:
  - extents: in the file-system tree (J_FILE_EXTENT), or, on a sealed volume, in a tree of their own
  - `com.apple.decmpfs`: contents compressed into that attribute or into the resource fork, in 64 KiB
    pieces of zlib, LZVN, LZFSE or LZBITMAP (all but zlib are decoded by namitool). In 24C69 the system
    image uses types 4 (zlib) and 9 (not compressed), the two cryptexes 14 (LZBITMAP) and 9
"""

from __future__ import annotations

import stat
import struct
import sys
import threading
import zlib
from pathlib import Path
from typing import BinaryIO, Callable, Iterator

from . import InstallerError, REPO_ROOT

if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import mkapfs  # noqa: E402

BTNODE_ROOT, BTNODE_LEAF, BTNODE_FIXED, BTNODE_HASHED = 0x1, 0x2, 0x4, 0x8
PHYSICAL = 0x40000000
INCOMPAT_CASE_INSENSITIVE, INCOMPAT_NORMALIZATION, INCOMPAT_SEALED = 0x1, 0x8, 0x20
UF_COMPRESSED = 0x20
J_INODE, J_XATTR, J_FILE_EXTENT, J_DIR_REC = 3, 4, 8, 9
ROOT_DIR_INO = 2
LEN_MASK = (1 << 56) - 1
PIECE = 65536
KINDS = {3: "zlib", 4: "zlib", 7: "lzvn", 8: "lzvn", 9: "raw", 10: "raw", 11: "lzfse", 12: "lzfse",
         13: "lzbitmap", 14: "lzbitmap"}        # decmpfs type; odd: in the attribute, even: in the resource fork
COPY = 4 * 1024 * 1024

Decoder = Callable[[str, bytes, int], bytes]    # (lzfse|lzvn|lzbitmap, packed data, unpacked size) -> data


class ApfsError(InstallerError):
    pass


class _Image:
    """Positioned reads of one image file from any thread."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self._local = threading.local()

    def read(self, off: int, n: int) -> bytes:
        f = getattr(self._local, "f", None)
        if f is None:
            f = self._local.f = open(self.path, "rb", buffering=0)
        f.seek(off)
        out = f.read(n)
        while len(out) < n:
            more = f.read(n - len(out))
            if not more:
                raise ApfsError(f"{self.path.name} is cut short (wanted {n} bytes at {off})")
            out += more
        return out


class ApfsFile:
    """The content of one file: `size`, `read(off, n)`, `copy_to(f)`; what mkapfs takes as a Node's source."""

    __slots__ = ("vol", "size", "extents", "compressed")

    def __init__(self, vol: "ApfsVolume", size: int, extents: list[tuple[int, int, int]],
                 compressed: tuple[bytes, "ApfsFile | None"] | None = None) -> None:
        self.vol = vol
        self.size = size
        self.extents = extents              # (logical, length, physical block or 0 for a hole), in order
        self.compressed = compressed        # (decmpfs attribute, resource fork)

    def read(self, off: int = 0, n: int | None = None) -> bytes:
        n = max(0, min(self.size - off, self.size if n is None else n))
        if self.compressed is not None:
            first = off // PIECE
            data = b"".join(self.vol.pieces(self, first, (off + n + PIECE - 1) // PIECE))
            return data[off - first * PIECE:][:n]
        out = bytearray(n)
        for logical, length, phys in self.extents:
            a, b = max(off, logical), min(off + n, logical + length)
            if a < b and phys:
                out[a - off:b - off] = self.vol.image.read(phys * self.vol.block + a - logical, b - a)
        return bytes(out)

    def copy_to(self, f: BinaryIO) -> None:
        if self.compressed is not None:
            for piece in self.vol.pieces(self, 0, (self.size + PIECE - 1) // PIECE):
                f.write(piece)
            return
        for off in range(0, self.size, COPY):
            f.write(self.read(off, COPY))


class ApfsVolume:
    def __init__(self, path: Path, index: int = 0, decoder: Decoder | None = None) -> None:
        self.image = _Image(path)
        self.decoder = decoder
        nx = self.image.read(0, 4096)
        if nx[32:36] != b"NXSB":
            raise ApfsError(f"{path.name} is not an APFS disk image")
        self.block, = struct.unpack_from("<I", nx, 36)
        if self.block != 4096:
            raise ApfsError(f"{path.name}: APFS block size {self.block} is not supported")
        nx = self._newest_superblock(nx)
        omap = self._omap(struct.unpack_from("<Q", nx, 160)[0])
        oids = [o for o in struct.unpack_from("<100Q", nx, 184) if o]
        if index >= len(oids):
            raise ApfsError(f"{path.name} has no APFS volume {index}")
        sb = self._node(omap[oids[index]])
        if sb[32:36] != b"APSB":
            raise ApfsError(f"{path.name}: the APFS volume is damaged")
        self.incompat, = struct.unpack_from("<Q", sb, 56)
        self.name = sb[0x2C0:0x3C0].split(b"\0", 1)[0].decode("utf-8", "replace")
        self._hashed_names = bool(self.incompat & (INCOMPAT_CASE_INSENSITIVE | INCOMPAT_NORMALIZATION))
        root_type, = struct.unpack_from("<I", sb, 0x74)
        omap_oid, root_oid = struct.unpack_from("<QQ", sb, 0x80)
        self._map = None if root_type & PHYSICAL else self._omap(omap_oid)
        self._root = root_oid
        self._fext = struct.unpack_from("<Q", sb, 0x408)[0] if self.incompat & INCOMPAT_SEALED else 0
        self.stats: dict[int, int] = {}     # decmpfs type -> files

    # ---- blocks and b-trees

    def _node(self, paddr: int) -> bytes:
        return self.image.read(paddr * self.block, self.block)

    def _newest_superblock(self, nx: bytes) -> bytes:
        desc_blocks, = struct.unpack_from("<I", nx, 104)
        desc_base, = struct.unpack_from("<Q", nx, 112)
        best = nx
        for i in range(desc_blocks & 0x7FFFFFFF):
            b = self._node(desc_base + i)
            if b[32:36] == b"NXSB" and struct.unpack_from("<Q", b, 16)[0] >= struct.unpack_from("<Q", best, 16)[0] \
                    and mkapfs.fletcher64(b) == struct.unpack_from("<Q", b)[0]:
                best = b
        return best

    def _omap(self, paddr: int) -> dict[int, int]:
        tree, = struct.unpack_from("<Q", self._node(paddr), 48)
        out: dict[int, int] = {}
        for k, v in self._walk(tree, None, (16, 16)):
            oid, _xid = struct.unpack_from("<QQ", k)     # in (oid, xid) order: the newest wins
            out[oid] = struct.unpack_from("<Q", v, 8)[0]
        return out

    def _walk(self, oid: int, omap: dict[int, int] | None, fixed: tuple[int, int] | None = None,
              root: int | None = None) -> Iterator[tuple[bytes, bytes]]:
        """Every leaf record below a tree node, in key order."""
        root = oid if root is None else root
        b = self._node(omap[oid] if omap is not None else oid)
        flags, level, nkeys, toc_off, toc_len = struct.unpack_from("<HHIHH", b, 32)
        toc = 56 + toc_off
        keys = toc + toc_len
        vals = self.block - (40 if flags & BTNODE_ROOT else 0)
        if flags & BTNODE_FIXED:
            klen, vlen = fixed or (16, 16)
            entries = [(k, klen, v, vlen) for k, v in struct.iter_unpack("<HH", b[toc:toc + 4 * nkeys])]
        else:
            entries = list(struct.iter_unpack("<HHHH", b[toc:toc + 8 * nkeys]))
        if level:
            base = root if flags & BTNODE_HASHED else 0     # a sealed tree counts its nodes from the root
            for _k, _kl, v, _vl in entries:
                yield from self._walk(base + struct.unpack_from("<Q", b, vals - v)[0], omap, fixed, root)
        else:
            for k, kl, v, vl in entries:
                yield b[keys + k:keys + k + kl], (b"" if v == 0xFFFF else b[vals - v:vals - v + vl])

    def _records_of(self, oid: int, node: int | None = None, base: int | None = None) -> Iterator[tuple[bytes, bytes]]:
        """The file-system records of one object, without reading the rest of the tree."""
        node = self._root if node is None else node
        base = node if base is None else base
        b = self._node(self._map[node] if self._map is not None else node)
        flags, level, nkeys, toc_off, toc_len = struct.unpack_from("<HHIHH", b, 32)
        toc = 56 + toc_off
        keys, vals = toc + toc_len, self.block - (40 if flags & BTNODE_ROOT else 0)
        entries = list(struct.iter_unpack("<HHHH", b[toc:toc + 8 * nkeys]))
        ids = [struct.unpack_from("<Q", b, keys + k)[0] & 0x0FFFFFFFFFFFFFFF for k, _kl, _v, _vl in entries]
        for i, (k, kl, v, vl) in enumerate(entries):
            if not level:
                if ids[i] == oid:
                    yield b[keys + k:keys + k + kl], (b"" if v == 0xFFFF else b[vals - v:vals - v + vl])
            elif ids[i] <= oid and (i + 1 == nkeys or ids[i + 1] >= oid):
                child = struct.unpack_from("<Q", b, vals - v)[0]
                yield from self._records_of(oid, child + (base if flags & BTNODE_HASHED else 0), base)

    def file(self, path: str) -> ApfsFile:
        """One file by its path (no links on the way), found without reading the whole tree."""
        oid = ROOT_DIR_INO
        for part in (p for p in path.split("/") if p):
            for k, v in self._records_of(oid):
                if k[7] >> 4 == J_DIR_REC and k[12 if self._hashed_names else 10:-1] == part.encode():
                    oid, = struct.unpack_from("<Q", v)
                    break
            else:
                raise ApfsError(f"{self.image.path.name} has no /{path.strip('/')}")
        inode, attrs, spans = None, {}, {}
        for k, v in self._records_of(oid):
            kind = k[7] >> 4
            if kind == J_INODE:
                inode = self._inode(v)
            elif kind == J_XATTR:
                flags, n = struct.unpack_from("<HH", v)
                attrs[k[10:-1].decode("utf-8", "replace")] = (flags, v[4:4 + n])
        if inode is None or not stat.S_ISREG(inode[0]):
            raise ApfsError(f"{self.image.path.name}: /{path.strip('/')} is not a file")
        wanted = {inode[4]} | {struct.unpack_from("<Q", d)[0] for f, d in attrs.values() if f & 1}
        for sid in wanted:
            for k, v in self._records_of(sid):
                if k[7] >> 4 == J_FILE_EXTENT:
                    length, phys = struct.unpack_from("<QQ", v)
                    spans.setdefault(sid, []).append((struct.unpack_from("<Q", k, 8)[0], length & LEN_MASK, phys))
        if self._fext:
            for k, v in self._walk(self._fext, None, (16, 16)):
                sid, logical = struct.unpack_from("<QQ", k)
                if sid in wanted:
                    length, phys = struct.unpack_from("<QQ", v)
                    spans.setdefault(sid, []).append((logical, length & LEN_MASK, phys))
        return self._content(attrs, spans, inode[4], inode[5], inode[3])

    # ---- the tree

    def _content(self, attrs: dict[str, tuple[int, bytes]], extents: dict[int, list[tuple[int, int, int]]],
                 private: int, size: int, bsd_flags: int) -> ApfsFile:
        if not (bsd_flags & UF_COMPRESSED and "com.apple.decmpfs" in attrs):
            return ApfsFile(self, size, extents.get(private, []))
        head = self._xattr(attrs["com.apple.decmpfs"], extents)
        magic, ctype, full = struct.unpack_from("<4sIQ", head)
        fork = attrs.get("com.apple.ResourceFork")
        rsrc = None
        if fork is not None and not ctype & 1:
            if not fork[0] & 1:
                raise ApfsError("a resource fork inside an attribute is not supported")
            sid, n = struct.unpack_from("<QQ", fork[1])
            rsrc = ApfsFile(self, n, extents.get(sid, []))
        if magic != b"fpmc":
            raise ApfsError("a compressed file is damaged")
        self.stats[ctype] = self.stats.get(ctype, 0) + 1
        return ApfsFile(self, full, [], (head, rsrc))

    def read_tree(self) -> "mkapfs.Node":
        inodes: dict[int, tuple] = {}
        entries: dict[int, list[tuple[str, int]]] = {}
        extents: dict[int, list[tuple[int, int, int]]] = {}
        xattrs: dict[int, dict[str, tuple[int, bytes]]] = {}

        for k, v in self._walk(self._root, self._map):
            head, = struct.unpack_from("<Q", k)
            oid, kind = head & 0x0FFFFFFFFFFFFFFF, head >> 60
            if kind == J_DIR_REC:
                name = k[12:-1] if self._hashed_names else k[10:-1]
                entries.setdefault(oid, []).append(
                    (name.decode("utf-8", "surrogateescape"), struct.unpack_from("<Q", v)[0])
                )
            elif kind == J_INODE:
                inodes[oid] = self._inode(v)
            elif kind == J_XATTR:
                name = k[10:-1].decode("utf-8", "surrogateescape")
                flags, n = struct.unpack_from("<HH", v)
                xattrs.setdefault(oid, {})[name] = (flags, v[4:4 + n])
            elif kind == J_FILE_EXTENT:
                length, phys = struct.unpack_from("<QQ", v)
                extents.setdefault(oid, []).append((struct.unpack_from("<Q", k, 8)[0], length & LEN_MASK, phys))
        if self._fext:
            for k, v in self._walk(self._fext, None, (16, 16)):
                oid, logical = struct.unpack_from("<QQ", k)
                length, phys = struct.unpack_from("<QQ", v)
                extents.setdefault(oid, []).append((logical, length & LEN_MASK, phys))

        made: dict[int, mkapfs.Node] = {}

        def build(name: str, oid: int) -> "mkapfs.Node | None":
            info = inodes.get(oid)
            if info is None:
                raise ApfsError(f"{self.image.path.name}: {name!r} has no inode")
            mode, uid, gid, bsd_flags, private, size = info
            if stat.S_ISDIR(mode):
                node = mkapfs.Node(name, mode, uid=uid, gid=gid)
                for cname, coid in entries.get(oid, ()):
                    child = build(cname, coid)
                    if child is not None:
                        node.children[cname] = child
                return node
            if stat.S_ISLNK(mode):
                target = self._xattr(xattrs[oid]["com.apple.fs.symlink"], extents)
                return mkapfs.Node(name, mode, target=target.rstrip(b"\0"), uid=uid, gid=gid)
            if not stat.S_ISREG(mode):
                return None
            node = mkapfs.Node(name, mode, uid=uid, gid=gid)
            first = made.get(oid)
            if first is not None:
                node.hardlink_of = first
            else:
                made[oid] = node
                node.source = self._content(xattrs.get(oid, {}), extents, private, size, bsd_flags)
            return node

        root = build("", ROOT_DIR_INO)
        assert root is not None
        return root

    @staticmethod
    def _inode(v: bytes) -> tuple[int, int, int, int, int, int]:
        private, = struct.unpack_from("<Q", v, 8)
        bsd_flags, uid, gid, mode = struct.unpack_from("<IIIH", v, 68)
        size = 0
        if len(v) > 96:
            count, = struct.unpack_from("<H", v, 92)
            at = 96 + 4 * count
            for i in range(count):
                kind, _f, n = struct.unpack_from("<BBH", v, 96 + 4 * i)
                if kind == 8:                       # INO_EXT_TYPE_DSTREAM
                    size, = struct.unpack_from("<Q", v, at)
                at += (n + 7) & ~7
        return mode, uid, gid, bsd_flags, private, size

    def _xattr(self, attr: tuple[int, bytes], extents: dict[int, list[tuple[int, int, int]]]) -> bytes:
        flags, data = attr
        if flags & 1:                               # XATTR_DATA_STREAM
            sid, n = struct.unpack_from("<QQ", data)
            return ApfsFile(self, n, extents.get(sid, [])).read()
        return data

    # ---- compressed files

    def _unpack(self, data: bytes, n: int, kind: str) -> bytes:
        if kind == "raw":
            return data[:n]
        if kind == "zlib":
            return data[1:] if data[:1] and data[0] & 0x0F == 0x0F else zlib.decompress(data)
        if data[:1] == (b"\x06" if kind == "lzvn" else b"\xff"):     # stored as it is
            return data[1:]
        if self.decoder is None:
            raise ApfsError(f"{self.image.path.name} holds {kind.upper()} files, which need the namitool helper")
        return self.decoder(kind, data, n)

    def pieces(self, f: ApfsFile, first: int, last: int) -> Iterator[bytes]:
        """The 64 KiB pieces first..last-1 of a compressed file."""
        assert f.compressed is not None
        head, rsrc = f.compressed
        ctype, = struct.unpack_from("<I", head, 4)
        kind = KINDS.get(ctype)
        if kind is None:
            raise ApfsError(f"compression type {ctype} is not supported")
        if ctype & 1:                               # all of it in the attribute
            body = head[16:]
            data = body[1:] if kind == "raw" and len(body) == f.size + 1 else self._unpack(body, f.size, kind)
            if len(data) != f.size:
                raise ApfsError("a compressed file has the wrong size")
            yield data[first * PIECE:last * PIECE]
            return
        if rsrc is None:
            raise ApfsError("a compressed file has no resource fork")
        count = (f.size + PIECE - 1) // PIECE
        if kind == "zlib":
            base = struct.unpack(">I", rsrc.read(0, 4))[0] + 4
            table = rsrc.read(base, 4 + 8 * count)
            spans = [(base + o, n) for o, n in struct.iter_unpack("<II", table[4:])]
        else:
            offs = struct.unpack(f"<{count + 1}I", rsrc.read(0, 4 * (count + 1)))
            spans = [(offs[i], offs[i + 1] - offs[i]) for i in range(count)]
        for i in range(first, min(last, count)):
            want = min(PIECE, f.size - i * PIECE)
            data = self._unpack(rsrc.read(*spans[i]), want, kind)
            if len(data) != want:
                raise ApfsError("a piece of a compressed file has the wrong size")
            yield data


def read_volume(path: Path, decoder: Decoder | None = None) -> "mkapfs.Node":
    return ApfsVolume(path, decoder=decoder).read_tree()
