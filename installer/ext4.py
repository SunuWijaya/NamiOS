"""Read-only ext4 in plain Python: enough to copy directories out of a phone's vendor.img.

Replaces e2fsprogs' `debugfs rdump`. Handles what Android images use: extent-mapped and block-mapped
files, 64-bit block numbers, hashed directories (their leaf blocks are ordinary ones), inline data.
"""

from __future__ import annotations

import shutil
import stat
import struct
from pathlib import Path, PurePosixPath
from typing import Iterator

from . import InstallerError

EXTENTS_FL, INLINE_DATA_FL = 0x80000, 0x10000000
INCOMPAT_64BIT = 0x80
ROOT_INO = 2


class _Inode:
    __slots__ = ("mode", "size", "flags", "block", "raw")

    def __init__(self, raw: bytes) -> None:
        self.raw = raw
        self.mode, = struct.unpack_from("<H", raw, 0)
        self.size = struct.unpack_from("<I", raw, 4)[0] | struct.unpack_from("<I", raw, 108)[0] << 32
        self.flags, = struct.unpack_from("<I", raw, 32)
        self.block = raw[40:100]


class Ext4Image:
    def __init__(self, path: Path) -> None:
        self.path = path
        self._f = open(path, "rb")
        sb = self._at(1024, 1024)
        if struct.unpack_from("<H", sb, 56)[0] != 0xEF53:
            self._f.close()
            raise InstallerError(f"{path.name} is not an ext4 image.")
        self.block = 1024 << struct.unpack_from("<I", sb, 24)[0]
        self.inodes_per_group, = struct.unpack_from("<I", sb, 40)
        self.inode_size, = struct.unpack_from("<H", sb, 88)
        incompat, = struct.unpack_from("<I", sb, 96)
        self._desc = struct.unpack_from("<H", sb, 254)[0] if incompat & INCOMPAT_64BIT else 32
        first, = struct.unpack_from("<I", sb, 20)
        self._gdt = (first + 1) * self.block

    def close(self) -> None:
        self._f.close()

    def __enter__(self) -> "Ext4Image":
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def _at(self, off: int, n: int) -> bytes:
        self._f.seek(off)
        out = self._f.read(n)
        if len(out) != n:
            raise InstallerError(f"{self.path.name} is cut short.")
        return out

    def _inode(self, ino: int) -> _Inode:
        group, index = divmod(ino - 1, self.inodes_per_group)
        d = self._at(self._gdt + group * self._desc, self._desc)
        table = struct.unpack_from("<I", d, 8)[0]
        if self._desc >= 64:
            table |= struct.unpack_from("<I", d, 40)[0] << 32
        return _Inode(self._at(table * self.block + index * self.inode_size, self.inode_size))

    def _extents(self, node: bytes, depth_left: int = 6) -> Iterator[tuple[int, int, int]]:
        magic, count, _max, depth = struct.unpack_from("<HHHH", node)
        if magic != 0xF30A or depth_left == 0:
            raise InstallerError(f"{self.path.name}: a damaged extent tree.")
        for i in range(count):
            e = node[12 + 12 * i:24 + 12 * i]
            if depth:
                _first, lo, hi = struct.unpack_from("<IIH", e)
                yield from self._extents(self._at((lo | hi << 32) * self.block, self.block), depth_left - 1)
            else:
                first, n, hi, lo = struct.unpack("<IHHI", e)
                yield first, n - 32768 if n > 32768 else n, 0 if n > 32768 else lo | hi << 32

    def _block_map(self, block: int, level: int) -> Iterator[int]:
        per = self.block // 4
        if not block:
            yield from (0 for _ in range(per ** level))
            return
        if not level:
            yield block
            return
        for b in struct.unpack(f"<{per}I", self._at(block * self.block, self.block)):
            yield from self._block_map(b, level - 1)

    def _runs(self, ino: _Inode) -> Iterator[tuple[int, int, int]]:
        """(offset in the file, length, offset in the image or -1 for zeros)"""
        if ino.flags & EXTENTS_FL:
            for first, n, phys in self._extents(ino.block):
                yield first * self.block, n * self.block, phys * self.block if phys else -1
            return
        ptrs = struct.unpack("<15I", ino.block)
        at = 0
        for b in (x for i, p in enumerate(ptrs) for x in self._block_map(p, max(0, i - 11))):
            if at >= ino.size:
                return
            yield at, self.block, b * self.block if b else -1
            at += self.block

    def _read(self, ino: _Inode) -> bytes:
        if ino.flags & INLINE_DATA_FL:
            out = ino.block[:ino.size]
            if ino.size > 60:
                extra, = struct.unpack_from("<H", ino.raw, 128)
                body = ino.raw[128 + extra:]
                entries = body[4:]                          # after the xattr magic: system.data comes first
                off, = struct.unpack_from("<H", entries, 2)
                out += entries[off:off + ino.size - 60]
            return out
        out = bytearray(ino.size)
        for off, n, src in self._runs(ino):
            n = min(n, ino.size - off)
            if n > 0 and src >= 0:
                out[off:off + n] = self._at(src, n)
        return bytes(out)

    def _entries(self, ino: _Inode) -> dict[str, int]:
        data = self._read(ino)
        step = self.block
        out: dict[str, int] = {}
        if ino.flags & INLINE_DATA_FL:
            data, step = data[4:], len(data)
        for base in range(0, len(data), step):
            at = base
            while at + 8 <= min(base + step, len(data)):
                child, rec, nlen = struct.unpack_from("<IHB", data, at)
                if rec < 8:
                    break
                name = data[at + 8:at + 8 + nlen]
                if child and name not in (b".", b"..", b""):
                    out[name.decode("utf-8", "surrogateescape")] = child
                at += rec
        return out

    def _find(self, path: str, links: int = 8) -> tuple[_Inode, PurePosixPath] | None:
        """The inode at a path, following links inside the image."""
        at, real = self._inode(ROOT_INO), PurePosixPath("/")
        parts = [p for p in path.split("/") if p]
        for i, part in enumerate(parts):
            if part == ".." or not stat.S_ISDIR(at.mode):
                return None
            child = self._entries(at).get(part)
            if child is None:
                return None
            at = self._inode(child)
            if stat.S_ISLNK(at.mode):
                if not links:
                    return None
                target = PurePosixPath(self._link(at))
                for root in ("/vendor",):                   # the image is mounted there on the phone
                    if target.is_relative_to(root):
                        target = PurePosixPath("/") / target.relative_to(root)
                joined = [p for p in (real / target).joinpath(*parts[i + 1:]).parts if p != "/"]
                flat: list[str] = []
                for p in joined:
                    if p == "..":
                        flat = flat[:-1]
                    else:
                        flat.append(p)
                return self._find("/".join(flat), links - 1)
            real = real / part
        return at, real

    def _link(self, ino: _Inode) -> str:
        raw = ino.block[:ino.size] if ino.size < 60 else self._read(ino)
        return raw.decode("utf-8", "surrogateescape")

    def extract(self, src: str, dst: Path) -> int:
        """Copy a directory tree to `dst`; the number of files. A link becomes a copy of what it points to."""
        hit = self._find(src)
        if hit is None or not stat.S_ISDIR(hit[0].mode):
            return 0
        if dst.exists():
            shutil.rmtree(dst)
        return self._extract(hit[0], str(hit[1]), dst, 0)

    def _extract(self, ino: _Inode, path: str, dst: Path, depth: int) -> int:
        if depth > 32:
            raise InstallerError(f"{self.path.name}: a directory loop at {path}.")
        dst.mkdir(parents=True, exist_ok=True)
        count = 0
        for name, child in self._entries(ino).items():
            node, where = self._inode(child), f"{path.rstrip('/')}/{name}"
            if "/" in name or "\\" in name or name in (".", ".."):
                continue
            if stat.S_ISLNK(node.mode):
                hit = self._find(where)
                if hit is None or not stat.S_ISREG(hit[0].mode):
                    continue
                node = hit[0]
            if stat.S_ISDIR(node.mode):
                count += self._extract(node, where, dst / name, depth + 1)
            elif stat.S_ISREG(node.mode):
                (dst / name).write_bytes(self._read(node))
                count += 1
        return count
