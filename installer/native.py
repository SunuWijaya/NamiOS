"""namitool, the installer's native helper: where it is, and what Python asks of it.

The packaged program carries one built for its system (`native/namitool[.exe]`). A source checkout uses
`$NAMITOOL`, the copy in the open-source system pack, or builds one with the C compiler that is there.
"""

from __future__ import annotations

import hashlib
import importlib.util
import os
import re
import struct
import subprocess
import sys
import threading
from pathlib import Path
from typing import Callable

from . import InstallerError, REPO_ROOT, bundled_dir, default_data_dir

LogFn = Callable[[str], None]
SOURCE_DIR = REPO_ROOT / "tools" / "namitool"

# No console window for each helper when the program itself has none (Windows)
NO_WINDOW: dict[str, int] = {"creationflags": 0x08000000} if sys.platform == "win32" else {}

_lock = threading.Lock()
_found: Path | None = None


def _build_module():
    spec = importlib.util.spec_from_file_location("namitool_build", SOURCE_DIR / "build.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _source_id() -> str:
    h = hashlib.sha256()
    files = [p for p in SOURCE_DIR.rglob("*") if p.suffix in (".c", ".h", ".py")]
    for p in [*sorted(files), REPO_ROOT / "tools" / "pacstrip" / "pacstrip.c"]:
        h.update(p.read_bytes())
    return h.hexdigest()[:12]


def namitool(log: LogFn = lambda _s: None) -> Path:
    """The helper for this computer."""
    global _found
    with _lock:
        if _found is not None and _found.is_file():
            return _found
        env = os.environ.get("NAMITOOL")
        if env:
            _found = Path(env)
            return _found
        exe = ".exe" if sys.platform == "win32" else ""
        packed = bundled_dir() / "native" / f"namitool{exe}"
        if packed.is_file():
            _found = packed
            return packed
        build = _build_module()
        system = build.host_system()
        out_dir = default_data_dir() / "native" / _source_id()
        out = out_dir / build.output_name(system)
        if not out.is_file():
            log("Building the native helper (tools/namitool)...")
            out_dir.mkdir(parents=True, exist_ok=True)
            try:
                build.build(out_dir, system)
            except SystemExit as exc:
                raise InstallerError(f"{exc}") from exc
        _found = out
        return out


def run(args: list[str], what: str, log: LogFn = lambda _s: None, progress: Callable[[int, int], None] | None = None) -> str:
    """Run one namitool command to its end; its output, or InstallerError naming `what`."""
    proc = subprocess.Popen(
        [str(namitool(log)), *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, encoding="utf-8", errors="replace", **NO_WINDOW,
    )
    err: list[str] = []
    drain = threading.Thread(target=lambda: err.append(proc.stderr.read()), daemon=True)   # type: ignore[union-attr]
    drain.start()
    out: list[str] = []
    assert proc.stdout
    for line in proc.stdout:
        m = re.match(r"progress (\d+) (\d+)$", line)
        if m:
            if progress:
                progress(int(m[1]), int(m[2]))
        else:
            out.append(line)
    rc = proc.wait()
    drain.join()
    if rc != 0:
        raise InstallerError(f"{what}: {(''.join(err) or ''.join(out)).strip()[-1500:] or f'the helper stopped ({rc})'}")
    return "".join(out)


class Decoder:
    """`namitool decode`, one process for each thread that asks."""

    KINDS = {"lzfse": b"e", "lzvn": b"n", "lzbitmap": b"b"}

    def __init__(self) -> None:
        self._local = threading.local()
        self._all: list[subprocess.Popen[bytes]] = []
        self._lock = threading.Lock()

    def __call__(self, kind: str, data: bytes, size: int) -> bytes:
        p = getattr(self._local, "p", None)
        if p is None:
            p = self._local.p = subprocess.Popen(
                [str(namitool()), "decode"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, **NO_WINDOW
            )
            with self._lock:
                self._all.append(p)
        assert p.stdin and p.stdout
        p.stdin.write(self.KINDS[kind] + bytes(3) + struct.pack("<II", size, len(data)) + data)
        p.stdin.flush()
        head = p.stdout.read(4)
        out = p.stdout.read(struct.unpack("<I", head)[0]) if len(head) == 4 else b""
        if len(out) != size:
            raise InstallerError(f"A {kind.upper()} file in the disk image is damaged.")
        return out

    def close(self) -> None:
        with self._lock:
            for p in self._all:
                p.stdin.close()     # type: ignore[union-attr]
                p.wait()
                p.stdout.close()    # type: ignore[union-attr]
            self._all.clear()
        self._local = threading.local()

    def __enter__(self) -> "Decoder":
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()
