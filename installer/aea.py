"""Apple encrypted archives (`.dmg.aea`) and IM4P files, without the `ipsw` tool.

An IPSW's disk images are encrypted with a key that Apple hands out to anyone: the archive's own header
carries it wrapped (HPKE, RFC 9180: P-256, HKDF-SHA-256, AES-256-GCM) together with the address of the private
key that unwraps it, on Apple's public key server. `archive_key()` does that part here; decrypting the
gigabytes is `namitool aea`, which reads straight from inside the IPSW, so no encrypted copy is made.
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import json
import struct
import zipfile
from pathlib import Path
from typing import BinaryIO, Callable

from . import InstallerError, native, net

LogFn = Callable[[str], None]
KEY_HOSTS = ("apple.com", "cdn-apple.com")          # the server passes requests on to its CDN

# ---- P-256

_P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
_B = 0x5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B
_G = (0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296,
      0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5)
_Point = tuple[int, int]


def _add(p: _Point | None, q: _Point | None) -> _Point | None:
    if p is None or q is None:
        return p or q
    if p[0] == q[0]:
        if (p[1] + q[1]) % _P == 0:
            return None
        s = (3 * p[0] * p[0] - 3) * pow(2 * p[1], -1, _P) % _P
    else:
        s = (q[1] - p[1]) * pow(q[0] - p[0], -1, _P) % _P
    x = (s * s - p[0] - q[0]) % _P
    return x, (s * (p[0] - x) - p[1]) % _P


def _mul(k: int, p: _Point) -> _Point:
    r: _Point | None = None
    q: _Point | None = p
    while k:
        if k & 1:
            r = _add(r, q)
        q = _add(q, q)
        k >>= 1
    if r is None:
        raise InstallerError("The IPSW's key is damaged.")
    return r


def _point(raw: bytes) -> _Point:
    x, y = int.from_bytes(raw[1:33], "big"), int.from_bytes(raw[33:], "big")
    if len(raw) != 65 or raw[0] != 4 or (y * y - x * x * x + 3 * x - _B) % _P:
        raise InstallerError("The IPSW's key is damaged.")
    return x, y


# ---- AES-256-GCM, for the 48 bytes of one wrapped key

def _sbox() -> bytes:
    box, p, q = bytearray(256), 1, 1
    while True:
        p = p ^ (p << 1 & 0xFF) ^ (0x1B if p & 0x80 else 0)
        q ^= q << 1 & 0xFF
        q ^= q << 2 & 0xFF
        q ^= q << 4 & 0xFF
        if q & 0x80:
            q ^= 0x09
        rot = [(q << n | q >> 8 - n) & 0xFF for n in range(5)]
        box[p] = rot[0] ^ rot[1] ^ rot[2] ^ rot[3] ^ rot[4] ^ 0x63
        if p == 1:
            box[0] = 0x63
            return bytes(box)


_SBOX = _sbox()


def _aes256(key: bytes) -> Callable[[bytes], bytes]:
    w = [list(key[i:i + 4]) for i in range(0, 32, 4)]
    rcon = 1
    for i in range(8, 60):
        t = w[-1]
        if i % 8 == 0:
            t = [_SBOX[b] for b in t[1:] + t[:1]]
            t[0] ^= rcon
            rcon <<= 1
        elif i % 8 == 4:
            t = [_SBOX[b] for b in t]
        w.append([a ^ b for a, b in zip(w[i - 8], t)])
    rounds = [sum(w[4 * r:4 * r + 4], []) for r in range(15)]

    def twice(b: int) -> int:
        return (b << 1 ^ (0x1B if b & 0x80 else 0)) & 0xFF

    def block(data: bytes) -> bytes:
        s = [a ^ b for a, b in zip(data, rounds[0])]
        for r in range(1, 15):
            s = [_SBOX[s[(i + 4 * (i % 4)) % 16]] for i in range(16)]
            if r < 14:
                m = []
                for c in range(0, 16, 4):
                    a = s[c:c + 4]
                    x = a[0] ^ a[1] ^ a[2] ^ a[3]
                    m += [a[i] ^ x ^ twice(a[i] ^ a[(i + 1) % 4]) for i in range(4)]
                s = m
            s = [a ^ b for a, b in zip(s, rounds[r])]
        return bytes(s)

    return block


def _gcm_open(key: bytes, nonce: bytes, sealed: bytes) -> bytes:
    enc = _aes256(key)
    h = int.from_bytes(enc(bytes(16)), "big")

    def times_h(x: int) -> int:
        z, v = 0, h
        for i in range(127, -1, -1):
            if x >> i & 1:
                z ^= v
            v = v >> 1 ^ (0xE1 << 120 if v & 1 else 0)
        return z

    body, tag = sealed[:-16], sealed[-16:]
    y = 0
    for i in range(0, len(body), 16):
        y = times_h(y ^ int.from_bytes(body[i:i + 16].ljust(16, b"\0"), "big"))
    y = times_h(y ^ len(body) * 8)
    want = y ^ int.from_bytes(enc(nonce + b"\0\0\0\1"), "big")
    if not hmac.compare_digest(want.to_bytes(16, "big"), tag):
        raise InstallerError("Apple's key server gave a key that does not fit this IPSW.")
    pad = b"".join(enc(nonce + struct.pack(">I", 2 + i)) for i in range((len(body) + 15) // 16))
    return bytes(a ^ b for a, b in zip(body, pad))


# ---- HPKE, base mode, one message, no extra data

def _extract(salt: bytes, suite: bytes, label: bytes, ikm: bytes) -> bytes:
    return hmac.new(salt or bytes(32), b"HPKE-v1" + suite + label + ikm, hashlib.sha256).digest()


def _expand(prk: bytes, suite: bytes, label: bytes, info: bytes, n: int) -> bytes:
    full = struct.pack(">H", n) + b"HPKE-v1" + suite + label + info
    return hmac.new(prk, full + b"\1", hashlib.sha256).digest()[:n]


def hpke_open(private: int, enc: bytes, sealed: bytes) -> bytes:
    mine = _mul(private, _G)
    public = b"\4" + mine[0].to_bytes(32, "big") + mine[1].to_bytes(32, "big")
    dh = _mul(private, _point(enc))[0].to_bytes(32, "big")
    kem, suite = b"KEM\x00\x10", b"HPKE\x00\x10\x00\x01\x00\x02"
    shared = _expand(_extract(b"", kem, b"eae_prk", dh), kem, b"shared_secret", enc + public, 32)
    ctx = b"\0" + _extract(b"", suite, b"psk_id_hash", b"") + _extract(b"", suite, b"info_hash", b"")
    secret = _extract(shared, suite, b"secret", b"")
    return _gcm_open(_expand(secret, suite, b"key", ctx, 32), _expand(secret, suite, b"base_nonce", ctx, 12), sealed)


# ---- the archive

def _fields(f: BinaryIO, name: str) -> dict[str, bytes]:
    head = f.read(12)
    if head[:4] != b"AEA1":
        raise InstallerError(f"{name} is not an Apple encrypted archive.")
    auth = f.read(struct.unpack_from("<I", head, 8)[0])
    out: dict[str, bytes] = {}
    at = 0
    while at + 4 < len(auth):
        n, = struct.unpack_from("<I", auth, at)
        if n < 5:
            break
        key, _, value = auth[at + 4:at + n].partition(b"\0")
        out[key.decode("utf-8", "replace")] = value
        at += n
    return out


def _private_key(pem: bytes) -> int:
    der = base64.b64decode(b"".join(ln for ln in pem.splitlines() if not ln.startswith(b"-----")))
    at = der.find(b"\x02\x01\x01\x04\x20")              # ECPrivateKey: version 1, then the 32-byte key
    if at < 0:
        raise InstallerError("Apple's key server answered with something that is not a key.")
    return int.from_bytes(der[at + 5:at + 37], "big")


def archive_key(f: BinaryIO, name: str) -> bytes:
    fields = _fields(f, name)
    try:
        response = json.loads(fields["com.apple.wkms.fcs-response"])
        url = fields["com.apple.wkms.fcs-key-url"].decode("ascii")
        enc, wrapped = (base64.b64decode(response[k]) for k in ("enc-request", "wrapped-key"))
    except (KeyError, ValueError) as exc:
        raise InstallerError(f"{name} does not say where its key is.") from exc
    with net.open_url(url, KEY_HOSTS) as r:
        return hpke_open(_private_key(r.read(65536)), enc, wrapped)


def _member_offset(archive: Path, info: zipfile.ZipInfo) -> int:
    with open(archive, "rb") as f:
        f.seek(info.header_offset)
        head = f.read(30)
    if head[:4] != b"PK\3\4":
        raise InstallerError(f"{archive.name} is damaged.")
    return info.header_offset + 30 + sum(struct.unpack_from("<HH", head, 26))


def decrypt(src: Path, dst: Path, log: LogFn, member: zipfile.ZipInfo | None = None) -> Path:
    """Decrypt an archive, a file by itself or a stored member of an IPSW, to `dst`."""
    offset, length = (0, src.stat().st_size) if member is None else (_member_offset(src, member), member.file_size)
    name = src.name if member is None else member.filename
    with open(src, "rb") as f:
        f.seek(offset)
        key = archive_key(f, name)
    log(f"  decrypting {name} ({length // (1 << 20)} MiB) with Apple's published key...")
    part = dst.with_name(dst.name + ".part")
    last = [0]

    def progress(done: int, total: int) -> None:
        if done * 4 // total > last[0]:
            last[0] = done * 4 // total
            log(f"    {done * 100 // total}%")

    try:
        native.run(["aea", key.hex(), str(src), str(offset), str(length), str(part)], f"Cannot decrypt {name}", log, progress)
        part.replace(dst)
    finally:
        part.unlink(missing_ok=True)
    return dst


# ---- IM4P

def _der(data: bytes, at: int) -> tuple[int, int, int]:
    """(tag, start of the content, end of the content)"""
    tag, n = data[at], data[at + 1]
    at += 2
    if n & 0x80:
        k = n & 0x7F
        n = int.from_bytes(data[at:at + k], "big")
        at += k
    if at + n > len(data):
        raise IndexError
    return tag, at, at + n


def im4p_payload(data: bytes, name: str) -> bytes:
    """What an IM4P file holds, decompressed."""
    try:
        _tag, at, end = _der(data, 0)
        parts = []
        while at < end:
            tag, a, b = _der(data, at)
            parts.append((tag, data[a:b]))
            at = b
        if parts[0][1] != b"IM4P" or parts[3][0] != 4:
            raise ValueError
        payload = parts[3][1]
        if payload[:3] != b"bvx":
            return payload
        seq = parts[4][1]
        _t, _a, b = _der(seq, 0)
        _t, a, b = _der(seq, b)
        size = int.from_bytes(seq[a:b], "big")
    except (IndexError, ValueError) as exc:
        raise InstallerError(f"{name} is not an IM4P file this installer can read.") from exc
    with native.Decoder() as decode:
        return decode("lzfse", payload, size)
