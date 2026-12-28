"""NamiOS end-user installer (Web UI + CLI).

Builds a complete TWRP-flashable ZIP and AVB-signed v3 boot.img for Google Pixel 5
(redfin) running iOS 27.3 (24C69, iPhone12,3 / D421AP) entirely from user-supplied
proprietary files plus open-source NamiOS binaries.

Zero proprietary Apple, Google, or Qualcomm files are ever shipped in this package.
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

__version__ = "0.1.0"

INSTALLER_DIR = Path(__file__).resolve().parent
REPO_ROOT = INSTALLER_DIR.parent


class InstallerError(RuntimeError):
    """Actionable user-facing error raised during scanning, extraction, or building."""


def default_data_dir() -> Path:
    """Default host workspace outside the git repository for installer staging/outputs."""
    env = os.environ.get("IOS27_INSTALLER_HOME", "").strip()
    if env:
        return Path(env).expanduser().resolve()
    old = Path.home() / "ios27-redfin-installer"        # its name before the project was called NamiOS
    return old if old.is_dir() else Path.home() / "NamiOS Installer"


def bundled_dir() -> Path:
    """The files the installer brings along: the repository, or what the packaged program unpacked."""
    return REPO_ROOT


def is_packaged() -> bool:
    """True in the program people download, False when run from a source checkout."""
    return bool(getattr(sys, "frozen", False))


def default_pf27_dir() -> Path:
    """Resolve the developer PF27 workspace if present on this machine."""
    for var in ("PF27", "PF", "P"):
        v = os.environ.get(var, "").strip()
        if v:
            p = Path(v).expanduser()
            if p.is_dir():
                return p
    cfg = Path.home() / ".config" / "ios27-redfin" / "env"
    if cfg.is_file():
        for line in cfg.read_text(errors="replace").splitlines():
            line = line.strip()
            if line.startswith(("PF27=", "export PF27=")):
                val = line.split("=", 1)[1].strip().strip('"').strip("'")
                p = Path(os.path.expandvars(val)).expanduser()
                if p.is_dir():
                    return p
    return Path.home() / "ios27-redfin-data"
