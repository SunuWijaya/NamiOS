"""Show the installer's page: as a window of its own where Edge, Chrome or a relative is installed, else in the browser."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import webbrowser
from pathlib import Path

_MAC = ("Google Chrome", "Microsoft Edge", "Brave Browser", "Chromium")
_LINUX = ("google-chrome-stable", "google-chrome", "microsoft-edge-stable", "microsoft-edge", "brave-browser", "chromium", "chromium-browser")
_WINDOWS = (r"Microsoft\Edge\Application\msedge.exe", r"Google\Chrome\Application\chrome.exe",
            r"BraveSoftware\Brave-Browser\Application\brave.exe")


def _browser() -> str | None:
    if sys.platform == "win32":
        roots = [os.environ.get(v) for v in ("ProgramFiles(x86)", "ProgramFiles", "LOCALAPPDATA")]
        found = [Path(r) / b for b in _WINDOWS for r in roots if r]
    elif sys.platform == "darwin":
        found = [root / f"{n}.app/Contents/MacOS/{n}" for n in _MAC for root in (Path("/Applications"), Path.home() / "Applications")]
    else:
        return next((p for n in _LINUX if (p := shutil.which(n))), None)
    return next((str(p) for p in found if p.is_file()), None)


def open_window(url: str, data_dir: Path) -> None:
    browser = _browser()
    if browser:
        try:                                            # its own profile: no tabs, extensions or history of the user's
            subprocess.Popen([browser, f"--app={url}", f"--user-data-dir={data_dir / 'window'}", "--window-size=1180,860",
                              "--no-first-run", "--no-default-browser-check", "--disable-sync"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            return
        except OSError:
            pass
    webbrowser.open(url)


def show_folder(folder: Path) -> None:
    folder.mkdir(parents=True, exist_ok=True)
    if sys.platform == "win32":
        os.startfile(folder)                            # type: ignore[attr-defined]
    else:
        subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open", str(folder)],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
