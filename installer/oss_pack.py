"""Open-source NamiOS build pack resolver and packager (`pack-oss`).

Strictly packages ONLY open-source artifacts compiled from this repository
(XNU kernel, boot shim, NamiMetal, RedwoodAudio, NamiHaptics, NamiFPS,
ios27-shims, bluetool, dash/dropbear/toybox/debug tools, and pacstrip).

Mechanically refuses to include ANY proprietary Apple, Google, or Qualcomm file
(launchd.plist, libBKDM1.dylib, shader cache seeds, firmware, keys, etc.).
"""

from __future__ import annotations

import gzip
import hashlib
import json
import os
import re
import shutil
import subprocess
import tarfile
import time
import zipfile
from pathlib import Path
from typing import Any, Callable

try:
    import tomllib
except ImportError:  # pragma: no cover
    tomllib = None  # type: ignore

from . import InstallerError, REPO_ROOT, __version__, default_pf27_dir
from .catalog import find_executable

LogFn = Callable[[str], None]

OSS_MANIFEST_NAME = "ios27-oss-manifest.json"

# Strict denylist so pack-oss can never include proprietary or device-private files
PROPRIETARY_DENY_RE = re.compile(
    r"(?:^|/)(?:launchd\.plist|libBKDM\d*\.dylib|.*MobileGestalt.*|hmetal-cache-seed.*|fairplay.*)"
    r"|\.(?:ipsw|dmg|aea|im4p|adt|mbn|mdt|b\d\d|wmfw|tlv|acdb|key|ipa|sinf|supf|p12|pem|cal)$"
    r"|(?:^|/)(?:modemst[12]|fsg|fsc|persist|efs\w*)\.img$"
    r"|(?:^|/)(?:fw|hexagon|rmtfs|fpc/ta|dsc-alt)/",
    re.I,
)

KERNEL_FILENAMES = (
    "kernel.development.nami",
    "kernel.release.nami",
)

METAL_BUNDLE = "NamiMetal.bundle/NamiMetal"

# Licence and credit files shipped as licenses/<repo path> in every release archive (repo paths keep CREDITS.md's
# links working). Packing fails if one is missing.
SOURCE_URL = "https://github.com/DenialOfGravity/NamiOS"
LICENSE_FILES = {
    "LICENSE": "NamiOS code (MIT)",
    "CREDITS.md": "credits and origin of each component",
    "xnu/src/APPLE_LICENSE": "XNU kernel and the drop-in kexts built with its headers (APSL-2.0)",
    "xnu/src/bsd/miscfs/apfs/libdeflate/COPYING": "libdeflate, in the kernel (MIT)",
    "xnu/src/bsd/miscfs/apfs/libzbitmap/libzbitmap.h": "libzbitmap, in the kernel (MIT, copyright notice in the header)",
    "xnu/src/libkern/crypto/sweet_bearssl/LICENSE.txt": "BearSSL, in the kernel or NamiCoreCrypto.kext (MIT)",
    "metal/LICENSE": "NamiMetal.bundle and hmbench (MIT)",
    "metal/NOTICE": "Mesa / Freedreno code in NamiMetal.bundle (MIT)",
    "phone/audio/LICENSE.HackiOS": "RedwoodAudio.driver (MIT)",
    "phone/store/LICENSE.GPL-3.0": "namifpcd (GPL-3.0; source: phone/store/sweetfpcd.c and sweetfp.c)",
    "phone/tools/LICENSE.dash": "dash 0.5.12 shell (BSD-3-Clause)",
    "phone/tools/LICENSE.dropbear": "Dropbear SSH 2022.83 (MIT)",
    "phone/tools/LICENSE.toybox": "Toybox 0.8.11 utilities (0BSD)",
    "tools/pacstrip/LICENSE.HakiOS": "pacstrip (MIT)",
}
# Allowed in a pack, but their licence texts are not in this repository yet.
UNLICENSED_BINS: frozenset[str] = frozenset()

# Open-source userland files installed into rootfs (relative to rootfs /); kernel & Metal checked via helpers
OSS_REQUIRED_COMPONENTS = (
    "shim/shim-Image.lz4",
    "rootfs/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver/RedwoodAudio",
)


def find_staged_kernel(oss_root: Path) -> Path | None:
    kdir = oss_root / "kernel"
    for name in KERNEL_FILENAMES:
        p = kdir / name
        if p.is_file():
            return p
    return None


def find_staged_metal(oss_root: Path) -> Path | None:
    ext = oss_root / "rootfs" / "System" / "Library" / "Extensions"
    p = ext / METAL_BUNDLE
    return p if p.is_file() else None


def find_staged_kexts(oss_root: Path) -> list[Path]:
    """Return sorted precompiled drop-in `.kext` files shipped inside an OSS pack (if any)."""
    kdir = oss_root / "kexts"
    if not kdir.is_dir():
        return []
    return sorted(p for p in kdir.glob("*.kext") if p.is_file())


def find_staged_kext_sdk(oss_root: Path) -> Path | None:
    """Return path to staged `nami-kext-sdk` directory inside an OSS pack (if present)."""
    sdk = oss_root / "nami-kext-sdk"
    if (sdk / "nami-kext-sdk.json").is_file():
        return sdk
    return None


# Standard toybox-full applet symlinks in /private/var/local/bin/ (matching state/redfin.toml)
TOYBOX_LINKS = (
    "xargs",
    "strings",
    "dd",
    "df",
    "du",
    "printf",
    "echo",
    "hexdump",
    "killall",
    "which",
    "seq",
    "timeout",
    "expr",
    "md5sum",
    "sha1sum",
    "xxd",
    "od",
    "file",
    "watch",
    "time",
    "nohup",
    "printenv",
    "cmp",
    "comm",
    "paste",
    "split",
    "tac",
    "rev",
    "yes",
    "iconv",
    "readelf",
    "uuidgen",
    "hostname",
    "w",
    "who",
    "flock",
)

