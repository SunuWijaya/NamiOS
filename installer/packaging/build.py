#!/usr/bin/env python3
"""Build the installer as one program for the system this runs on, with PyInstaller.

    pip install -r installer/packaging/requirements.txt
    python installer/packaging/build.py --out DIR

Windows: one .exe. macOS: an .app in a .zip. Linux: one file. It holds Python, the installer, the repository's build
scripts and data files it uses, and `namitool`. Nothing of Apple, Google or Qualcomm goes in.
"""

from __future__ import annotations

import argparse
import ast
import importlib.util
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent

# The build scripts the installer runs or imports; what they import from tools/ is added
SCRIPTS = (
    "tools/mkapfs.py", "tools/mkadt.py", "tools/mkpayload.py", "tools/nami-kext-link.py", "tools/dsc-relink.py", "tools/dsc_reader.py",
    "tools/launchd-fips-noverify.py", "tools/ios27root/gen-launchd-plist.py", "tools/agent/vendor/avb/avbtool.py",
    "tools/agent/vendor/mkbootimg/mkbootimg.py", "tools/agent/vendor/mkbootimg/gki/generate_gki_certificate.py",
)
FILES = (
    "installer/web", "devices", "profiles", "kexts", "xnu/src/config", "tools/nami-core.exports", "LICENSE", "CREDITS.md",
    "xnu/src/bsd/dev/nami/core/nami_kpi.h", "xnu/src/pexpert/pexpert/arm64/nami_board_gen.h",
    "tools/namitool/lzfse/LICENSE", "tools/namitool/zbitmap/LICENSE", "tools/pacstrip/LICENSE.HakiOS",
    "tools/agent/vendor/avb/LICENSE",
)


def _imports(path: Path) -> set[str]:
    out: set[str] = set()
    for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
        if isinstance(node, ast.Import):
            out |= {a.name for a in node.names}
        elif isinstance(node, ast.ImportFrom) and node.module and not node.level:
            out.add(node.module)
        elif isinstance(node, ast.Call) and ast.unparse(node.func).endswith("import_module") and isinstance(node.args[0], ast.Constant):
            out.add(str(node.args[0].value))
    return out


def scripts_and_modules() -> tuple[list[str], list[str]]:
    """Every script to bring along, and the standard library modules they import (PyInstaller does not look into data)."""
    todo, seen, modules = list(SCRIPTS), [], set()
    for path in (ROOT / "installer").glob("*.py"):      # those it loads as modules
        todo += [f"tools/{n}.py" for n in _imports(path) if (ROOT / "tools" / f"{n}.py").is_file()]
    while todo:
        rel = todo.pop()
        if rel in seen:
            continue
        seen.append(rel)
        for name in _imports(ROOT / rel):
            own = f"tools/{name}.py"
            if (ROOT / own).is_file():
                todo.append(own)
            elif name.split(".")[0] in sys.stdlib_module_names and name != "__future__":
                modules.add(name)
    return sorted(seen), sorted(modules)


def _tracked(rel: str) -> list[str]:
    if not (ROOT / ".git").exists():                    # a source archive: everything in it is tracked
        p = ROOT / rel
        return [rel] if p.is_file() else [f.relative_to(ROOT).as_posix() for f in sorted(p.rglob("*")) if f.is_file() and "__pycache__" not in f.parts]
    got = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--", rel], capture_output=True, text=True, check=True).stdout
    return [p for p in got.split("\0") if p]


def system() -> str:
    arch = {"amd64": "x64", "x86_64": "x64", "aarch64": "arm64"}.get(platform.machine().lower(), platform.machine().lower())
    return {"win32": "windows", "darwin": "macos"}.get(sys.platform, "linux") + "-" + arch


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", type=Path, required=True, help="folder for the finished program")
    ap.add_argument("--namitool", type=Path, help="a namitool built already (default: build it now)")
    args = ap.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    scripts, modules = scripts_and_modules()
    files = scripts + [p for rel in FILES for p in _tracked(rel)]
    exe = ".exe" if sys.platform == "win32" else ""
    name = "NamiOS Installer" if sys.platform == "darwin" else f"NamiOS-Installer-{system()}"

    with tempfile.TemporaryDirectory(prefix="nami-pack-") as td:
        tmp = Path(td)
        data = tmp / "data"
        for rel in files:
            (data / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / rel, data / rel)
        native = tmp / "native"
        native.mkdir()
        if args.namitool:
            shutil.copyfile(args.namitool, native / f"namitool{exe}")
        else:
            spec = importlib.util.spec_from_file_location("namitool_build", ROOT / "tools" / "namitool" / "build.py")
            assert spec and spec.loader
            nb = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(nb)
            target = nb.host_system()
            nb.build(native, target)
            os.replace(native / nb.output_name(target), native / f"namitool{exe}")
        (native / f"namitool{exe}").chmod(0o755)

        cmd = [
            sys.executable, "-m", "PyInstaller", "--noconfirm", "--clean", "--log-level", "WARN", "--name", name,
            "--paths", str(ROOT), "--icon", str(HERE / "icon.png"), "--windowed",
            "--add-data", f"{data}{os.pathsep}.", "--add-binary", f"{native / f'namitool{exe}'}{os.pathsep}native",
            "--distpath", str(tmp / "dist"), "--workpath", str(tmp / "work"), "--specpath", str(tmp),
            "--exclude-module", "tkinter", "--exclude-module", "PIL", "--exclude-module", "setuptools", "--collect-data", "certifi",
        ]
        for m in [*modules, "installer.server", "certifi"]:
            cmd += ["--hidden-import", m]
        cmd += ["--osx-bundle-identifier", "io.github.denialofgravity.namios-installer"] if sys.platform == "darwin" else ["--onefile"]
        subprocess.run([*cmd, str(HERE / "main.py")], check=True, cwd=tmp)

        if sys.platform == "darwin":
            made = out / f"NamiOS-Installer-{system()}.zip"
            made.unlink(missing_ok=True)
            subprocess.run(["ditto", "-c", "-k", "--keepParent", str(tmp / "dist" / f"{name}.app"), str(made)], check=True)
        else:
            made = out / f"{name}{exe}"
            shutil.copyfile(tmp / "dist" / f"{name}{exe}", made)
            made.chmod(0o755)
    print(f"{made} ({made.stat().st_size / 1e6:.1f} MB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
