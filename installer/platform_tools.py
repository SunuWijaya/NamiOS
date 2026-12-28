"""adb and fastboot: Google's Android platform-tools, fetched from Google when the user agrees to its terms.

Google's licence does not let others pass the tools on, so the installer does not contain them. It uses the ones on
the computer if there are any.
"""

from __future__ import annotations

import os
import shutil
import sys
import zipfile
from pathlib import Path
from typing import Callable

from . import InstallerError, default_data_dir, net

TERMS = "https://developer.android.com/studio/releases/platform-tools"
_SYSTEM = {"win32": "windows", "darwin": "darwin"}.get(sys.platform, "linux")
URL = f"https://dl.google.com/android/repository/platform-tools-latest-{_SYSTEM}.zip"


def folder() -> Path:
    return default_data_dir() / "platform-tools"


def install(agreed: bool, log: Callable[[str], None] = print, progress: net.ProgressFn | None = None) -> Path:
    """Download and unpack them into the installer's own folder; nothing on the computer changes."""
    if not agreed:
        raise InstallerError(f"Please read and accept Google's terms first: {TERMS}")
    base = default_data_dir()
    archive, fresh = base / "platform-tools.zip", base / "platform-tools.new"
    log("Downloading adb and fastboot from Google...")
    net.download(URL, archive, ("dl.google.com",), progress)
    shutil.rmtree(fresh, ignore_errors=True)
    try:
        with zipfile.ZipFile(archive) as zf:
            for info in zf.infolist():
                parts = Path(info.filename).parts
                if info.is_dir() or parts[:1] != ("platform-tools",) or ".." in parts:
                    continue
                out = fresh.joinpath(*parts[1:])
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(zf.read(info))
                if os.name != "nt" and (info.external_attr >> 16) & 0o111:
                    out.chmod(0o755)
        exe = ".exe" if sys.platform == "win32" else ""
        if not all((fresh / f"{n}{exe}").is_file() for n in ("adb", "fastboot")):
            raise InstallerError("Google's download does not contain adb and fastboot.")
        shutil.rmtree(folder(), ignore_errors=True)
        os.replace(fresh, folder())
    except (zipfile.BadZipFile, OSError) as exc:
        raise InstallerError(f"Cannot unpack platform-tools: {exc}. Is adb still running?") from exc
    finally:
        archive.unlink(missing_ok=True)
        shutil.rmtree(fresh, ignore_errors=True)
    log(f"adb and fastboot are ready in {folder()}")
    return folder()