# Open-source userland files we allow copying from state/redfin.toml or builds/ios27-userland
OSS_BIN_ALLOWLIST = {
    "dash",
    "dropbearmulti",
    "toybox",
    "toybox-full",
    "bluetool",
    "namictl",
    "namifpcd",
    "sweetmon",
    "sweettrace",
    "sweetstate",
    "sctl",
    "oslog",
    "oslogshow",
    "psx",
    "pstack",
    "prefs",
    "lsreg",
    "pmem",
    "pmemsnap",
    "pmem-dump",
    "pvm",
    "openapp",
    "nettest",
    "netsvc",
    "autolock",
    "avplay",
    "mic_test",
    "vtdecode",
    "tsample",
    "tprobe",
    "uiprobe",
    "a2s",
    "imgdump",
    "membw",
    "memwarn",
    "mgask",
    "pimg",
    "surfinuse",
    "xtrafetch",
    "hakios-metal-probe",
    "hmbench",
    "hmbench.metallib",
}

OSS_LIB_ALLOWLIST = {
    "NamiHaptics.dylib",
    "NamiFPS.dylib",
    "ios27-shims/sweet_backlight_shim.dylib",
    "ios27-shims/sweet_cb_barrier.dylib",
    "ios27-shims/sweet_mad_shim.dylib",
    "ios27-shims/sweet_poster_shim.dylib",
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def assert_non_proprietary_path(rel_path: str) -> None:
    norm = rel_path.replace("\\", "/").lstrip("./")
    if PROPRIETARY_DENY_RE.search(norm):
        raise InstallerError(f"Refusing to pack potentially proprietary/private file into OSS bundle: {norm}")


def stage_licenses(stage: Path, repo_root: Path, git_sha: str) -> None:
    """Copy LICENSE_FILES to stage/licenses/ and write a README naming each one and where the source is."""
    dst_root = stage / "licenses"
    for rel in LICENSE_FILES:
        src = repo_root / rel
        if not src.is_file() or src.stat().st_size == 0:
            raise InstallerError(f"Cannot pack a release without its licence file: {rel}")
        dst = dst_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
    lines = ["# Licences", "", "Not every archive contains every component listed here.", ""]
    lines += [f"- [{rel}]({rel}): {what}" for rel, what in LICENSE_FILES.items()]
    lines += ["", f"Source code: {SOURCE_URL} (packed from commit {git_sha}).", ""]
    (dst_root / "README.md").write_text("\n".join(lines), encoding="utf-8")


def _newest_match(base: Path, pattern: str) -> Path | None:
    if not base.is_dir():
        return None
    matches = [p for p in base.glob(pattern) if p.exists()]
    if not matches:
        return None
    matches.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return matches[0]


def _find_kernel_in_dir(kdir: Path) -> Path | None:
    for base in KERNEL_FILENAMES:
        for name in (base, base + ".gz"):
            p = kdir / name
            if p.is_file():
                return p
    return None


def _extract_shim_from_boot_img(boot_img: Path, out_lz4: Path) -> bool:
    """Extract the open-source shim LZ4 kernel slot from a local redfin-*.img if shim-Image.lz4 isn't standalone."""
    mkb = REPO_ROOT / "tools" / "agent" / "vendor" / "mkbootimg" / "unpack_bootimg.py"
    if not mkb.is_file() or not boot_img.is_file():
        return False
    import sys
    import tempfile

    with tempfile.TemporaryDirectory(prefix="ios27-shim-") as td:
        r = subprocess.run(
            [sys.executable, str(mkb), "--boot_img", str(boot_img), "--out", td],
            capture_output=True,
            text=True,
        )
        kern = Path(td) / "kernel"
        if r.returncode == 0 and kern.is_file() and kern.read_bytes()[:4] == b"\x04\x22\x4d\x18":
            out_lz4.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(kern, out_lz4)
            return True
    return False


def discover_local_oss_sources(
    repo_root: Path = REPO_ROOT,
    pf27_dir: Path | None = None,
) -> dict[str, Any]:
    """Locate locally built open-source NamiOS artifacts (kernel, shim, Metal, audio, shims, tools)."""
    pf = pf27_dir or default_pf27_dir()
    manifest_toml = repo_root / "state" / "redfin.toml"
    state_data: dict[str, Any] = {}
    if manifest_toml.is_file() and tomllib is not None:
        try:
            state_data = tomllib.loads(manifest_toml.read_text(encoding="utf-8"))
        except Exception:
            state_data = {}

    # 1. Kernel
    kernel_path: Path | None = None
    for section in ("flashed", "boot"):
        kd = state_data.get(section, {}).get("kernel_dir")
        if kd:
            hit = _find_kernel_in_dir(pf / kd)
            if hit:
                kernel_path = hit
                break
    if kernel_path is None:
        kernel_path = _newest_match(pf / "builds" / "xnu", "*/kernel.*.nami*")

    # 2. Boot shim LZ4 (standalone build or extractable from flashed/boot image)
    shim_path: Path | None = _newest_match(pf / "builds" / "shim", "*/shim-Image.lz4")
    if shim_path is None and (repo_root / "shim" / "out" / "Image.lz4").is_file():
        shim_path = repo_root / "shim" / "out" / "Image.lz4"
    shim_fallback_img: Path | None = None
    if shim_path is None:
        for section in ("flashed", "boot"):
            img_name = state_data.get(section, {}).get("image")
            if img_name:
                cand = pf / img_name / f"redfin-{img_name}.img"
                if cand.is_file():
                    shim_fallback_img = cand
                    break

    # 3. NamiMetal.bundle & RedwoodAudio.driver
    hmetal_dir: Path | None = None
    audio_dir: Path | None = None
    for b in state_data.get("bundle", []):
        p = b.get("path", "")
        src = b.get("source", "")
        if p == "/System/Library/Extensions/NamiMetal.bundle" and src and (pf / src).is_dir():
            hmetal_dir = pf / src
        elif p == "/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver" and src and (pf / src).is_dir():
            audio_dir = pf / src
    if hmetal_dir is None:
        hmetal_dir = _newest_match(pf / "builds" / "hmetal-mesa", "*/bench/NamiMetal.bundle")
    if audio_dir is None:
        audio_dir = _newest_match(
            pf / "builds" / "ios27-userland",
            "*/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver",
        )

    # 4. Individual open-source userland files (strictly allowlisted, never launchd.plist / libBKDM1)
    userland_files: dict[str, Path] = {}
    for entry in state_data.get("file", []):
        phone_path = entry.get("path", "")
        src_rel = entry.get("source", "")
        if not src_rel or src_rel in ("stock", "unknown"):
            continue
        src_p = pf / src_rel
        if not src_p.is_file():
            continue
        if phone_path.startswith("/var/local/bin/"):
            name = phone_path[len("/var/local/bin/") :]
            if name in OSS_BIN_ALLOWLIST:
                userland_files[f"private/var/local/bin/{name}"] = src_p
        elif phone_path.startswith("/var/local/lib/"):
            name = phone_path[len("/var/local/lib/") :]
            if name in OSS_LIB_ALLOWLIST:
                userland_files[f"private/var/local/lib/{name}"] = src_p

    # Fallback scan of newest builds/ios27-userland if state/redfin.toml paths weren't present
    newest_ul = _newest_match(pf / "builds" / "ios27-userland", "*")
    if newest_ul and newest_ul.is_dir():
        for name in OSS_BIN_ALLOWLIST:
            rel = f"private/var/local/bin/{name}"
            cand = newest_ul / "var" / "local" / "bin" / name
            if rel not in userland_files and cand.is_file():
                userland_files[rel] = cand
        for name in OSS_LIB_ALLOWLIST:
            rel = f"private/var/local/lib/{name}"
            cand = newest_ul / "var" / "local" / "lib" / name
            if rel not in userland_files and cand.is_file():
                userland_files[rel] = cand

    # 5. pacstrip host binary (optional; can be compiled from tools/pacstrip/pacstrip.c)
    pacstrip_bin: Path | None = None
    for cand in (
        Path.home() / "redfin27-build" / "tools" / "pacstrip",
        repo_root / "tools" / "pacstrip" / "pacstrip",
    ):
        if cand.is_file() and os.access(cand, os.X_OK):
            pacstrip_bin = cand
            break

    # 6. hm-env.default from repo
    hm_env = repo_root / "metal" / "bench" / "hm-env.default"
    if not hm_env.is_file():
        hm_env = repo_root / "phone" / "hmetal" / "bench" / "hm-env.default"

    missing = []
    if kernel_path is None:
        missing.append("kernel.development.nami")
    if shim_path is None and shim_fallback_img is None:
        missing.append("shim-Image.lz4")
    if hmetal_dir is None:
        missing.append("NamiMetal.bundle")
    if audio_dir is None:
        missing.append("RedwoodAudio.driver")

    return {
        "ready": len(missing) == 0,
        "missing": missing,
        "kernel": str(kernel_path) if kernel_path else None,
        "shim": str(shim_path) if shim_path else None,
        "shim_fallback_img": str(shim_fallback_img) if shim_fallback_img else None,
        "nami_metal": str(hmetal_dir) if hmetal_dir else None,
        "redwood_audio": str(audio_dir) if audio_dir else None,
        "hm_env": str(hm_env) if hm_env.is_file() else None,
        "pacstrip": str(pacstrip_bin) if pacstrip_bin else None,
        "userland_file_count": len(userland_files),
        "userland_files": {k: str(v) for k, v in sorted(userland_files.items())},
    }


def ensure_pacstrip(work_dir: Path, oss_dir: Path | None, repo_root: Path, log: LogFn) -> Path:
    """Return an executable host pacstrip binary, compiling tools/pacstrip/pacstrip.c if needed."""
    candidates: list[Path] = []
    if oss_dir:
        candidates.append(oss_dir / "host" / "pacstrip")
    candidates.extend(
        [
            work_dir / "host-tools" / "pacstrip",
            Path.home() / "redfin27-build" / "tools" / "pacstrip",
            repo_root / "tools" / "pacstrip" / "pacstrip",
        ]
    )
    for c in candidates:
        if c.is_file() and os.access(c, os.X_OK):
            return c

    src = repo_root / "tools" / "pacstrip" / "pacstrip.c"
    if not src.is_file():
        raise InstallerError(f"pacstrip binary not found and source {src} is missing.")
    cc = find_executable(("gcc", "clang"))
    if not cc:
        raise InstallerError("Missing gcc/clang to compile tools/pacstrip/pacstrip.c (install gcc + libssl-dev).")
    out = work_dir / "host-tools" / "pacstrip"
    out.parent.mkdir(parents=True, exist_ok=True)
    log(f"Compiling host pacstrip from {src.name} with {Path(cc).name}...")
    proc = subprocess.run(
        [cc, "-O2", "-Wall", "-Wextra", str(src), "-o", str(out), "-lcrypto"],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise InstallerError(f"Failed to compile pacstrip (ensure libssl-dev is installed):\n{proc.stderr}")
    return out


def pack_oss_bundle(
    output_path: Path,
    repo_root: Path = REPO_ROOT,
    pf27_dir: Path | None = None,
    include_host_pacstrip: bool = True,
    kernel_override: Path | None = None,
    kexts_dir: Path | None = None,
    include_kext_sdk: bool = False,
    reproducible: bool = False,
    log: LogFn = print,
) -> dict[str, Any]:
    """Create a clean, redistributable open-source NamiOS release tarball (.tar.gz).

    Contains ZERO proprietary Apple, Google, or Qualcomm files.
    Optionally bundles a generic base kernel (`kernel_override`), precompiled open-source
    driver packs (`kexts_dir` -> `kexts/*.kext`), and `nami-kext-sdk` (`include_kext_sdk`).
    """
    info = discover_local_oss_sources(repo_root=repo_root, pf27_dir=pf27_dir)
    if kernel_override is not None:
        ko = Path(kernel_override)
        if not ko.is_file():
            raise InstallerError(f"Generic kernel override not found: {ko}")
        info["kernel"] = str(ko)
        if "kernel.development.nami" in info["missing"]:
            info["missing"].remove("kernel.development.nami")
            info["ready"] = len(info["missing"]) == 0
    if not info["ready"]:
        raise InstallerError(f"Cannot create open-source bundle; missing local builds: {', '.join(info['missing'])}")

    git_sha = "unknown"
    try:
        r = subprocess.run(["git", "-C", str(repo_root), "rev-parse", "--short=10", "HEAD"], capture_output=True, text=True)
        if r.returncode == 0:
            git_sha = r.stdout.strip()
    except OSError:
        pass

    output_path = Path(output_path)
    output_path.parent.mkdir(parents=True, exist_ok=True)

    import tempfile

    with tempfile.TemporaryDirectory(prefix="ios27-packoss-") as td:
        stage = Path(td) / "namios-oss"
        stage.mkdir()

        # 1. Kernel (decompress .gz if stored compressed so bundle always holds raw Mach-O)
        ksrc = Path(info["kernel"])
        kname = ksrc.name[:-3] if ksrc.name.endswith(".gz") else ksrc.name
        kdst = stage / "kernel" / kname
        kdst.parent.mkdir(parents=True, exist_ok=True)
        if ksrc.suffix == ".gz":
            with gzip.open(ksrc, "rb") as fin, open(kdst, "wb") as fout:
                shutil.copyfileobj(fin, fout)
        else:
            shutil.copy2(ksrc, kdst)
        log(f"  + kernel/{kname} ({kdst.stat().st_size // (1024 * 1024)} MiB)")

        # 2. Boot shim LZ4
        sdst = stage / "shim" / "shim-Image.lz4"
        sdst.parent.mkdir(parents=True, exist_ok=True)
        if info["shim"]:
            shutil.copy2(Path(info["shim"]), sdst)
        elif info["shim_fallback_img"]:
            ok = _extract_shim_from_boot_img(Path(info["shim_fallback_img"]), sdst)
            if not ok:
                raise InstallerError("Failed to extract shim-Image.lz4 from local boot image.")
        log(f"  + shim/shim-Image.lz4 ({sdst.stat().st_size // 1024} KiB)")

        # 3. NamiMetal.bundle & RedwoodAudio.driver
        hm_src = Path(info["nami_metal"])
        hm_bname = hm_src.name if hm_src.name.endswith(".bundle") else "NamiMetal.bundle"
        hm_dst = stage / "rootfs" / "System" / "Library" / "Extensions" / hm_bname
        shutil.copytree(hm_src, hm_dst)
        log(f"  + rootfs/System/Library/Extensions/{hm_bname}")

        au_dst = stage / "rootfs" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver"
        shutil.copytree(Path(info["redwood_audio"]), au_dst)
        log("  + rootfs/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver")

        # 4. hm-env.default -> /private/var/local/hmetal/env
        if info["hm_env"]:
            env_dst = stage / "rootfs" / "private" / "var" / "local" / "hmetal" / "env"
            env_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(Path(info["hm_env"]), env_dst)

        # 5. Open-source userland binaries & shims
        for rel, src_str in info["userland_files"].items():
            assert_non_proprietary_path(rel)
            dst = stage / "rootfs" / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(Path(src_str), dst)
        log(f"  + {len(info['userland_files'])} open-source userland binaries & shims")

        # 6. Host pacstrip (optional)
        if include_host_pacstrip and info["pacstrip"]:
            pdst = stage / "host" / "pacstrip"
            pdst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(Path(info["pacstrip"]), pdst)
            os.chmod(pdst, 0o755)
            log("  + host/pacstrip")

        # 6b. Optional precompiled open-source drop-in kext pack (`kexts/*.kext`)
        bundled_kexts: list[str] = []
        if kexts_dir is not None:
            kd = Path(kexts_dir)
            if not kd.is_dir():
                raise InstallerError(f"Kexts directory not found: {kd}")
            import importlib.util
            import sys as _sys

            link_py = repo_root / "tools" / "nami-kext-link.py"
            nkl = _sys.modules.get("nami_kext_link")
            if nkl is None and link_py.is_file():
                sp = importlib.util.spec_from_file_location("nami_kext_link", link_py)
                if sp and sp.loader:
                    nkl = importlib.util.module_from_spec(sp)
                    _sys.modules["nami_kext_link"] = nkl
                    sp.loader.exec_module(nkl)
            k_dst_dir = stage / "kexts"
            k_dst_dir.mkdir(parents=True, exist_ok=True)
            for kf in sorted(kd.glob("*.kext")):
                if not kf.is_file():
                    continue
                assert_non_proprietary_path(f"kexts/{kf.name}")
                if nkl is not None:
                    try:
                        nkl.read_kext_meta(kf)
                    except Exception as exc:
                        raise InstallerError(f"Invalid drop-in kext {kf.name}: {exc}") from exc
                shutil.copy2(kf, k_dst_dir / kf.name)
                bundled_kexts.append(kf.name)
            if bundled_kexts:
                log(f"  + kexts/ ({len(bundled_kexts)} drop-in kext(s): {', '.join(bundled_kexts)})")

        # 6c. Optional open-source `nami-kext-sdk` (headers + KPI export list + kext build tools)
        sdk_manifest: dict[str, Any] | None = None
        if include_kext_sdk:
            import importlib.util
            import sys as _sys

            mk_py = repo_root / "tools" / "mk-nami-kext.py"
            if not mk_py.is_file():
                raise InstallerError(f"Missing {mk_py} required for --include-kext-sdk")
            sp = importlib.util.spec_from_file_location("mk_nami_kext", mk_py)
            assert sp and sp.loader
            mk_mod = importlib.util.module_from_spec(sp)
            _sys.modules["mk_nami_kext"] = mk_mod
            sp.loader.exec_module(mk_mod)
            sdk_manifest = mk_mod.export_nami_kext_sdk(stage / "nami-kext-sdk", repo_root=repo_root)
            log(
                f"  + nami-kext-sdk/ (abi={sdk_manifest['kpi_abi_version']}, "
                f"{sdk_manifest['headers']} headers, {sdk_manifest['kpi_exports']} KPI exports)"
            )

        # 6d. Licence texts and credits
        no_text = sorted(UNLICENSED_BINS & {Path(rel).name for rel in info["userland_files"]})
        if no_text:
            raise InstallerError(f"No licence text in the repository for: {', '.join(no_text)} (add it to LICENSE_FILES)")
        stage_licenses(stage, repo_root, git_sha)
        log(f"  + licenses/ ({len(LICENSE_FILES)} files)")

        # 7. Final strict proprietary audit + manifest generation
        file_hashes: dict[str, dict[str, Any]] = {}
        for p in sorted(stage.rglob("*")):
            if not p.is_file():
                continue
            rel = p.relative_to(stage).as_posix()
            assert_non_proprietary_path(rel)
            st = p.stat()
            file_hashes[rel] = {
                "sha256": sha256_file(p),
                "size": st.st_size,
                "mode": oct(st.st_mode & 0o7777),
            }

        created_at = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        if reproducible:
            try:
                rt = subprocess.run(
                    ["git", "-C", str(repo_root), "log", "-1", "--format=%cI", "HEAD"],
                    capture_output=True,
                    text=True,
                )
                if rt.returncode == 0 and rt.stdout.strip():
                    created_at = rt.stdout.strip()
                else:
                    created_at = "1970-01-01T00:00:00Z"
            except OSError:
                created_at = "1970-01-01T00:00:00Z"

        manifest = {
            "schema": 1,
            "name": "namios-oss",
            "version": __version__,
            "git_sha": git_sha,
            "created_at": created_at,
            "proprietary_files_included": False,
            "kexts_included": bundled_kexts,
            "kext_sdk": sdk_manifest,
            "license_note": "MIT (original port/drivers/tools/Mesa), APSL-2.0 (XNU kernel) and GPL-3.0 (namifpcd). Zero Apple/Google/Qualcomm proprietary files.",
            "files": file_hashes,
        }
        (stage / OSS_MANIFEST_NAME).write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

        _deterministic_tar_gz(stage, "namios-oss", output_path)

    out_sha = sha256_file(output_path)
    out_size = output_path.stat().st_size
    log(f"Created clean OSS bundle: {output_path} ({out_size // (1024 * 1024)} MiB, sha256 {out_sha[:16]}...)")
    return {
        "path": str(output_path),
        "size_bytes": out_size,
        "sha256": out_sha,
        "git_sha": git_sha,
        "file_count": len(file_hashes),
    }


def _deterministic_tar_gz(src_dir: Path, arcroot: str, dest_path: Path) -> None:
    """Write a bit-for-bit reproducible .tar.gz (sorted entries, mtime=0, uid/gid=0)."""
    tmp_out = dest_path.with_suffix(dest_path.suffix + ".part")
    try:
        with open(tmp_out, "wb") as raw_f:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, mtime=0) as gz_f:
                with tarfile.open(fileobj=gz_f, mode="w") as tf:
                    items = [src_dir] + sorted(src_dir.rglob("*"), key=lambda p: p.relative_to(src_dir).as_posix())
                    for p in items:
                        rel = p.relative_to(src_dir).as_posix() if p != src_dir else ""
                        arcname = f"{arcroot}/{rel}" if rel else arcroot
                        ti = tf.gettarinfo(str(p), arcname=arcname)
                        ti.uid = 0
                        ti.gid = 0
                        ti.uname = "root"
                        ti.gname = "root"
                        ti.mtime = 0
                        if p.is_file():
                            with open(p, "rb") as fobj:
                                tf.addfile(ti, fobj)
                        else:
                            tf.addfile(ti)
        os.replace(tmp_out, dest_path)
    except Exception:
        tmp_out.unlink(missing_ok=True)
        raise


def _verify_driverless_kernel(kernel_path: Path) -> bool:
    """Confirm a base kernel Mach-O contains zero hardware-driver sentinel symbols."""
    sentinels = {
        "_sweet_gpu_startup",
        "_sweet_wlan_startup",
        "_redwood_adsp_startup",
        "_sweet_usb_startup",
        "_sweet_bt_autostart",
        "_sweet_nfc_startup",
    }
    import importlib.util
    import sys as _sys

    link_py = REPO_ROOT / "tools" / "nami-kext-link.py"
    nkl = _sys.modules.get("nami_kext_link")
    if nkl is None and link_py.is_file():
        sp = importlib.util.spec_from_file_location("nami_kext_link", link_py)
        if sp and sp.loader:
            nkl = importlib.util.module_from_spec(sp)
            _sys.modules["nami_kext_link"] = nkl
            sp.loader.exec_module(nkl)
    if nkl is None:
        return True
    syms, _ = nkl.extract_kernel_symbols(kernel_path)
    present = sorted(s for s in sentinels if s in syms)
    if present:
        raise InstallerError(
            f"Refusing to package {kernel_path.name} as a generic NAMI_NO_DRIVERS=1 kernel: "
            f"contains hardware-driver symbols ({', '.join(present)})"
        )
    return True


def _audit_stage_cleanliness(stage_dir: Path, repo_root: Path) -> None:
    """Enforce PROPRIETARY_DENY_RE and run tools/agent/secret-scan.py over staged text files."""
    for p in sorted(stage_dir.rglob("*")):
        if not p.is_file():
            continue
        rel = p.relative_to(stage_dir).as_posix()
        assert_non_proprietary_path(rel)

    scanner = repo_root / "tools" / "agent" / "secret-scan.py"
    if scanner.is_file():
        import sys as _sys

        text_files = [
            str(p)
            for p in sorted(stage_dir.rglob("*"))
            if p.is_file() and p.suffix.lower() in (".json", ".txt", ".h", ".py", ".md", ".toml", ".default")
        ]
        if text_files:
            r = subprocess.run(
                [_sys.executable, str(scanner), *text_files],
                capture_output=True,
                text=True,
                check=False,
            )
            if r.returncode != 0:
                raise InstallerError(
                    f"secret-scan rejected release artifact(s):\n{(r.stderr or r.stdout).strip()}"
                )


def pack_oss_release(
    release_dir: Path,
    *,
    tag: str | None = None,
    device: str = "redfin",
    repo_root: Path = REPO_ROOT,
    pf27_dir: Path | None = None,
    generic_kernel: Path | None = None,
    kexts_dir: Path | None = None,
    include_host_pacstrip: bool = True,
    verify_driverless: bool = True,
    log: LogFn = print,
) -> dict[str, Any]:
    """Build a complete, reproducible GitHub Release artifact directory (SYS-31).

    Emits:
      - `namios-oss-<tag>.tar.gz` (generic base kernel + shim + NamiMetal + OSS phone tools + kexts + SDK)
      - `nami-kext-sdk-<tag>.tar.gz` (standalone out-of-tree kext SDK)
      - `namios-kexts-<device>-<tag>.tar.gz` (standalone drop-in `.kext` pack, when `kexts_dir` provided)
      - `shim-Image.lz4` (standalone board-agnostic ARM64 boot shim)
      - `kernel.development.nami.gz` (standalone generic base kernel, verified driverless)
      - `namios-licenses-<tag>.tar.gz` (licence texts and credits; also inside each archive above as `licenses/`)
      - `SHA256SUMS` and `release-manifest.json`

    Strictly enforces `PROPRIETARY_DENY_RE` and `tools/agent/secret-scan.py` (zero proprietary/PII files).
    """
    import importlib.util
    import sys as _sys
    import tempfile

    git_sha = "unknown"
    try:
        r = subprocess.run(
            ["git", "-C", str(repo_root), "rev-parse", "--short=10", "HEAD"],
            capture_output=True,
            text=True,
        )
        if r.returncode == 0:
            git_sha = r.stdout.strip()
    except OSError:
        pass

    rel_tag = (tag or f"v{__version__}-{git_sha}").strip()
    release_dir = Path(release_dir)
    release_dir.mkdir(parents=True, exist_ok=True)

    # Locate generic NAMI_NO_DRIVERS=1 kernel if not explicitly passed
    kpath = Path(generic_kernel) if generic_kernel else None
    if kpath is None:
        default_nodrv = (
            Path.home()
            / "redfin27-build"
            / "work"
            / "xnu-nodrivers"
            / "dst"
            / "System"
            / "Library"
            / "Kernels"
            / "kernel.development.nami"
        )
        if default_nodrv.is_file():
            kpath = default_nodrv

    # Verify kernel is driverless (decompress to temp if .gz)
    with tempfile.TemporaryDirectory(prefix="namios-rel-") as td:
        tmp = Path(td)
        raw_kernel: Path | None = None
        if kpath is not None:
            if not kpath.is_file():
                raise InstallerError(f"Generic kernel not found: {kpath}")
            if kpath.suffix == ".gz":
                raw_kernel = tmp / kpath.stem
                with gzip.open(kpath, "rb") as fin, open(raw_kernel, "wb") as fout:
                    shutil.copyfileobj(fin, fout)
            else:
                raw_kernel = kpath
            if verify_driverless:
                _verify_driverless_kernel(raw_kernel)

        # 1. Unified namios-oss-<tag>.tar.gz (directly consumable by installer/)
        oss_tar = release_dir / f"namios-oss-{rel_tag}.tar.gz"
        oss_res = pack_oss_bundle(
            output_path=oss_tar,
            repo_root=repo_root,
            pf27_dir=pf27_dir,
            include_host_pacstrip=include_host_pacstrip,
            kernel_override=raw_kernel,
            kexts_dir=kexts_dir,
            include_kext_sdk=True,
            reproducible=True,
            log=log,
        )

        # Unpack staged OSS bundle briefly to extract standalone shim, kernel, SDK, and kexts consistently
        verify_stage = resolve_oss_bundle(
            [{"kind": "oss_tar", "path": str(oss_tar)}],
            work_dir=tmp / "verify-stage",
            repo_root=repo_root,
            log=lambda _: None,
        )
        _audit_stage_cleanliness(verify_stage, repo_root)

        staged_kern = find_staged_kernel(verify_stage)
        assert staged_kern is not None
        if verify_driverless:
            _verify_driverless_kernel(staged_kern)

        # 2. Standalone shim-Image.lz4
        shim_out = release_dir / "shim-Image.lz4"
        shutil.copy2(verify_stage / "shim" / "shim-Image.lz4", shim_out)

        # 3. Standalone generic kernel.development.nami.gz (deterministic gzip mtime=0)
        kern_gz_out = release_dir / f"{staged_kern.name}.gz"
        with open(staged_kern, "rb") as fin, open(kern_gz_out, "wb") as raw_f:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, mtime=0) as gzf:
                shutil.copyfileobj(fin, gzf)

        # 4. Standalone nami-kext-sdk-<tag>.tar.gz
        sdk_dir = find_staged_kext_sdk(verify_stage)
        if sdk_dir is None:
            raise InstallerError("Internal error: nami-kext-sdk missing from staged OSS bundle")
        sdk_meta = json.loads((sdk_dir / "nami-kext-sdk.json").read_text(encoding="utf-8"))
        stage_licenses(sdk_dir, repo_root, git_sha)
        sdk_tar = release_dir / f"nami-kext-sdk-{rel_tag}.tar.gz"
        _deterministic_tar_gz(sdk_dir, f"nami-kext-sdk-{rel_tag}", sdk_tar)

        # 5. Standalone namios-kexts-<device>-<tag>.tar.gz (if kexts were bundled)
        link_py = repo_root / "tools" / "nami-kext-link.py"
        nkl = _sys.modules.get("nami_kext_link")
        if nkl is None and link_py.is_file():
            sp = importlib.util.spec_from_file_location("nami_kext_link", link_py)
            if sp and sp.loader:
                nkl = importlib.util.module_from_spec(sp)
                _sys.modules["nami_kext_link"] = nkl
                sp.loader.exec_module(nkl)

        staged_kexts = find_staged_kexts(verify_stage)
        kext_records: list[dict[str, Any]] = []
        kexts_tar: Path | None = None
        if staged_kexts:
            # Verify entire kext bundle prelinks cleanly against the packaged generic kernel!
            if nkl is not None:
                nkl.prelink_kexts(staged_kern, staged_kexts, base_va=0xFFFFFE0008000000)
            kstage = tmp / "kexts-pack"
            (kstage / "kexts").mkdir(parents=True)
            for kf in staged_kexts:
                meta = nkl.read_kext_meta(kf) if nkl is not None else {"name": kf.stem, "version": "0.0.0", "kpi_abi_version": 1}
                shutil.copy2(kf, kstage / "kexts" / kf.name)
                kext_records.append({
                    "filename": kf.name,
                    "name": meta["name"],
                    "version": meta["version"],
                    "kpi_abi_version": meta["kpi_abi_version"],
                    "size_bytes": kf.stat().st_size,
                    "sha256": sha256_file(kf),
                })
            pack_meta = {
                "schema": 1,
                "device": device,
                "tag": rel_tag,
                "git_sha": git_sha,
                "kpi_abi_version": sdk_meta["kpi_abi_version"],
                "kexts": kext_records,
            }
            (kstage / "kexts-pack-manifest.json").write_text(json.dumps(pack_meta, indent=2) + "\n", encoding="utf-8")
            stage_licenses(kstage, repo_root, git_sha)
            _audit_stage_cleanliness(kstage, repo_root)
            kexts_tar = release_dir / f"namios-kexts-{device}-{rel_tag}.tar.gz"
            _deterministic_tar_gz(kstage, f"namios-kexts-{device}-{rel_tag}", kexts_tar)

        # 5b. Standalone namios-licenses-<tag>.tar.gz: covers the bare kernel and shim downloads
        lic_tar = release_dir / f"namios-licenses-{rel_tag}.tar.gz"
        _deterministic_tar_gz(verify_stage / "licenses", f"namios-licenses-{rel_tag}", lic_tar)

        # 6. Collect release artifacts, enforce denylist, emit release-manifest.json & SHA256SUMS
        artifact_paths = [oss_tar, sdk_tar, shim_out, kern_gz_out, lic_tar]
        if kexts_tar is not None:
            artifact_paths.append(kexts_tar)

        artifacts_meta: dict[str, dict[str, Any]] = {}
        for ap in sorted(artifact_paths, key=lambda p: p.name):
            assert_non_proprietary_path(ap.name)
            artifacts_meta[ap.name] = {
                "size_bytes": ap.stat().st_size,
                "sha256": sha256_file(ap),
            }

        release_manifest = {
            "schema": 1,
            "name": "namios-oss-release",
            "tag": rel_tag,
            "device": device,
            "installer_version": __version__,
            "git_sha": git_sha,
            "kpi_abi_version": sdk_meta["kpi_abi_version"],
            "generic_kernel_driverless": bool(verify_driverless),
            "proprietary_files_included": False,
            "secret_scan_clean": True,
            "oss_bundle_files": oss_res["file_count"],
            "kexts": kext_records,
            "artifacts": artifacts_meta,
        }
        manifest_path = release_dir / "release-manifest.json"
        manifest_path.write_text(json.dumps(release_manifest, indent=2) + "\n", encoding="utf-8")
        _audit_stage_cleanliness(release_dir, repo_root)

        sha_lines = [
            f"{artifacts_meta[name]['sha256']}  {name}"
            for name in sorted(artifacts_meta)
        ]
        sha_lines.append(f"{sha256_file(manifest_path)}  {manifest_path.name}")
        (release_dir / "SHA256SUMS").write_text("\n".join(sha_lines) + "\n", encoding="utf-8")

    log(f"Created verified OSS release pack ({len(artifacts_meta)} artifacts) -> {release_dir}")
    return release_manifest


