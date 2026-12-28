"""Run the repository's build scripts (mkadt.py, mkpayload.py, mkbootimg.py, avbtool.py, ...) in this process.

They are command-line programs, and the packaged installer has no Python interpreter to start them with, so
each runs here as `__main__` with its own `sys.argv`. One at a time: `sys.argv` and `sys.stdout` are shared.
"""

from __future__ import annotations

import contextlib
import io
import runpy
import sys
import threading
import traceback
from pathlib import Path

from . import InstallerError, REPO_ROOT

_lock = threading.RLock()


def run_tool(script: str, args: list[object], repo_root: Path = REPO_ROOT) -> str:
    """Run one script of the repository; what it printed. InstallerError if it fails."""
    path = repo_root / script
    if not path.is_file():
        raise InstallerError(f"Missing required build tool: {path}")
    out, err = io.StringIO(), io.StringIO()
    with _lock:
        argv, search = sys.argv, list(sys.path)
        sys.argv = [str(path), *map(str, args)]
        sys.path[:0] = [str(path.parent), str(repo_root / "tools")]
        code: object = 0
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                try:
                    runpy.run_path(str(path), run_name="__main__")
                except SystemExit as exc:
                    code = exc.code
        except Exception:
            code = traceback.format_exc()
        finally:
            sys.argv, sys.path[:] = argv, search
    if code not in (None, 0):
        why = "\n".join(t.strip() for t in (err.getvalue(), out.getvalue(), "" if isinstance(code, int) else str(code)) if t.strip())
        raise InstallerError(f"{path.name} failed:\n{why[-2000:]}")
    return out.getvalue()
