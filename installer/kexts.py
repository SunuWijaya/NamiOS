"""The kext manager: which kexts a NamiOS boot image holds, and the same image with others.

Kexts are linked onto the kernel inside the boot image, so changing one means linking all of them again, from their
`.kext` files. Those come from the build that made the image, a release's kext pack or the user. Most have the
same version number in every release, so a file only counts as the one in an image if its content is the same (`_same`).
"""

from __future__ import annotations

import datetime
import hashlib
import os
import re
import shutil
import tempfile
import tomllib
import zlib
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path
from typing import Any, Callable, Iterable

from . import InstallerError, REPO_ROOT
from .bootimg import BootImage, _linker
from .catalog import load_device_profile
from .phone import PhoneSystem

LogFn = Callable[[str], None]
MAX_KEXT = 32 << 20


@dataclass(frozen=True)
class KextFile:
    id: str                 # its SHA-256
    path: Path
    name: str
    version: str
    abi: int
    size: int

    def to_dict(self) -> dict[str, Any]:
        return {"id": self.id, "name": self.name, "version": self.version, "abi": self.abi, "size": self.size,
                "path": str(self.path)}


@lru_cache(maxsize=512)
def _read(path: Path, _mtime: int, size: int) -> KextFile:
    nkl = _linker()
    if size > MAX_KEXT:
        raise InstallerError(f"{path.name} is not a kext.")
    raw = path.read_bytes()
    try:
        meta = nkl.read_kext_meta(raw)
    except nkl.KextLinkError as exc:
        raise InstallerError(f"{path.name} is not a NamiOS kext ({str(exc).removeprefix('<memory>: ')}).") from exc
    return KextFile(hashlib.sha256(raw).hexdigest(), path, meta["name"], meta["version"], meta["kpi_abi_version"], len(raw))


def read_kext(path: Path) -> KextFile:
    st = path.stat()
    return _read(path, st.st_mtime_ns, st.st_size)


def _same(file: KextFile, linked: dict[str, bytes]) -> bool:
    """Whether the kext `linked` in an image was made from this file: all of it is the same, except where the linker put addresses."""
    nkl = _linker()
    kext = nkl.parse_kext(file.path)
    nkl._prepare_layout(kext)                           # where the linker puts each section
    for sec in kext.sections:
        if not sec.bucket or not sec.data:
            continue
        mine, there = bytearray(sec.data), bytearray(linked[sec.bucket][sec.bucket_off:][:len(sec.data)])
        for at, _sym, _pcrel, length, _ext, _type in sec.relocs:
            for part in (mine, there):
                part[at:at + (1 << length)] = bytes(len(part[at:at + (1 << length)]))
        if mine != there:
            return False
    return True


