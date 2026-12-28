"""Ad-hoc code signature for a dylib without one, as `ldid -Cadhoc -S` makes it.

iOS will not map a library's pages unless a signature lists their hashes; an ad-hoc one has the hashes and no
certificate: one CodeDirectory (SHA-256, 4 KiB pages) and an empty requirement set.
"""

from __future__ import annotations

import hashlib
import struct

from . import InstallerError

PAGE = 4096
LC_SEGMENT_64, LC_CODE_SIGNATURE = 0x19, 0x1D


def _directory(code: bytes, ident: bytes, text: tuple[int, int], reqs: bytes) -> bytes:
    size, kind = 32, 2                                          # SHA-256
    slots = [hashlib.sha256(code[i:i + PAGE]).digest() for i in range(0, len(code), PAGE)]
    special = [hashlib.sha256(reqs).digest(), bytes(size)]                # slot -2: requirements, -1: Info.plist (none)
    ident_at = 88
    hashes_at = ident_at + len(ident) + 1 + len(special) * size
    body = ident + b"\0" + b"".join(special) + b"".join(slots)
    head = struct.pack(
        ">9I4B4I4Q", 0xFADE0C02, 88 + len(body), 0x20400, 0x2, hashes_at, ident_at, len(special), len(slots), len(code),
        size, kind, 0, 12, 0, 0, 0, 0, 0, text[0], text[1], 0,      # spare, scatter, team, spare, long limit, __TEXT, flags
    )
    return head + body


def _super(items: list[tuple[int, bytes]], magic: int) -> bytes:
    at = 12 + 8 * len(items)
    index, body = b"", b""
    for slot, blob in items:
        index += struct.pack(">II", slot, at + len(body))
        body += blob
    return struct.pack(">III", magic, at + len(body), len(items)) + index + body


def sign(macho: bytes, ident: str) -> bytes:
    """The thin 64-bit Mach-O with an ad-hoc signature at its end."""
    data = bytearray(macho)
    if data[:4] != b"\xcf\xfa\xed\xfe":
        raise InstallerError(f"{ident}: not a 64-bit Mach-O.")
    ncmds, cmdsize = struct.unpack_from("<II", data, 16)
    at, linkedit, text, first = 32, None, (0, 0), len(data)
    for _ in range(ncmds):
        cmd, n = struct.unpack_from("<II", data, at)
        if cmd == LC_CODE_SIGNATURE:
            raise InstallerError(f"{ident} is signed already.")
        if cmd == LC_SEGMENT_64:
            name = bytes(data[at + 8:at + 24]).rstrip(b"\0")
            _va, vmsize, off, _size = struct.unpack_from("<4Q", data, at + 24)
            nsects, = struct.unpack_from("<I", data, at + 64)
            for i in range(nsects):
                s, = struct.unpack_from("<I", data, at + 72 + 80 * i + 48)
                first = min(first, s or first)
            if name == b"__LINKEDIT":
                linkedit = (at, off)
            elif name == b"__TEXT":
                text = (off, vmsize)
        at += n
    if linkedit is None or at + 16 > first:
        raise InstallerError(f"{ident}: no room for a signature.")
    data += bytes(-len(data) % 16)
    limit = len(data)
    pages = (limit + PAGE - 1) // PAGE
    room = (1024 + len(ident) + (pages + 2) * 32 + 15) & ~15
    struct.pack_into("<4I", data, at, LC_CODE_SIGNATURE, 16, limit, room)
    struct.pack_into("<II", data, 16, ncmds + 1, cmdsize + 16)
    seg, off = linkedit
    size = limit + room - off
    struct.pack_into("<Q", data, seg + 48, size)
    struct.pack_into("<Q", data, seg + 32, (size + 0x3FFF) & ~0x3FFF)
    code, name = bytes(data), ident.encode()
    reqs = struct.pack(">III", 0xFADE0C01, 12, 0)
    blob = _super([
        (0, _directory(code, name, text, reqs)),
        (2, reqs),
    ], 0xFADE0CC0)
    if len(blob) > room:
        raise InstallerError(f"{ident}: the signature does not fit.")
    return code + blob.ljust(room, b"\0")
