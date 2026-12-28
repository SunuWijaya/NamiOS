"""Read an Android boot image that holds NamiOS, and write it back with other kexts.

    boot.img  = boot shim ("kernel") + payload ("ramdisk") + AVB hash footer
    payload   = kernel segments + linked kexts (NAMIKEXT) + device tree (tools/mkpayload.py)

The device tree in there was made from the user's own iPhone firmware and holds the phone's GPU firmware, so it
can only come from this image, not from a download. Changing kexts keeps it, the kernel and the boot
arguments as they are: only the linked kexts, their address in the device tree and the sizes change.
"""

from __future__ import annotations

import hashlib
import importlib
import os
import struct
import sys
import tempfile
import uuid
from dataclasses import dataclass, field
from pathlib import Path

from . import InstallerError, REPO_ROOT
from .tools import run_tool

if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import mkpayload  # noqa: E402

AVBTOOL = "tools/agent/vendor/avb/avbtool.py"
PAGE = mkpayload.PAGE
DRIVER_SENTINELS = (
    "_sweet_gpu_startup", "_sweet_wlan_startup", "_redwood_adsp_startup",
    "_sweet_usb_startup", "_sweet_bt_autostart", "_sweet_nfc_startup",
)
KEXT_LOADER = "_nami_kext_early_init"


@dataclass
class Payload:
    magic: bytes
    end_magic: bytes
    head: bytes                                         # everything before the segment table
    segments: list[tuple[int, int, bytes]]              # (address, size in memory, data)
    adt: bytes

    @classmethod
    def parse(cls, raw: bytes) -> "Payload":
        """The payload, or None's worth of InstallerError if these bytes hold none."""
        pairs = dict(mkpayload.PAYLOAD_MAGICS.values())
        magic = raw[:8]
        if magic not in pairs:
            raise InstallerError("This boot image does not contain NamiOS.")
        version, count = struct.unpack_from("<II", raw, 8)
        adt_off, adt_size = struct.unpack_from("<QQ", raw, 0x20)
        if version != 1 or not 0 < count < 64 or adt_off + adt_size > len(raw):
            raise InstallerError("The NamiOS payload in this boot image is damaged or of an unknown version.")
        segments = []
        for i in range(count):
            va, vmsize, off, size = struct.unpack_from("<4Q", raw, mkpayload.SEG_TABLE + 32 * i)
            if off + size > len(raw):
                raise InstallerError("The NamiOS payload in this boot image is cut short.")
            segments.append((va, vmsize, raw[off:off + size]))
        return cls(magic, pairs[magic], raw[:mkpayload.SEG_TABLE], segments, raw[adt_off:adt_off + adt_size])

    def build(self) -> bytes:
        out = bytearray(mkpayload.SEG_TABLE + 32 * len(self.segments))
        out[:mkpayload.SEG_TABLE] = self.head
        for i, (va, vmsize, data) in enumerate(self.segments):
            struct.pack_into("<4Q", out, mkpayload.SEG_TABLE + 32 * i, va, vmsize, len(out), len(data))
            out += data
            out += bytes(-len(out) & 0xF)
        adt_off = len(out)
        out += self.adt
        out += bytes(-len(out) & 0xF)
        out += struct.pack("<8sQ", self.end_magic, len(out) + 16)
        end = max(va + size for va, size, _d in self.segments)
        struct.pack_into("<I", out, 0xC, len(self.segments))
        struct.pack_into("<3Q", out, 0x20, adt_off, len(self.adt), (end + PAGE - 1) & ~(PAGE - 1))
        return bytes(out)

    @property
    def cmdline(self) -> str:
        return self.head[mkpayload.CMDLINE:mkpayload.RAMLOG].split(b"\0", 1)[0].decode("utf-8", "replace")


def _linker():
    return mkpayload._load_kext_linker()