class KextManager:
    def __init__(self, folder: Path, output_dir: Path, repo_root: Path = REPO_ROOT) -> None:
        self.folder = folder                            # files the user added or downloaded
        self.output_dir = output_dir
        self.repo_root = repo_root
        self._opened: dict[tuple[str, int, int], BootImage] = {}

    # ---- kext files

    def about(self) -> dict[str, dict[str, Any]]:
        """What each NamiOS kext is, from kexts/**/kext.toml."""
        out = {}
        for path in sorted((self.repo_root / "kexts").rglob("kext.toml")):
            k = tomllib.loads(path.read_text(encoding="utf-8"))["kext"]
            out[k["name"]] = {"description": k["description"], "kind": k["category"].split("/")[0], "depends": k.get("depends", [])}
        return out

    def files(self) -> list[KextFile]:
        """Every kext file at hand, newest first, each content once."""
        found: dict[str, KextFile] = {}
        paths = [p for d in (self.folder, self.output_dir / "kexts") if d.is_dir() for p in d.rglob("*.kext") if p.is_file()]
        for p in sorted(paths, key=lambda p: p.stat().st_mtime, reverse=True):
            try:
                k = read_kext(p)
            except (InstallerError, OSError):
                continue
            found.setdefault(k.id, k)
        return list(found.values())

    def add(self, paths: Iterable[Path]) -> list[KextFile]:
        """Copy kexts into the installer's folder: `.kext` files, folders of them, or packs from a release."""
        from .builder import _is_kext_archive, _unpack_kext_archive

        out = []
        with tempfile.TemporaryDirectory(prefix="nami-kexts-") as td:
            for n, p in enumerate(paths):
                if not p.exists():
                    raise InstallerError(f"{p} does not exist.")
                if _is_kext_archive(p):
                    files = _unpack_kext_archive(p, Path(td) / str(n))
                else:
                    files = sorted(p.rglob("*.kext")) if p.is_dir() else [p]
                if not files:
                    raise InstallerError(f"There are no kexts in {p.name}.")
                out += [self._keep(read_kext(f)) for f in files]
        return out

    def _keep(self, k: KextFile) -> KextFile:
        self.folder.mkdir(parents=True, exist_ok=True)
        dst = self.folder / f"{re.sub(r'[^A-Za-z0-9._-]', '_', k.name)}-{k.id[:12]}.kext"
        if not dst.is_file():
            shutil.copyfile(k.path, dst)
        else:
            os.utime(dst)                               # the newest again
        return read_kext(dst)

    # ---- boot images

    def images(self) -> list[Path]:
        """NamiOS boot images in the output folder, newest first."""
        found = [p for p in self.output_dir.glob("*.img") if p.is_file() and p.stat().st_size <= 512 << 20]
        out = []
        for p in sorted(found, key=lambda p: p.stat().st_mtime, reverse=True):
            try:
                self.open(p)
            except InstallerError:
                continue
            out.append(p)
        return out

    def open(self, path: Path) -> BootImage:
        path = path.expanduser().resolve()
        if not path.is_file():
            raise InstallerError(f"{path} does not exist.")
        st = path.stat()
        key = (str(path), st.st_mtime_ns, st.st_size)
        if key not in self._opened:
            while len(self._opened) >= 4:               # each holds a whole image
                self._opened.pop(next(iter(self._opened)))
            self._opened[key] = BootImage.open(path)
        return self._opened[key]

    def describe(self, path: Path) -> dict[str, Any]:
        """What the kext manager shows about an image."""
        img = self.open(path)
        built_in = img.drivers_built_in
        files = self.files()
        kexts = []
        for k, parts in zip(img.kexts, img.kext_parts()):
            mine = next((f for f in files if f.name == k["name"] and f.version == k["version"] and _same(f, parts)), None)
            kexts.append({**k, "file": mine.id if mine else None})
        why = ""
        if built_in:
            why = ("The drivers are part of the kernel in this image, as in all NamiOS builds before kexts. "
                   "Build a new system to be able to change them.")
        return {
            "path": str(img.path), "name": img.path.name, "device": img.device, "kernel_uuid": img.kernel_uuid,
            "abi": img.abi, "crc": img.manifest.get("manifest_crc32"), "can_change": not built_in, "why_not": why, "kexts": kexts,
        }

    def find(self, there: PhoneSystem) -> Path | None:
        """The image in the output folder that a phone runs."""
        for p in self.images():
            img = self.open(p)
            if img.kernel_uuid != there.kernel.get("uuid", "").upper() or img.manifest.get("manifest_crc32") != there.crc:
                continue
            # The manifest's checksum covers names and addresses; two builds of a kext differ only in their content
            mine = {k["name"]: zlib.crc32(b"".join(parts.values())) for k, parts in zip(img.kexts, img.kext_parts())}
            if all(mine.get(name) == code for name, code in there.codes.items()):
                return p
        return None

    def save(self, path: Path, ids: list[str], log: LogFn = print, out: Path | None = None) -> dict[str, Any]:
        """Write the image again with exactly these kext files; the original stays."""
        img = self.open(path)
        by_id = {f.id: f for f in self.files()}
        missing = [i for i in ids if i not in by_id]
        if missing:
            raise InstallerError("A kext file is gone from the installer's folder. Add it again.")
        chosen = sorted((by_id[i] for i in ids), key=lambda k: k.name)
        names = [k.name for k in chosen]
        twice = sorted({n for n in names if names.count(n) > 1})
        if twice:
            raise InstallerError(f"{twice[0]} is chosen twice.")
        for k in chosen:
            if img.abi is not None and k.abi != img.abi:
                raise InstallerError(f"{k.name} {k.version} is for kernel interface {k.abi}, and this image's kernel has {img.abi}. "
                                     "Build a new system from the release it belongs to.")
        if out is None:
            stem = re.sub(r"-kexts-\d{8}-\d{6}$", "", img.path.stem)
            out = self.output_dir / f"{stem}-kexts-{datetime.datetime.now():%Y%m%d-%H%M%S}.img"
        log(f"Linking {len(chosen)} kexts to the kernel in {img.path.name}...")
        img.with_kexts([k.path for k in chosen], out)
        for k in chosen:                                # so that the new image can be changed again later
            if self.folder not in k.path.parents:
                self._keep(k)
        log(f"Saved {out}")
        return self.describe(out)

    def problems(self, names: Iterable[str]) -> list[str]:
        """What will not work with only these kexts; for the user to weigh, not to refuse."""
        have, about = set(names), self.about()
        out = []
        for name in sorted(have):
            for need in about.get(name, {}).get("depends", []):
                if need not in have:
                    out.append(f"{name} needs {need}.")
        return out

    def model(self, codename: str) -> str:
        try:
            return load_device_profile(codename, devices_dir=self.repo_root / "devices").model
        except FileNotFoundError:
            return codename
