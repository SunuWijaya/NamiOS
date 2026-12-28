#!/usr/bin/env python3
"""Build namitool, the installer's native helper, for this computer or for every system the installer runs on.

    python3 tools/namitool/build.py -o DIR                 this computer, with cc, gcc, clang or zig
    python3 tools/namitool/build.py -o DIR --all           every system in TARGETS, with zig (pip install ziglang)
    python3 tools/namitool/build.py -o DIR --target win-x64

The results are DIR/namitool-<system>[.exe]; they need no library that is not part of the system.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import importlib.util
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TARGETS = {
    "win-x64": "x86_64-windows-gnu",
    "mac-arm64": "aarch64-macos.11.0",
    "mac-x64": "x86_64-macos.11.0",
    "linux-x64": "x86_64-linux-musl",
    "linux-arm64": "aarch64-linux-musl",
}


def host_system() -> str:
    """The name in TARGETS of the computer this runs on."""
    osname = {"win32": "win", "darwin": "mac"}.get(sys.platform, "linux")
    arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"
    return "win-x64" if osname == "win" else f"{osname}-{arch}"   # Windows on ARM runs x64 programs


def sources() -> list[str]:
    return [str(HERE / "namitool.c"), *sorted(str(p) for d in ("lzfse", "zbitmap") for p in (HERE / d).glob("*.c"))]


def output_name(system: str) -> str:
    return f"namitool-{system}" + (".exe" if system.startswith("win") else "")


def _zig() -> list[str] | None:
    if importlib.util.find_spec("ziglang"):
        return [sys.executable, "-m", "ziglang", "cc"]
    zig = shutil.which("zig")
    return [zig, "cc"] if zig else None


def build(out_dir: Path, system: str) -> Path:
    out = out_dir / output_name(system)
    zig = _zig()
    if zig:
        cmd = [*zig, "-target", TARGETS[system], "-s"]
    else:
        cc = next((c for c in map(shutil.which, ("cc", "gcc", "clang")) if c), None)
        if not cc or system != host_system():
            raise SystemExit(f"namitool for {system} needs zig: pip install ziglang")
        cmd = [cc, "-pthread"]
    tmp = out.with_name(f"{out.stem}.{os.getpid()}.part{out.suffix}")
    r = subprocess.run([*cmd, "-O3", "-DNDEBUG", *sources(), "-o", str(tmp)], capture_output=True, text=True)
    if r.returncode != 0:
        tmp.unlink(missing_ok=True)
        raise SystemExit(f"namitool for {system} did not build:\n{r.stderr[-3000:]}")
    for extra in out_dir.glob(f"{tmp.stem}*.pdb"):
        extra.unlink()
    os.replace(tmp, out)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-o", "--out", type=Path, required=True, metavar="DIR")
    ap.add_argument("--all", action="store_true", help="every system, not only this one")
    ap.add_argument("--target", action="append", choices=sorted(TARGETS), default=[])
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    systems = sorted(TARGETS) if args.all else args.target or [host_system()]
    with concurrent.futures.ThreadPoolExecutor(max_workers=min(4, len(systems))) as ex:
        for path in ex.map(lambda s: build(args.out, s), systems):
            print(f"{path}  {path.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