@dataclass
class BootImage:
    path: Path
    raw: bytes
    header_version: int
    page: int
    kernel_size: int
    ramdisk_off: int
    ramdisk_size: int
    payload: Payload
    avb: dict[str, object] | None
    kext_index: int | None = None                       # its place among the payload's segments
    manifest: dict = field(default_factory=dict)
    _symbols: tuple[dict[str, int], int | None] | None = None

    @classmethod
    def open(cls, path: Path) -> "BootImage":
        if not path.is_file() or path.stat().st_size > 512 << 20:
            raise InstallerError(f"{path} is not a boot image.")
        raw = path.read_bytes()
        if raw[:8] != b"ANDROID!":
            raise InstallerError(f"{path.name} is not an Android boot image.")
        version, = struct.unpack_from("<I", raw, 40)
        if version in (3, 4):
            kernel, ramdisk = struct.unpack_from("<II", raw, 8)
            page = 4096
        elif version <= 2:
            kernel, _ka, ramdisk = struct.unpack_from("<III", raw, 8)
            page, = struct.unpack_from("<I", raw, 36)
        else:
            raise InstallerError(f"{path.name}: boot image version {version} is not supported.")
        if page not in (2048, 4096, 8192, 16384):
            raise InstallerError(f"{path.name} is damaged.")
        off = page + (kernel + page - 1) // page * page
        body = raw[off:off + ramdisk]
        if len(body) != ramdisk or not ramdisk:
            raise InstallerError(f"{path.name} has no NamiOS payload in it (is it a phone with init_boot or vendor_boot?).")
        out = cls(path, raw, version, page, kernel, off, ramdisk, Payload.parse(body), _avb_info(raw))
        nkl = _linker()
        for i, (va, _size, data) in enumerate(out.payload.segments):
            if data[:8] == nkl.NAMI_KEXT_MAGIC:
                try:
                    out.manifest = nkl.verify_manifest(data, va)
                except nkl.KextLinkError as exc:
                    raise InstallerError(f"{path.name}: {exc}") from exc
                out.kext_index = i
        return out

    # ---- what is in it

    @property
    def kernel_segments(self) -> list[tuple[int, int, bytes]]:
        cut = self.kext_index if self.kext_index is not None else len(self.payload.segments)
        return self.payload.segments[:cut]

    def kernel_macho(self) -> bytes:
        """The kernel put back as a file, for its symbols (its pointers are resolved already)."""
        head = self.payload.segments[0][2]
        spots = {}
        at = 32
        for _ in range(struct.unpack_from("<I", head, 16)[0]):
            cmd, size = struct.unpack_from("<II", head, at)
            if cmd == mkpayload.LC_SEGMENT_64:
                va, _vs, off, _fs = struct.unpack_from("<4Q", head, at + 24)
                spots[va] = off
            at += size
        out = bytearray()
        for va, _size, data in self.kernel_segments:
            if data:
                out[len(out):] = bytes(max(0, spots[va] + len(data) - len(out)))
                out[spots[va]:spots[va] + len(data)] = data
        return bytes(out)

    @property
    def kernel_uuid(self) -> str:
        head = self.payload.segments[0][2]
        at = 32
        for _ in range(struct.unpack_from("<I", head, 16)[0]):
            cmd, size = struct.unpack_from("<II", head, at)
            if cmd == 0x1B:
                return str(uuid.UUID(bytes=head[at + 8:at + 24])).upper()
            at += size
        return ""

    def symbols(self) -> tuple[dict[str, int], int | None]:
        if self._symbols is None:
            nkl = _linker()
            with tempfile.TemporaryDirectory(prefix="nami-kernel-") as td:
                kernel = Path(td) / "kernel"
                kernel.write_bytes(self.kernel_macho())
                try:
                    self._symbols = nkl.extract_kernel_symbols(kernel)
                except (nkl.KextLinkError, struct.error) as exc:
                    raise InstallerError(f"Cannot read the kernel in {self.path.name}: {exc}") from exc
        return self._symbols

    @property
    def abi(self) -> int | None:
        return self.symbols()[1]

    @property
    def drivers_built_in(self) -> bool:
        """An all-in-one kernel, or one from before kexts: nothing in it can be swapped."""
        syms, _abi = self.symbols()
        return KEXT_LOADER not in syms or any(s in syms for s in DRIVER_SENTINELS)

    @property
    def device(self) -> str:
        """The phone's codename, from the device tree's /chosen/nami-board."""
        adt = importlib.import_module("adt")
        try:
            root, _ = adt.parse(self.payload.adt)
        except Exception as exc:
            raise InstallerError(f"The device tree in {self.path.name} is damaged.") from exc
        chosen = next((c for c in root.children if c.name == "chosen"), None)
        board = next((c for c in chosen.children if c.name == "nami-board"), None) if chosen else None
        raw = board.prop("codename") if board else None
        return raw.split(b"\0", 1)[0].decode("utf-8", "replace") if raw else ""

    @property
    def kexts(self) -> list[dict[str, object]]:
        return [
            {"name": e["name"], "version": e["version"], "abi": e["kpi_abi_version"], "flags": e["flags"],
             "bytes": e["text_rx"][1] + e["data_const_ro"][1] + e["data_rw"][1]}
            for e in self.manifest.get("entries", [])
        ]

    def kext_parts(self) -> list[dict[str, bytes]]:
        """What each linked kext holds, in the order of `kexts`: code and constants (rx), read-only data (ro), data (rw)."""
        if self.kext_index is None:
            return []
        base, _size, blob = self.payload.segments[self.kext_index]
        ranges = {"rx": "text_rx", "ro": "data_const_ro", "rw": "data_rw"}
        return [{k: blob[max(0, e[r][0] - base):][:e[r][1]].ljust(e[r][1], b"\0") if e[r][1] else b"" for k, r in ranges.items()}
                for e in self.manifest["entries"]]

    # ---- a new one

    def link(self, kexts: list[Path], exports: Path | None = None) -> tuple[bytes, dict]:
        """Link kext files against this image's kernel; InstallerError says which one does not fit and why."""
        nkl = _linker()
        syms, abi = self.symbols()
        end = max(va + size for va, size, _d in self.kernel_segments)
        try:
            return nkl.prelink_kexts(
                self.path, [str(k) for k in kexts], base_va=(end + PAGE - 1) & ~(PAGE - 1),
                exports_dir=exports or REPO_ROOT / "xnu" / "src" / "config", kernel_syms=syms, expected_abi=abi,
            )
        except nkl.KextLinkError as exc:
            raise InstallerError(str(exc)) from exc

    def with_kexts(self, kexts: list[Path], out: Path, exports: Path | None = None) -> dict:
        """Write a copy of the image whose kexts are exactly `kexts`; the linker's account of them."""
        if self.kext_index is not None and self.kext_index != len(self.payload.segments) - 1:
            raise InstallerError(f"{self.path.name} has a RAM disk after its kexts; the installer cannot change it.")
        if self.drivers_built_in:
            raise InstallerError(f"The kernel in {self.path.name} has its drivers built in. Build a new system to use kexts.")
        segments, adt = list(self.kernel_segments), self.payload.adt
        info: dict = {"kexts": [], "manifest_crc32": "0x0"}
        if kexts:
            blob, info = self.link(kexts, exports)
            va = int(info["region_vmaddr"], 16)
            virt_base, phys_base = (struct.unpack_from("<Q", self.payload.head, o)[0] for o in (0x10, 0x38))
            segments.append((va, len(blob), blob))
            adt = mkpayload.add_kexts_to_adt(adt, va - virt_base + phys_base, len(blob))
        elif self.kext_index is not None:
            adt = _without_kexts(adt)
        new = Payload(self.payload.magic, self.payload.end_magic, self.payload.head, segments, adt)
        self._write(new.build(), out)
        return info

    def _write(self, payload: bytes, out: Path) -> None:
        def pad(b: bytes) -> bytes:
            return b + bytes(-len(b) % self.page)

        head = bytearray(self.raw[:self.page])
        struct.pack_into("<I", head, 12 if self.header_version >= 3 else 16, len(payload))
        kernel = self.raw[self.page:self.page + self.kernel_size]
        body = pad(kernel) + pad(payload)
        # what follows the payload stays: v4's signature; v0-v2's second stage, recovery DTBO and device tree
        at = self.ramdisk_off + (self.ramdisk_size + self.page - 1) // self.page * self.page
        if self.header_version >= 3:
            sizes = [struct.unpack_from("<I", head, 1580)[0]] if self.header_version == 4 else []
        else:
            sizes = [struct.unpack_from("<I", head, 24)[0]]
            sizes += [struct.unpack_from("<I", head, 1632)[0]] if self.header_version >= 1 else []
            sizes += [struct.unpack_from("<I", head, 1648)[0]] if self.header_version >= 2 else []
        rest = []
        for n in sizes:
            rest.append(self.raw[at:at + n])
            body += pad(rest[-1])
            at += (n + self.page - 1) // self.page * self.page
        if self.header_version <= 2:                    # the image's id is a hash of its parts
            sha = hashlib.sha1()
            for part in (kernel, payload, *rest):
                sha.update(part + struct.pack("<I", len(part)))
            struct.pack_into("32s", head, 576, sha.digest())
        out.parent.mkdir(parents=True, exist_ok=True)
        part = out.with_name(out.name + ".part")
        try:
            part.write_bytes(bytes(head) + body)
            if self.avb:
                size = max(len(self.raw), (part.stat().st_size + 65536 + 0x100000 - 1) // 0x100000 * 0x100000)
                run_tool(AVBTOOL, [
                    "add_hash_footer", "--image", part, "--partition_size", size, "--partition_name", self.avb["partition"],
                    "--salt", self.avb["salt"], "--hash_algorithm", "sha256",
                ])
            os.replace(part, out)
        finally:
            part.unlink(missing_ok=True)


def _without_kexts(adt_blob: bytes) -> bytes:
    adt = importlib.import_module("adt")
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == "chosen")
    memory = next(c for c in chosen.children if c.name == "memory-map")
    memory.props = [p for p in memory.props if p[0] != "NamiKexts"]
    return adt.serialize(root)


def _avb_info(raw: bytes) -> dict[str, object] | None:
    """Partition name and salt from an image's AVB hash footer."""
    foot = raw[-64:]
    if foot[:4] != b"AVBf":
        return None
    _image, off, size = struct.unpack_from(">QQQ", foot, 12)
    meta = raw[off:off + size]
    if meta[:4] != b"AVB0":
        return None
    auth, = struct.unpack_from(">Q", meta, 12)
    first, length = struct.unpack_from(">QQ", meta, 96)
    at = 256 + auth + first
    end = at + length
    while at + 16 <= end:
        tag, n = struct.unpack_from(">QQ", meta, at)
        if tag == 2:                                    # hash descriptor
            name_len, salt_len = struct.unpack_from(">II", meta, at + 16 + 8 + 32)
            data = at + 16 + 116
            return {"partition": meta[data:data + name_len].decode(),
                    "salt": meta[data + name_len:data + name_len + salt_len].hex()}
        at += 16 + n
    return None
