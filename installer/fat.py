"""Read-only FAT12/16/32 with long file names: enough to copy files out of a phone's modem partition.

Replaces mtools' `mcopy`.
"""

from __future__ import annotations

import struct
from pathlib import Path
from typing import Iterator

from . import InstallerError


class FatImage:
    def __init__(self, path: Path) -> None:
        self.path = path
        self._f = open(path, "rb")
        b = self._at(0, 512)
        sector, per, reserved, fats, roots, total16 = struct.unpack_from("<HBHBHH", b, 11)
        fat16, = struct.unpack_from("<H", b, 22)
        total32, fat32 = struct.unpack_from("<II", b, 32)
        if b[510:512] != b"\x55\xaa" or sector not in (512, 1024, 2048, 4096) or not per or not fats:
            self._f.close()
            raise InstallerError(f"{path.name} is not a FAT image.")
        fat_len = (fat16 or fat32) * sector
        self._cluster = per * sector
        self._root_off = reserved * sector + fats * fat_len
        self._root_len = roots * 32
        root_sectors = (self._root_len + sector - 1) // sector
        self._data = self._root_off + root_sectors * sector
        clusters = ((total16 or total32) * sector - self._data) // self._cluster
        self.bits = 12 if clusters < 4085 else 16 if clusters < 65525 else 32
        self._fat = self._at(reserved * sector, fat_len)
        self._root_cluster = struct.unpack_from("<I", b, 44)[0] if self.bits == 32 else 0
        self._count = clusters

    def close(self) -> None:
        self._f.close()

    def __enter__(self) -> "FatImage":
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def _at(self, off: int, n: int) -> bytes:
        self._f.seek(off)
        return self._f.read(n)

    def _next(self, c: int) -> int:
        if self.bits == 32:
            return struct.unpack_from("<I", self._fat, 4 * c)[0] & 0x0FFFFFFF
        if self.bits == 16:
            return struct.unpack_from("<H", self._fat, 2 * c)[0]
        v, = struct.unpack_from("<H", self._fat, c * 3 // 2)
        return v >> 4 if c & 1 else v & 0xFFF

    def _chain(self, c: int) -> bytes:
        out, seen = [], 0
        while 2 <= c < self._count + 2:
            out.append(self._at(self._data + (c - 2) * self._cluster, self._cluster))
            c = self._next(c)
            seen += 1
            if seen > self._count:
                raise InstallerError(f"{self.path.name}: a damaged file table.")
        return b"".join(out)

    def _entries(self, raw: bytes) -> Iterator[tuple[str, bool, int, int]]:
        """(name, is it a directory, first cluster, size)"""
        long: dict[int, bytes] = {}
        for at in range(0, len(raw) - 31, 32):
            e = raw[at:at + 32]
            if e[0] == 0:
                return
            if e[0] == 0xE5:
                long = {}
                continue
            if e[11] & 0x3F == 0x0F:
                long[e[0] & 0x1F] = e[1:11] + e[14:26] + e[28:32]
                continue
            if e[11] & 0x08:                                # the volume's label
                long = {}
                continue
            if long:
                name = b"".join(long[k] for k in sorted(long)).decode("utf-16-le", "replace").split("\0", 1)[0]
            else:
                base, ext = e[:8].decode("cp437").rstrip(), e[8:11].decode("cp437").rstrip()
                base = base.lower() if e[12] & 0x08 else base
                ext = ext.lower() if e[12] & 0x10 else ext
                name = f"{base}.{ext}" if ext else base
            long = {}
            hi, = struct.unpack_from("<H", e, 20)
            lo, size = struct.unpack_from("<HI", e, 26)
            if name not in (".", ".."):
                yield name, bool(e[11] & 0x10), (hi << 16 if self.bits == 32 else 0) | lo, size

    def _dir(self, path: str) -> bytes | None:
        raw = self._chain(self._root_cluster) if self.bits == 32 else self._at(self._root_off, self._root_len)
        for part in (p for p in path.split("/") if p):
            for name, is_dir, first, _size in self._entries(raw):
                if is_dir and name.lower() == part.lower():
                    raw = self._chain(first)
                    break
            else:
                return None
        return raw

    def files(self, path: str) -> dict[str, tuple[int, int]]:
        """The files directly in a directory: name -> (first cluster, size). Empty if there is no such directory."""
        raw = self._dir(path)
        return {} if raw is None else {n: (c, s) for n, d, c, s in self._entries(raw) if not d}

    def read(self, entry: tuple[int, int]) -> bytes:
        first, size = entry
        return self._chain(first)[:size]
