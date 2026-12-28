"""The computer's own "Open" window, so that a 10 GB file can be used where it is instead of being copied in."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import threading
from pathlib import Path

from . import InstallerError

_one = threading.Lock()


def available() -> bool:
    if sys.platform in ("win32", "darwin"):
        return True
    return bool(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) and bool(_linux_tool())


def _linux_tool() -> str | None:
    return shutil.which("zenity") or shutil.which("kdialog")


def choose(folder: bool = False, title: str = "NamiOS Installer") -> list[Path]:
    """What the user picked: files, or one folder. Empty when cancelled."""
    if not available():
        raise InstallerError("This computer has no file window the installer can open. Paste the path instead.")
    if not _one.acquire(blocking=False):
        raise InstallerError("A file window is open already.")
    try:
        if sys.platform == "win32":
            return _windows(folder, title)
        return _command(folder, title)
    finally:
        _one.release()


def _command(folder: bool, title: str) -> list[Path]:
    if sys.platform == "darwin":
        pick = "choose folder" if folder else "choose file"
        many = "" if folder else " with multiple selections allowed"
        script = (f'tell application "System Events" to activate\nset out to ""\n'
                  f'set picked to {pick} with prompt "{title}"{many}\n'
                  f'repeat with f in (picked as list)\nset out to out & POSIX path of f & linefeed\nend repeat\nreturn out')
        cmd = ["osascript", "-e", script]
    elif (tool := _linux_tool()) and tool.endswith("zenity"):
        cmd = [tool, "--file-selection", f"--title={title}", *(["--directory"] if folder else ["--multiple", "--separator=\n"])]
    else:
        cmd = [str(tool), "--title", title, *(["--getexistingdirectory", str(Path.home())] if folder else
                                               ["--getopenfilename", str(Path.home()), "--multiple", "--separate-output"])]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return [Path(line) for line in r.stdout.splitlines() if line.strip()] if r.returncode == 0 else []


def _windows(folder: bool, title: str) -> list[Path]:
    import ctypes
    from ctypes import wintypes as w

    user32, ole32 = ctypes.windll.user32, ctypes.windll.ole32       # type: ignore[attr-defined]
    ole32.CoInitializeEx(None, 2)                                   # both windows want a single-threaded apartment
    try:
        user32.GetForegroundWindow.restype = w.HWND
        owner = user32.GetForegroundWindow()                        # the installer's window: the dialog opens over it
        if folder:
            class BrowseInfo(ctypes.Structure):
                _fields_ = [("hwndOwner", w.HWND), ("pidlRoot", ctypes.c_void_p), ("pszDisplayName", w.LPWSTR),
                            ("lpszTitle", w.LPCWSTR), ("ulFlags", w.UINT), ("lpfn", ctypes.c_void_p),
                            ("lParam", ctypes.c_void_p), ("iImage", ctypes.c_int)]
            shell32 = ctypes.windll.shell32                         # type: ignore[attr-defined]
            shell32.SHBrowseForFolderW.restype = ctypes.c_void_p
            shell32.SHGetPathFromIDListW.argtypes = [ctypes.c_void_p, w.LPWSTR]
            name = ctypes.create_unicode_buffer(32768)
            info = BrowseInfo(owner, None, ctypes.cast(name, w.LPWSTR), title, 0x51, None, None, 0)
            item = shell32.SHBrowseForFolderW(ctypes.byref(info))
            if not item:
                return []
            got = shell32.SHGetPathFromIDListW(item, name)
            ole32.CoTaskMemFree(ctypes.c_void_p(item))
            return [Path(name.value)] if got else []

        class OpenFileName(ctypes.Structure):
            _fields_ = [("lStructSize", w.DWORD), ("hwndOwner", w.HWND), ("hInstance", w.HINSTANCE), ("lpstrFilter", w.LPCWSTR),
                        ("lpstrCustomFilter", w.LPWSTR), ("nMaxCustFilter", w.DWORD), ("nFilterIndex", w.DWORD),
                        ("lpstrFile", ctypes.c_void_p), ("nMaxFile", w.DWORD), ("lpstrFileTitle", w.LPWSTR),
                        ("nMaxFileTitle", w.DWORD), ("lpstrInitialDir", w.LPCWSTR), ("lpstrTitle", w.LPCWSTR),
                        ("Flags", w.DWORD), ("nFileOffset", w.WORD), ("nFileExtension", w.WORD), ("lpstrDefExt", w.LPCWSTR),
                        ("lCustData", ctypes.c_void_p), ("lpfnHook", ctypes.c_void_p), ("lpTemplateName", w.LPCWSTR),
                        ("pvReserved", ctypes.c_void_p), ("dwReserved", w.DWORD), ("FlagsEx", w.DWORD)]
        buf = ctypes.create_unicode_buffer(65536)
        # OFN_EXPLORER | FILEMUSTEXIST | PATHMUSTEXIST | ALLOWMULTISELECT | NOCHANGEDIR | HIDEREADONLY
        ofn = OpenFileName(ctypes.sizeof(OpenFileName), owner, None, None, None, 0, 0, ctypes.cast(buf, ctypes.c_void_p),
                           len(buf), None, 0, None, title, 0x80000 | 0x1000 | 0x800 | 0x200 | 0x8 | 0x4)
        if not ctypes.windll.comdlg32.GetOpenFileNameW(ctypes.byref(ofn)):      # type: ignore[attr-defined]
            return []
        names = buf[:].split("\0\0", 1)[0].split("\0")              # one full path, or the folder and then each name
        return [Path(names[0])] if len(names) == 1 else [Path(names[0]) / n for n in names[1:]]
    finally:
        ole32.CoUninitialize()