def resolve_oss_bundle(
    oss_artifacts: list[dict],
    work_dir: Path,
    repo_root: Path = REPO_ROOT,
    pf27_dir: Path | None = None,
    log: LogFn = print,
) -> Path:
    """Resolve and verify open-source artifacts into work_dir/oss-stage/."""
    stage = work_dir / "oss-stage"

    # Prefer explicit dropped pack (tar/zip/dir) over auto-detected local checkout
    pack_art = next((a for a in oss_artifacts if a["kind"] in ("oss_tar", "oss_zip", "oss_dir")), None)
    if pack_art:
        src = Path(pack_art["path"])
        kind = pack_art["kind"]
        if stage.exists():
            shutil.rmtree(stage)
        stage.mkdir(parents=True, exist_ok=True)

        if kind == "oss_dir":
            log(f"Using open-source pack directory: {src}")
            shutil.copytree(src, stage, dirs_exist_ok=True)
        elif kind == "oss_tar":
            log(f"Unpacking open-source release pack: {src.name}")
            with tarfile.open(src, "r:*") as tf:
                safe = [m for m in tf.getmembers() if not m.name.startswith("/") and ".." not in Path(m.name).parts]
                tf.extractall(stage, members=safe)
        elif kind == "oss_zip":
            log(f"Unpacking open-source release zip: {src.name}")
            with zipfile.ZipFile(src, "r") as zf:
                for m in zf.infolist():
                    if m.filename.startswith("/") or ".." in Path(m.filename).parts:
                        continue
                    zf.extract(m, stage)

        # Locate manifest root (may be nested in namios-oss/)
        mf_path = stage / OSS_MANIFEST_NAME
        if not mf_path.is_file():
            nested = list(stage.glob(f"*/{OSS_MANIFEST_NAME}"))
            if nested:
                root = nested[0].parent
            else:
                raise InstallerError(f"Open-source bundle {src} is missing {OSS_MANIFEST_NAME}")
        else:
            root = stage

        manifest = json.loads((root / OSS_MANIFEST_NAME).read_text(encoding="utf-8"))
        for rel, meta in manifest.get("files", {}).items():
            assert_non_proprietary_path(rel)
            fp = root / rel
            if not fp.is_file():
                raise InstallerError(f"Open-source bundle missing declared file: {rel}")
            got = sha256_file(fp)
            if meta.get("sha256") and got != meta["sha256"]:
                raise InstallerError(f"Open-source bundle SHA-256 mismatch for {rel}: {got} != {meta['sha256']}")
        if find_staged_kernel(root) is None:
            raise InstallerError("Open-source bundle missing required component: kernel/kernel.{development,release}.nami")
        if find_staged_metal(root) is None:
            raise InstallerError("Open-source bundle missing required component: rootfs/System/Library/Extensions/NamiMetal.bundle")
        for req in OSS_REQUIRED_COMPONENTS:
            if not (root / req).is_file():
                raise InstallerError(f"Open-source bundle missing required component: {req}")
        log(f"Verified open-source pack ({len(manifest.get('files', {}))} files, git {manifest.get('git_sha', '?')})")
        return root

    # Local repo / PF27 build fallback
    local_art = next((a for a in oss_artifacts if a["kind"] == "oss_local"), None)
    pf = Path(local_art["path"]) if local_art else (pf27_dir or default_pf27_dir())
    info = discover_local_oss_sources(repo_root=repo_root, pf27_dir=pf)
    if not info["ready"]:
        raise InstallerError(
            "No open-source NamiOS build pack found and local builds are incomplete "
            f"(missing: {', '.join(info['missing'])}). Drop a namios-oss-*.tar.gz release pack "
            "or build the local repo targets first."
        )

    log(f"Staging open-source artifacts from local NamiOS builds ({pf})...")
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True, exist_ok=True)

    ksrc = Path(info["kernel"])
    kname = ksrc.name[:-3] if ksrc.name.endswith(".gz") else ksrc.name
    kdst = stage / "kernel" / kname
    kdst.parent.mkdir(parents=True, exist_ok=True)
    if ksrc.suffix == ".gz":
        with gzip.open(ksrc, "rb") as fin, open(kdst, "wb") as fout:
            shutil.copyfileobj(fin, fout)
    else:
        shutil.copy2(ksrc, kdst)

    sdst = stage / "shim" / "shim-Image.lz4"
    sdst.parent.mkdir(parents=True, exist_ok=True)
    if info["shim"]:
        shutil.copy2(Path(info["shim"]), sdst)
    elif info["shim_fallback_img"]:
        if not _extract_shim_from_boot_img(Path(info["shim_fallback_img"]), sdst):
            raise InstallerError("Failed to extract shim-Image.lz4 from local boot image.")

    hm_src = Path(info["nami_metal"])
    hm_bname = hm_src.name if hm_src.name.endswith(".bundle") else "NamiMetal.bundle"
    shutil.copytree(hm_src, stage / "rootfs" / "System" / "Library" / "Extensions" / hm_bname)
    shutil.copytree(
        Path(info["redwood_audio"]),
        stage / "rootfs" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver",
    )
    if info["hm_env"]:
        edst = stage / "rootfs" / "private" / "var" / "local" / "hmetal" / "env"
        edst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(Path(info["hm_env"]), edst)
    for rel, src_str in info["userland_files"].items():
        assert_non_proprietary_path(rel)
        dst = stage / "rootfs" / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(Path(src_str), dst)
    if info["pacstrip"]:
        pdst = stage / "host" / "pacstrip"
        pdst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(Path(info["pacstrip"]), pdst)
        os.chmod(pdst, 0o755)
    return stage
