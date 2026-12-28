"""Device-pack drop-in kext selection from ``devices/<codename>/kexts.toml``.

Each device pack may declare the exact set (and order) of drop-in ``.kext``
modules its hardware needs. Packs without a manifest keep legacy behaviour:
whatever drop-in kexts were supplied are passed through unchanged.
"""

from __future__ import annotations

import tomllib
from pathlib import Path

from . import REPO_ROOT, InstallerError


def load_device_kext_names(codename: str, repo_root: Path = REPO_ROOT) -> list[str] | None:
    """Return the ordered kext names from ``devices/<codename>/kexts.toml``.

    Returns ``None`` when the device pack has no ``kexts.toml`` manifest.
    Raises ``InstallerError`` if the manifest exists but is malformed.
    """
    manifest = Path(repo_root) / "devices" / codename / "kexts.toml"
    if not manifest.is_file():
        return None
    try:
        with manifest.open("rb") as f:
            raw = tomllib.load(f)
    except (OSError, tomllib.TOMLDecodeError) as exc:
        raise InstallerError(f"Invalid device kext manifest {manifest}: {exc}") from exc
    pack = raw.get("pack")
    if not isinstance(pack, dict):
        raise InstallerError(f"Device kext manifest {manifest} is missing a [pack] table")
    kexts = pack.get("kexts")
    if not isinstance(kexts, list) or not all(isinstance(name, str) and name for name in kexts):
        raise InstallerError(f"Device kext manifest {manifest} must define [pack].kexts as a list of non-empty strings")
    return list(kexts)


def select_device_kexts(kext_paths: list[Path], codename: str, repo_root: Path = REPO_ROOT) -> list[Path]:
    """Filter and order ``kext_paths`` according to the device pack's manifest.

    Packs without a manifest return ``kext_paths`` unchanged. Otherwise the
    result follows manifest order, ignores extra supplied kexts not listed in
    the manifest, and raises ``InstallerError`` if any listed kext is missing.
    """
    names = load_device_kext_names(codename, repo_root)
    if names is None:
        return kext_paths
    by_name = {Path(p).name.removesuffix(".kext"): Path(p) for p in kext_paths}
    missing = [name for name in names if name not in by_name]
    if missing:
        raise InstallerError(
            f"Device '{codename}' kext manifest requires missing drop-in kext(s): {', '.join(missing)}"
        )
    return [by_name[name] for name in names]
