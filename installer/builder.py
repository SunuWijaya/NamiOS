"""End-to-end rootless NamiOS build pipeline (APFS rootfs + AVB boot.img + TWRP ZIP).

Reuses the battle-tested repository tools (tools/mkapfs.py, tools/mkadt.py, tools/mkpayload.py,
tools/launchd-fips-noverify.py, tools/ios27root/gen-launchd-plist.py, tools/dsc-relink.py,
tools/pacstrip/pacstrip.c, tools/agent/vendor/{mkbootimg,avb}) while orchestrating all user-supplied
proprietary inputs completely outside git.
"""

from __future__ import annotations

import concurrent.futures
import datetime
import gzip
import hashlib
import importlib
import importlib.util
import json
import os
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from . import InstallerError, REPO_ROOT, __version__
from .catalog import (
    ACTIVE_DEVICE,
    BOOT_AVB_SALT,
    BOOT_HEADER_CMDLINE,
    BOOT_HEADER_VERSION,
    BOOT_OS_PATCH_LEVEL,
    BOOT_OS_VERSION,
    BOOT_PARTITION_SIZE,
    DEFAULT_ADT_CONFIG,
    DeviceProfile,
    IOS_BUILD,
    IOS_VERSION,
    build_cmdline,
    find_executable,
)
from .extract import extract_ipsw_main, extract_ipsw_touchid_sources, extract_pixel_firmware
from .kext_select import select_device_kexts
from .oss_pack import (
    TOYBOX_LINKS,
    ensure_pacstrip,
    find_staged_kernel,
    find_staged_kext_sdk,
    find_staged_kexts,
    resolve_oss_bundle,
    sha256_file,
)
from .scanner import scan_inputs
from .sparse import raw_to_sparse
from .twrp import build_twrp_zip

LogFn = Callable[[str], None]
StageFn = Callable[[str, int, str], None]  # (stage_id, overall_percent, detail)


@dataclass
class BuildConfig:
    input_dir: Path
    output_dir: Path
    work_dir: Path
    partition_name: str = "userdata"  # "userdata" (single-boot default) or "ios27"
    apfs_size_gb: int = 36
    enable_touchid: bool = True  # auto-downgraded to False if Touch ID IPSW/files not provided
    make_twrp_zip: bool = True
    make_sparse_img: bool = False  # optional rootfs.simg for direct fastboot flash
    keep_raw_apfs: bool = False    # keep 36+ GiB raw .apfs.img alongside TWRP ZIP
    auto_clean: bool = True        # delete work/ temporary files after a successful build
    gzip_level: int = 1
    extra_bootargs: list[str] = field(default_factory=list)
    extra_input_paths: list[Path] = field(default_factory=list)
    kexts_dir: Path | None = None
    kext_paths: list[Path] = field(default_factory=list)
    repo_root: Path = REPO_ROOT
    pf27_dir: Path | None = None
    keep_stage: bool = False
    dtb_path: Path | None = None


def _load_kext_linker(repo_root: Path = REPO_ROOT):
    import importlib.util

    if "nami_kext_link" in sys.modules:
        return sys.modules["nami_kext_link"]
    link_py = repo_root / "tools" / "nami-kext-link.py"
    if not link_py.is_file():
        raise InstallerError(f"Missing required kext prelinker: {link_py}")
    spec = importlib.util.spec_from_file_location("nami_kext_link", link_py)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["nami_kext_link"] = mod
    spec.loader.exec_module(mod)
    return mod


def _is_kext_archive(path: Path) -> bool:
    lname = path.name.lower()
    return path.is_file() and (
        lname.endswith((".tar.gz", ".tgz", ".tar.xz", ".tar.bz2", ".tar", ".zip"))
    )


def _unpack_kext_archive(archive_path: Path, dest_dir: Path) -> list[Path]:
    """Safely extract `*.kext` modules from a kext pack archive (.tar.gz/.tgz/.tar/.zip), verifying manifest SHA-256 if present."""
    if dest_dir.exists():
        shutil.rmtree(dest_dir)
    dest_dir.mkdir(parents=True, exist_ok=True)
    lname = archive_path.name.lower()
    if lname.endswith(".zip"):
        if not zipfile.is_zipfile(archive_path):
            raise InstallerError(f"Not a valid kext pack zip archive: {archive_path}")
        with zipfile.ZipFile(archive_path, "r") as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                parts = Path(info.filename).parts
                if info.filename.startswith("/") or ".." in parts:
                    raise InstallerError(f"Refusing unsafe path in kext archive {archive_path.name}: {info.filename}")
                out = dest_dir / info.filename
                out.parent.mkdir(parents=True, exist_ok=True)
                with zf.open(info, "r") as src, open(out, "wb") as dst:
                    shutil.copyfileobj(src, dst)
    else:
        try:
            with tarfile.open(archive_path, "r:*") as tf:
                for m in tf.getmembers():
                    if not m.isfile():
                        continue
                    parts = Path(m.name).parts
                    if m.name.startswith("/") or ".." in parts:
                        raise InstallerError(f"Refusing unsafe path in kext archive {archive_path.name}: {m.name}")
                    fobj = tf.extractfile(m)
                    if fobj is None:
                        continue
                    out = dest_dir / m.name
                    out.parent.mkdir(parents=True, exist_ok=True)
                    with open(out, "wb") as dst:
                        shutil.copyfileobj(fobj, dst)
        except InstallerError:
            raise
        except Exception as exc:
            raise InstallerError(f"Failed to unpack kext archive {archive_path}: {exc}") from exc

    extracted = sorted(p for p in dest_dir.rglob("*.kext") if p.is_file())
    if not extracted:
        raise InstallerError(f"No *.kext modules found inside archive: {archive_path}")

    # Verify kexts-pack-manifest.json SHA-256 digests when present
    manifests = sorted(dest_dir.rglob("kexts-pack-manifest.json"))
    if manifests:
        mf_path = manifests[0]
        try:
            mf = json.loads(mf_path.read_text(encoding="utf-8"))
        except Exception as exc:
            raise InstallerError(f"Invalid kexts-pack-manifest.json in {archive_path.name}: {exc}") from exc
        by_fname = {p.name: p for p in extracted}
        for rec in mf.get("kexts", []):
            fn = rec.get("filename")
            want_sha = rec.get("sha256")
            if not fn:
                continue
            fp = by_fname.get(fn)
            if fp is None:
                raise InstallerError(f"Kext pack {archive_path.name} missing declared kext: {fn}")
            if want_sha:
                got_sha = sha256_file(fp)
                if got_sha != want_sha:
                    raise InstallerError(
                        f"Kext pack {archive_path.name} SHA-256 mismatch for {fn}: {got_sha} != {want_sha}"
                    )
    return extracted


def collect_dropin_kexts(
    oss_root: Path | None = None,
    slot_artifacts: list[dict[str, Any]] | None = None,
    kexts_dir: Path | None = None,
    kext_paths: list[Path] | None = None,
    work_dir: Path | None = None,
) -> list[Path]:
    """Collect and deduplicate drop-in `.kext` files from OSS pack, inputs slot, `--kexts`, and `--kext`.

    Accepts individual `.kext` files, folders of `*.kext` files, or release kext pack archives
    (`namios-kexts-*.tar.gz` / `.tgz` / `.tar` / `.zip`). Later explicit sources override staged
    OSS kexts with the same filename cleanly.
    """
    unpack_base = (work_dir / "kexts-unpack") if work_dir is not None else None
    unpack_idx = 0

    def _expand_archive(arch: Path) -> list[Path]:
        nonlocal unpack_idx, unpack_base
        if unpack_base is None:
            unpack_base = Path(tempfile.mkdtemp(prefix="namios-kexts-unpack-"))
        unpack_idx += 1
        stem = arch.name.replace("/", "_")
        return _unpack_kext_archive(arch, unpack_base / f"{unpack_idx:02d}-{stem}")

    raw: list[Path] = []
    if oss_root is not None:
        raw.extend(find_staged_kexts(oss_root))
    for art in slot_artifacts or []:
        p = Path(art["path"])
        kind = art.get("kind", "")
        if kind in ("kext_pack_tar", "kext_pack_zip") or _is_kext_archive(p):
            raw.extend(_expand_archive(p))
        elif p.is_file() and p.suffix.lower() == ".kext":
            raw.append(p)
    if kexts_dir is not None:
        kd = Path(kexts_dir)
        if _is_kext_archive(kd):
            raw.extend(_expand_archive(kd))
        elif kd.is_dir():
            raw.extend(sorted(p for p in kd.glob("*.kext") if p.is_file()))
        else:
            raise InstallerError(f"Drop-in kexts directory or archive not found: {kd}")
    for kp in kext_paths or []:
        p = Path(kp)
        if _is_kext_archive(p):
            raw.extend(_expand_archive(p))
        elif p.is_dir():
            raw.extend(sorted(f for f in p.glob("*.kext") if f.is_file()))
        elif p.is_file():
            raw.append(p)
        else:
            raise InstallerError(f"Drop-in kext path not found: {p}")

    # Deduplicate by basename so explicit user kexts cleanly override staged OSS kexts of the same name
    by_name: dict[str, Path] = {}
    for p in raw:
        by_name[p.name] = p
    return [by_name[k] for k in sorted(by_name)]


def validate_kexts_for_kernel(
    kernel_path: Path,
    kext_paths: list[Path],
    repo_root: Path = REPO_ROOT,
    exports_dir: Path | None = None,
    log: LogFn = print,
) -> list[dict[str, Any]]:
    """Pre-validate drop-in `.kext` ABI version and KPI symbols against `kernel_path` before building."""
    if not kext_paths:
        return []
    nkl = _load_kext_linker(repo_root)
    exp = exports_dir
    if exp is None:
        cand = repo_root / "xnu" / "src" / "config"
        if cand.is_dir():
            exp = cand
    try:
        _, info = nkl.prelink_kexts(
            kernel_path=kernel_path,
            kext_paths=[str(p) for p in kext_paths],
            base_va=0xFFFFFE0008800000,
            exports_dir=exp,
        )
    except Exception as exc:
        raise InstallerError(f"Drop-in kext pre-build validation failed: {exc}") from exc
    for k in info["kexts"]:
        log(f"  validated kext {k['name']}@{k['version']} (abi={k['kpi_abi_version']}, {k['relocs']} relocs)")
    return list(info["kexts"])


def clean_work_dir(work_dir: Path, log: LogFn | None = None) -> int:
    """Delete all temporary extracted/cached files inside work_dir. Returns bytes freed."""
    if not work_dir.is_dir():
        return 0
    freed = 0
    for item in list(work_dir.iterdir()):
        try:
            if item.is_dir() and not item.is_symlink():
                for f in item.rglob("*"):
                    if f.is_file() and not f.is_symlink():
                        freed += f.stat().st_size
                shutil.rmtree(item)
            else:
                if item.is_file() and not item.is_symlink():
                    freed += item.stat().st_size
                item.unlink(missing_ok=True)
        except OSError:
            pass
    if log:
        log(f"Cleaned work directory ({freed / (1024**3):.2f} GiB freed)")
    return freed


def dir_size_bytes(path: Path) -> int:
    """Return total apparent file bytes inside a directory (fast, symlink-safe)."""
    if not path.is_dir():
        return 0
    total = 0
    for dp, _dns, fns in os.walk(path):
        for fn in fns:
            try:
                st = os.lstat(os.path.join(dp, fn))
                if stat.S_ISREG(st.st_mode):
                    total += st.st_size
            except OSError:
                pass
    return total


class _ApfsMount:
    """Context manager for rootless apfs-fuse read-only DMG mounts with guaranteed unmount."""

    def __init__(self, dmg: Path, mount_dir: Path, link_dir: Path, tag: str) -> None:
        self.dmg = dmg
        self.mount_dir = mount_dir
        self.link_path = link_dir / f"{tag}.dmg"
        self.mounted = False

    def __enter__(self) -> Path:
        apfs_fuse = find_executable(("apfs-fuse",))
        if not apfs_fuse:
            raise InstallerError("Missing 'apfs-fuse' required to mount Apple APFS DMGs rootlessly.")
        self.mount_dir.mkdir(parents=True, exist_ok=True)
        # Symlink without commas so FUSE -o option parsing never breaks on iPhone12,3 paths
        if self.link_path.exists() or self.link_path.is_symlink():
            self.link_path.unlink()
        os.symlink(self.dmg.resolve(), self.link_path)
        r = subprocess.run([apfs_fuse, str(self.link_path), str(self.mount_dir)], capture_output=True, text=True)
        if r.returncode != 0:
            raise InstallerError(f"apfs-fuse failed for {self.dmg.name}: {r.stderr.strip()}")
        self.mounted = True
        root_sub = self.mount_dir / "root"
        return root_sub if root_sub.is_dir() else self.mount_dir

    def __exit__(self, *_exc: object) -> None:
        if self.mounted:
            for cmd in (["fusermount3", "-u", str(self.mount_dir)], ["fusermount", "-u", str(self.mount_dir)]):
                if shutil.which(cmd[0]):
                    r = subprocess.run(cmd, capture_output=True)
                    if r.returncode == 0:
                        break
            self.mounted = False
        self.link_path.unlink(missing_ok=True)


def _run(cmd: list[str], log: LogFn, env: dict[str, str] | None = None, cwd: Path | None = None) -> str:
    proc = subprocess.run(cmd, capture_output=True, text=True, env=env, cwd=str(cwd) if cwd else None)
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout or "").strip()[-2000:]
        raise InstallerError(f"Command failed ({proc.returncode}): {' '.join(cmd)}\n{err}")
    return proc.stdout


def _record_tree_manifest(src_dir: Path, prefix: str, manifest_path: Path) -> None:
    prefix = prefix.strip("/")
    with open(manifest_path, "a", encoding="utf-8", errors="surrogateescape") as out:
        if not prefix:
            st = os.lstat(src_dir)
            out.write(f"{st.st_mode:o}\t{st.st_uid}\t{st.st_gid}\t.\n")
        for dp, dns, fns in os.walk(src_dir):
            for nm in dns + fns:
                p = os.path.join(dp, nm)
                rel = os.path.relpath(p, src_dir)
                if rel == ".fseventsd" or rel.startswith(".fseventsd/"):
                    continue
                full_rel = f"{prefix}/{rel}" if prefix else rel
                try:
                    st = os.lstat(p)
                except OSError:
                    continue
                out.write(f"{st.st_mode:o}\t{st.st_uid}\t{st.st_gid}\t{full_rel}\n")


_PRESERVED_DIR_MODES: dict[str, int] = {
    "private/var/local/hmetal/cache": 0o1777,
    "private/var/db/hakios-metal-cache": 0o1777,
}


def _record_fixed_tree_manifest(src_dir: Path, root_dir: Path, manifest_path: Path, uid: int = 0, gid: int = 0) -> None:
    lines: list[str] = []
    for dp, dns, fns in os.walk(src_dir):
        for nm in dns:
            p = Path(dp) / nm
            rel = p.relative_to(root_dir).as_posix()
            dmode = _PRESERVED_DIR_MODES.get(rel, 0o755)
            lines.append(f"{stat.S_IFDIR | dmode:o}\t{uid}\t{gid}\t{rel}\n")
        for nm in fns:
            p = Path(dp) / nm
            rel = p.relative_to(root_dir).as_posix()
            if p.is_symlink():
                lines.append(f"{stat.S_IFLNK | 0o777:o}\t{uid}\t{gid}\t{rel}\t{os.readlink(p)}\n")
            else:
                mode = p.stat().st_mode & 0o7777
                if rel.endswith("/namictl"):
                    mode = 0o4755
                lines.append(f"{stat.S_IFREG | mode:o}\t{uid}\t{gid}\t{rel}\n")
    with open(manifest_path, "a", encoding="utf-8", errors="surrogateescape") as out:
        out.writelines(lines)


def _inst_dir(root: Path, manifest: Path, uid: int, gid: int, mode: int, *rels: str) -> None:
    with open(manifest, "a", encoding="utf-8", errors="surrogateescape") as mf:
        for rel in rels:
            rel_clean = rel.strip("/")
            d = root / rel_clean
            d.mkdir(parents=True, exist_ok=True)
            os.chmod(d, 0o755)
            mf.write(f"{stat.S_IFDIR | mode:o}\t{uid}\t{gid}\t{rel_clean}\n")


def _inst_file_bytes(root: Path, manifest: Path, uid: int, gid: int, mode: int, rel: str, data: bytes) -> None:
    rel_clean = rel.strip("/")
    dst = root / rel_clean
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(data)
    os.chmod(dst, mode | 0o600)
    with open(manifest, "a", encoding="utf-8", errors="surrogateescape") as mf:
        mf.write(f"{stat.S_IFREG | mode:o}\t{uid}\t{gid}\t{rel_clean}\n")


def _inst_symlink(root: Path, manifest: Path, target: str, rel: str) -> None:
    rel_clean = rel.strip("/")
    dst = root / rel_clean
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    os.symlink(target, dst)
    with open(manifest, "a", encoding="utf-8", errors="surrogateescape") as mf:
        mf.write(f"{stat.S_IFLNK | 0o777:o}\t0\t0\t{rel_clean}\t{target}\n")


def _pacstrip_all_machos(root: Path, pacstrip: Path, log: LogFn) -> int:
    """Rewrite all standalone arm64e Mach-O binaries in rootfs + Cryptexes in parallel."""
    targets: list[tuple[Path, os.stat_result]] = []
    seen_inodes: set[tuple[int, int]] = set()

    for dp, _dns, fns in os.walk(root):
        for fn in fns:
            if fn.startswith("dyld_shared_cache_arm64e"):
                continue
            p = Path(dp) / fn
            try:
                st = os.lstat(p)
            except OSError:
                continue
            if not stat.S_ISREG(st.st_mode) or st.st_size < 4096:
                continue
            ino = (st.st_dev, st.st_ino)
            if ino in seen_inodes:
                continue
            try:
                with open(p, "rb") as f:
                    hdr = f.read(12)
            except OSError:
                continue
            if len(hdr) < 12:
                continue
            magic, cputype, cpusub = struct.unpack_from("<III", hdr, 0)
            if magic == 0xFEEDFACF and cputype == 0x0100000C and (cpusub & 0xFF) == 2:
                seen_inodes.add(ino)
                targets.append((p, st))

    def strip_one(item: tuple[Path, os.stat_result]) -> tuple[bool, Path, str]:
        p, st = item
        tmp = p.with_name(p.name + ".pacstrip")
        r = subprocess.run([str(pacstrip), "macho", str(p), str(tmp)], capture_output=True, text=True)
        if r.returncode != 0:
            tmp.unlink(missing_ok=True)
            return (False, p, r.stderr.strip())
        data = tmp.read_bytes()
        with open(p, "r+b") as dst:
            dst.write(data)
            dst.truncate(len(data))
        tmp.unlink(missing_ok=True)
        os.chmod(p, (st.st_mode & 0o7777) | 0o600)
        return (True, p, "")

    ok = 0
    fails: list[tuple[Path, str]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        for success, p, err in ex.map(strip_one, targets):
            if success:
                ok += 1
            else:
                fails.append((p, err))

    log(f"  pacstrip macho: {ok}/{len(targets)} arm64e binaries stripped ({len(fails)} failed)")
    if fails:
        preview = "\n".join(f"  {p}: {e}" for p, e in fails[:10])
        raise InstallerError(f"pacstrip failed on {len(fails)} Mach-O binary(ies):\n{preview}")
    return ok


def _prepare_touchid_files(
    touchid_sources: dict[str, Path],
    main_dsc_dir: Path,
    deployed_launchd_plist: Path,
    work_dir: Path,
    pacstrip: Path,
    repo_root: Path,
    log: LogFn,
) -> tuple[Path, Path]:
    """Produce (libBKDM1.dylib, alt_launchd.plist) for Touch ID (FS-07: sweetdsc=6)."""
    out_dir = work_dir / "touchid-stage"
    out_dir.mkdir(parents=True, exist_ok=True)
    out_dylib = out_dir / "libBKDM1.dylib"
    out_plist = out_dir / "launchd.plist"

    if "libbkdm1" in touchid_sources and "mesa_plist" in touchid_sources:
        shutil.copy2(touchid_sources["libbkdm1"], out_dylib)
        gen_plist = repo_root / "tools" / "ios27root" / "gen-launchd-plist.py"
        _run(
            [
                sys.executable,
                "-I",
                str(gen_plist),
                "--add-mesa",
                str(deployed_launchd_plist),
                str(touchid_sources["mesa_plist"]),
                str(out_plist),
            ],
            log,
        )
        return out_dylib, out_plist

    # Full iPhone14,6 24C69 IPSW path: mount SystemOS + OS, strip SE DSC, dsc-relink libBKDM1, sign, extract mesa job
    ldid = find_executable(("ldid",))
    if not ldid:
        raise InstallerError("Missing 'ldid' required to ad-hoc sign relinked libBKDM1.dylib for Touch ID.")

    se_dsc_stripped = work_dir / "dsc-touchid-stripped"
    mesa_job_path = out_dir / "com.apple.biometrickitd.mesa.plist"

    with tempfile.TemporaryDirectory(prefix="ios27-tid-mnt-") as mnt_base_s:
        mnt_base = Path(mnt_base_s)
        if not (se_dsc_stripped / "dyld_shared_cache_arm64e").is_file():
            se_dsc_stripped.mkdir(parents=True, exist_ok=True)
            with _ApfsMount(touchid_sources["sysos_dmg"], mnt_base / "se-sys", mnt_base, "se-sys") as se_sys:
                dsc_src = se_sys / "System" / "Library" / "Caches" / "com.apple.dyld"
                subcaches = sorted(str(p) for p in dsc_src.glob("dyld_shared_cache_arm64e*"))
                if not subcaches:
                    raise InstallerError("Touch ID IPSW SystemOS DMG does not contain dyld_shared_cache_arm64e*")
                log(f"  stripping Touch ID IPSW DSC ({len(subcaches)} files) for libBKDM1.dylib...")
                _run([str(pacstrip), "cache", str(se_dsc_stripped), *subcaches], log)

        # Extract com.apple.biometrickitd.mesa job from Touch ID IPSW stock launchd.plist
        if not mesa_job_path.is_file():
            with _ApfsMount(touchid_sources["os_dmg"], mnt_base / "se-os", mnt_base, "se-os") as se_os:
                se_lp = se_os / "System" / "Library" / "xpc" / "launchd.plist"
                with open(se_lp, "rb") as f:
                    d = plistlib.load(f)
                mesa_job = d.get("LaunchDaemons", {}).get("/System/Library/LaunchDaemons/com.apple.biometrickitd.mesa.plist")
                if not isinstance(mesa_job, dict):
                    raise InstallerError("Touch ID IPSW launchd.plist does not contain com.apple.biometrickitd.mesa")
                with open(mesa_job_path, "wb") as f:
                    plistlib.dump(mesa_job, f, fmt=plistlib.FMT_BINARY)

    if not out_dylib.is_file():
        log("  relinking standalone /usr/lib/libBKDM1.dylib against main D421AP cache via tools/dsc-relink.py...")
        relink = repo_root / "tools" / "dsc-relink.py"
        _run(
            [
                sys.executable,
                "-I",
                str(relink),
                str(se_dsc_stripped / "dyld_shared_cache_arm64e"),
                "/usr/lib/libBKDM1.dylib",
                str(out_dylib),
                "--target",
                str(main_dsc_dir / "dyld_shared_cache_arm64e"),
            ],
            log,
        )
        _run([ldid, "-Cadhoc", "-S", str(out_dylib)], log)

    gen_plist = repo_root / "tools" / "ios27root" / "gen-launchd-plist.py"
    _run(
        [
            sys.executable,
            "-I",
            str(gen_plist),
            "--add-mesa",
            str(deployed_launchd_plist),
            str(mesa_job_path),
            str(out_plist),
        ],
        log,
    )
    return out_dylib, out_plist


def _load_fdt_bytes(path: Path) -> bytes:
    """Read and validate a raw live-device FDT/DTB blob."""
    path = Path(path)
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise InstallerError(f"Cannot read FDT/DTB file {path}: {exc}") from exc
    if len(data) < 40:
        raise InstallerError(
            f"FDT/DTB file is too small to contain a header ({len(data)} bytes, need >= 40): {path}"
        )
    if data[:4] != b"\xd0\x0d\xfe\xed":
        magic = int.from_bytes(data[:4], "big")
        raise InstallerError(
            f"FDT/DTB file is not an FDT (magic 0x{magic:08x}, expected 0xd00dfeed): {path}"
        )
    totalsize = struct.unpack_from(">I", data, 4)[0]
    if totalsize < 40 or totalsize > len(data):
        raise InstallerError(
            f"FDT/DTB file has invalid totalsize {totalsize} for a {len(data)}-byte file: {path}"
        )
    if len(data) != totalsize:
        raise InstallerError(
            f"FDT/DTB file size {len(data)} does not match header totalsize {totalsize}: {path}"
        )
    return data


def _require_lz4() -> str:
    """Return the host lz4 CLI path or raise a clear InstallerError."""
    lz4 = find_executable(("lz4",))
    if not lz4:
        raise InstallerError("Missing 'lz4' required to decompress shim-Image.lz4 for header v1 boot images.")
    return lz4


def _decompress_lz4_bytes(path: Path) -> bytes:
    """Decompress an lz4 frame (shim-Image.lz4) on the host via the lz4 CLI."""
    lz4 = _require_lz4()
    proc = subprocess.run([lz4, "-d", "-c", str(path)], capture_output=True)
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()[-1000:]
        raise InstallerError(f"lz4 decompression failed for {path}: {err}")
    return proc.stdout


def _pack_v1_kernel_stream(shim_lz4_path: Path, dtb_path: Path, out_path: Path) -> bytes:
    """Build the header-v1 kernel stream: gzip(raw shim) + raw live DTB (HakiOS layout)."""
    raw_shim = _decompress_lz4_bytes(shim_lz4_path)
    dtb = _load_fdt_bytes(dtb_path)
    stream = gzip.compress(raw_shim, compresslevel=9, mtime=0) + dtb
    Path(out_path).write_bytes(stream)
    return stream


def _load_bootimg_cfg(repo_root: Path):
    """Load shim/bootimg_cfg.py from the repository (single source of boot packaging args)."""
    cfg_py = repo_root / "shim" / "bootimg_cfg.py"
    if not cfg_py.is_file():
        raise InstallerError(f"Missing boot packaging config helper: {cfg_py}")
    spec = importlib.util.spec_from_file_location("nami_bootimg_cfg", cfg_py)
    if spec is None or spec.loader is None:
        raise InstallerError(f"Cannot load boot packaging config helper: {cfg_py}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def build_boot_image(
    kernel_path: Path,
    shim_lz4_path: Path,
    d421ap_adt_path: Path,
    gpufw_dir: Path,
    output_boot_img: Path,
    cmdline: str,
    enable_touchid: bool = False,
    kext_paths: list[Path] | None = None,
    exports_dir: Path | None = None,
    repo_root: Path = REPO_ROOT,
    log: LogFn = print,
    device: DeviceProfile | None = None,
    dtb_path: Path | None = None,
) -> dict[str, Any]:
    """Build a complete device boot.img from scratch (no base image required).

    Pipeline:
      1. tools/mkadt.py (declarative device pack + D421AP /product + optional buttons + flash + optional mesa)
      2. Enforce canonical [adt] properties (H12, exclaves=0, osenvironment=32, mav17, optional Touch ID label)
      3. tools/mkpayload.py (resolve chained fixups, embed GPU fw in /chosen/gpufw,*, cmdline -> SWEETXNU)
      4. tools/agent/vendor/mkbootimg/mkbootimg.py (header_version 3 for redfin; for v0-v2 devices:
         gzip(raw shim) + appended live DTB via shim/bootimg_cfg.py)
      5. tools/agent/vendor/avb/avbtool.py (add_hash_footer when the device pack enables avb_footer)
    """
    device = device or ACTIVE_DEVICE
    header_version = str(device.boot_header_version)
    tools_dir = repo_root / "tools"
    mkb_py = tools_dir / "agent" / "vendor" / "mkbootimg" / "mkbootimg.py"
    avb_py = tools_dir / "agent" / "vendor" / "avb" / "avbtool.py"
    mkpayload_py = tools_dir / "mkpayload.py"
    mkadt_py = tools_dir / "mkadt.py"
    for req in (mkb_py, avb_py, mkpayload_py, mkadt_py):
        if not req.is_file():
            raise InstallerError(f"Missing required repo build tool: {req}")

    if len(cmdline.encode("utf-8")) >= 608 - 16:
        raise InstallerError(f"Boot cmdline is too long ({len(cmdline)} bytes; max 591)")

    if header_version != "3":
        if dtb_path is None:
            raise InstallerError(f"header v{header_version} boot image requires --dtb <live device DTB>")
        _load_fdt_bytes(Path(dtb_path))
        _require_lz4()
    elif dtb_path is not None:
        _load_fdt_bytes(Path(dtb_path))

    output_boot_img.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ios27-boot-") as td:
        t = Path(td)
        adt_bin = t / f"{device.codename}.adt"

        # Tools modules provide ADT parse/serialize, board node apply/validate, and iOS profile.
        if str(tools_dir) not in sys.path:
            sys.path.insert(0, str(tools_dir))
        adt_mod = importlib.import_module("adt")
        mkadt_mod = importlib.import_module("mkadt")
        dev_toml = mkadt_mod.load_device_toml(repo_dir=repo_root, codename=device.codename)

        # 1. Build base ADT with tools/mkadt.py
        # Redfin's v3 path predates mkadt's declarative --device mode; keep the exact
        # legacy invocation so reference boot images stay behaviourally identical.
        # Other packs (e.g. munch) use declarative mode plus fdt_only board validation.
        legacy_adt = device.codename == "redfin"
        adt_cmd = [
            sys.executable,
            "-I",
            str(mkadt_py),
            str(adt_bin),
        ]
        if legacy_adt:
            legacy_buttons = device.adt_config.get("buttons") or DEFAULT_ADT_CONFIG["buttons"]
            adt_cmd += [
                "--highmem",
                "--flash",
                "--backlight",
                "--adt",
                str(d421ap_adt_path),
                "--pixel5-buttons",
                str(legacy_buttons),
            ]
            if enable_touchid:
                adt_cmd.append("--mesa")
        else:
            adt_cmd += [
                "--device",
                device.codename,
                "--highmem",
                "--flash",
                "--backlight",
                "--adt",
                str(d421ap_adt_path),
            ]
            buttons = device.adt_config.get("buttons")
            if buttons:
                adt_cmd += ["--pixel5-buttons", str(buttons)]
            if enable_touchid:
                adt_cmd.append("--mesa")
            elif (dev_toml.get("features") or {}).get("touchid"):
                # Descriptive pack with Touch ID defaults mesa on; keep non-Touch-ID builds unchanged.
                adt_cmd.append("--no-mesa")
        log(f"  building {device.model} Apple DeviceTree (mkadt.py)...")
        _run(adt_cmd, log)

        # 2. Enforce canonical [adt] properties (osenvironment, Touch ID label, soc-gen, exclaves, mav17)
        adt_bytes = adt_bin.read_bytes()
        if enable_touchid:
            adt_mesa = importlib.import_module("adt-mesa")
            adt_bytes, _ = adt_mesa.edit(adt_bytes)
        root, _ = adt_mod.parse(adt_bytes)
        chosen = next((c for c in root.children if c.name == "chosen"), None)
        if chosen is not None:
            osenvironment = int(device.adt_config.get("osenvironment", DEFAULT_ADT_CONFIG.get("osenvironment", 32)))
            chosen.props = [p for p in chosen.props if p[0] != "osenvironment"] + [
                ("osenvironment", 0, bytes(osenvironment))
            ]
        mkadt_mod.apply_nami_board(
            root,
            repo_dir=repo_root,
            codename=device.codename,
            device_data=dev_toml,
            fdt_only=bool(device.fdt_first),
        )
        try:
            mkadt_mod.validate_nami_board_node(
                root,
                mkadt_mod.load_required_board_keys(repo_dir=repo_root),
                fdt_only=bool(device.fdt_first),
                board_only_addrs=((dev_toml.get("soc") or {}).get("board_only_addrs") or None),
            )
        except (FileNotFoundError, ValueError) as exc:
            raise InstallerError(f"Boot image ADT board validation failed: {exc}") from exc
        # SYS-35: where the kernel's in-memory patches of iOS userland go in this iOS build
        ios_profile_mod = importlib.import_module("ios_profile")
        try:
            ios_note = ios_profile_mod.apply_nami_ios(root, dev_toml, repo_dir=repo_root)
        except ValueError as exc:
            raise InstallerError(f"iOS build profile is not usable: {exc}") from exc
        if ios_note:
            log(f"  {ios_note}")
        if enable_touchid:
            mkadt_mod.apply_touchid_label(root)
        adt_bytes = adt_mod.serialize(root)
        check_root, _ = adt_mod.parse(adt_bytes)
        check_chosen = next((c for c in check_root.children if c.name == "chosen"), None)
        board_nodes = [c for c in (check_chosen.children if check_chosen is not None else []) if c.name == "nami-board"]
        if len(board_nodes) != 1:
            raise InstallerError(
                f"Boot image ADT must contain exactly one /chosen/nami-board node (found {len(board_nodes)})"
            )
        adt_bin.write_bytes(adt_bytes)

        # 3. Build SWEETXNU payload with GPU firmware embedded
        # Provide a no-op nm stub (same as tools/agent/mkimage.py on Linux)
        stub_bin = t / "bin"
        stub_bin.mkdir()
        nm_stub = stub_bin / "nm"
        nm_stub.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        os.chmod(nm_stub, 0o755)
        env = dict(os.environ, PATH=str(stub_bin) + os.pathsep + os.environ.get("PATH", ""))

        payload_bin = t / "sweet.payload"
        validated_kexts: list[dict[str, Any]] = []
        mp_cmd = [
            sys.executable,
            "-I",
            str(mkpayload_py),
            str(kernel_path),
            str(adt_bin),
            str(payload_bin),
            "--cmdline",
            cmdline,
            "--gpufw",
            str(gpufw_dir),
        ]
        if not legacy_adt:
            mp_cmd += ["--device", device.codename]
        if kext_paths:
            validated_kexts = validate_kexts_for_kernel(
                kernel_path=kernel_path,
                kext_paths=list(kext_paths),
                repo_root=repo_root,
                exports_dir=exports_dir,
                log=log,
            )
            for kp in kext_paths:
                mp_cmd += ["--kext", str(kp)]
            if exports_dir is not None:
                mp_cmd += ["--exports-dir", str(exports_dir)]
            log(
                f"  packing XNU + {len(kext_paths)} drop-in kext(s) + ADT + {device.gpu} GPU firmware "
                f"for {device.model} (mkpayload.py)..."
            )
        else:
            log(f"  packing XNU + ADT + {device.gpu} GPU firmware for {device.model} (mkpayload.py)...")
        mp_out = _run(mp_cmd, log, env=env)

        # 4. Wrap shim + payload in the device's Android boot image format
        tmp_img = t / "boot.img"
        if header_version == "3":
            log("  assembling Android v3 boot image (mkbootimg.py)...")
            _run(
                [
                    sys.executable,
                    str(mkb_py),
                    "--header_version",
                    device.boot_header_version,
                    "--kernel",
                    str(shim_lz4_path),
                    "--ramdisk",
                    str(payload_bin),
                    "--os_version",
                    device.boot_os_version,
                    "--os_patch_level",
                    device.boot_os_patch_level,
                    "--cmdline",
                    device.boot_header_cmdline,
                    "--output",
                    str(tmp_img),
                ],
                log,
            )

            # 5. Add AVB hash footer (algorithm NONE, deterministic salt from device pack)
            avb_mib = device.boot_partition_size // (1024 * 1024)
            log(f"  signing AVB hash footer ({avb_mib} MiB boot partition)...")
            _run(
                [
                    sys.executable,
                    str(avb_py),
                    "add_hash_footer",
                    "--image",
                    str(tmp_img),
                    "--partition_size",
                    str(device.boot_partition_size),
                    "--partition_name",
                    "boot",
                    "--salt",
                    device.boot_avb_salt,
                    "--hash_algorithm",
                    "sha256",
                ],
                log,
            )
        else:
            pack_path = t / "kernel-v1.bin"
            _pack_v1_kernel_stream(shim_lz4_path, Path(dtb_path), pack_path)
            bootimg_cfg = _load_bootimg_cfg(repo_root)
            cfg = bootimg_cfg.boot_packaging(str(repo_root / "devices" / device.codename / "device.toml"))
            mkb_args = bootimg_cfg.mkboot_args(cfg, str(pack_path), str(payload_bin), str(tmp_img))
            log(f"  assembling Android v{header_version} boot image (mkbootimg.py)...")
            _run([sys.executable, str(mkb_py), *mkb_args], log)
            if not cfg["avb_footer"]:
                log(f"  skipping AVB footer (disabled by device pack '{device.codename}')")
            else:
                avb_size = cfg["partition_size"]
                log(f"  signing AVB hash footer ({avb_size} boot partition)...")
                _run(
                    [
                        sys.executable,
                        str(avb_py),
                        "add_hash_footer",
                        "--image",
                        str(tmp_img),
                        "--partition_size",
                        str(avb_size),
                        "--partition_name",
                        str(cfg.get("avb_partition_name", "boot")),
                        "--salt",
                        device.boot_avb_salt,
                        "--hash_algorithm",
                        "sha256",
                    ],
                    log,
                )

        part_out = output_boot_img.with_suffix(".img.part")
        shutil.copy2(tmp_img, part_out)
        os.replace(part_out, output_boot_img)

    bsha = sha256_file(output_boot_img)
    log(f"  boot.img ready: {output_boot_img.name} ({output_boot_img.stat().st_size // (1024 * 1024)} MiB, sha256 {bsha[:16]}...)")
    return {
        "path": str(output_boot_img),
        "size_bytes": output_boot_img.stat().st_size,
        "sha256": bsha,
        "cmdline": cmdline,
        "kexts": validated_kexts,
        "mkpayload_log": mp_out.strip(),
    }


def _seed_ios27_var_and_prefs(root: Path, manifest: Path, repo_root: Path, ssh_pubkey: Path | None, log: LogFn) -> None:
    """Seed required iOS 27.3 /private/var directories, keybags, prefs, and SSH authorized_keys."""
    # Container skeleton
    for sub, uid in (("Bundle", 33), ("Data/System", 0), ("Shared/SystemGroup", 0), ("Temp", 0)):
        _inst_dir(root, manifest, uid, uid, 0o755, f"private/var/containers/{sub}")

    # logd stores
    _inst_dir(root, manifest, 272, 272, 0o751, "private/var/db/diagnostics")
    _inst_dir(root, manifest, 272, 272, 0o755, "private/var/db/uuidtext", "private/var/db/diagnostics/timesync")
    for d in ("diagnostics", "uuidtext", "diagnostics/timesync"):
        _inst_file_bytes(root, manifest, 272, 272, 0o644, f"private/var/db/{d}/.migrated", b"")

    # /private/var skeleton + NamiMetal cache dirs
    _inst_dir(
        root,
        manifest,
        501,
        501,
        0o755,
        "private/var/mobile/Library/CoreDuet",
        "private/var/mobile/Library/CoreDuet/Knowledge",
        "private/var/mobile/Library/Preferences",
        "private/var/mobile/Library/Preferences/ByHost",
    )
    _inst_dir(
        root,
        manifest,
        25,
        25,
        0o755,
        "private/var/wireless",
        "private/var/wireless/Library",
        "private/var/wireless/Library/Preferences",
    )
    _inst_dir(root, manifest, 501, 501, 0o700, "private/var/mobile/tmp")
    _inst_dir(
        root,
        manifest,
        0,
        0,
        0o755,
        "private/var/root/Library/Preferences/ByHost",
        "private/var/preferences/FeatureFlags/Domain",
        "private/var/preferences/SystemConfiguration",
        "private/var/db/timezone",
        "private/var/local",
        "private/var/local/bin",
        "private/var/local/lib",
        "private/var/local/etc/dropbear",
        "private/etc/dropbear",
        "private/var/local/hmetal",
        "private/var/local/hmetal/cache-seed",
        "private/var/local/fw/rw",
        "private/var/local/tz/gk",
        "private/var/local/fpc",
        "private/var/local/keystore",
    )
    _inst_dir(root, manifest, 0, 0, 0o1777, "private/var/db/hakios-metal-cache", "private/var/local/hmetal/cache")
    _inst_symlink(root, manifest, "/usr/share/zoneinfo.default", "private/var/db/timezone/zoneinfo")
    _inst_symlink(root, manifest, "zoneinfo/UTC", "private/var/db/timezone/localtime")

    # Keybags (systembag.kb + persona.kb)
    _inst_dir(root, manifest, 0, 0, 0o700, "private/var/keybags")
    sysbag = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
        '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
        "<plist version=\"1.0\"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>\n"
    ).encode("utf-8")
    _inst_file_bytes(root, manifest, 0, 0, 0o600, "private/var/keybags/systembag.kb", sysbag)
    persona = plistlib.dumps(
        {"UsePersonaManifestVersion": 1, "UsePersonaGenerationID": 1, "UserPersonaDictionary": {}},
        fmt=plistlib.FMT_BINARY,
    )
    _inst_file_bytes(root, manifest, 0, 0, 0o600, "private/var/keybags/persona.kb", persona)

    # Stock repo preference templates (tools/ios27root/)
    tpl_dir = repo_root / "tools" / "ios27root"
    for fn in (
        "com.apple.purplebuddy.plist",
        "com.apple.purplebuddy.notbackedup.plist",
        "com.apple.backboardd.plist",
        ".GlobalPreferences.plist",
    ):
        src = tpl_dir / fn
        if src.is_file():
            _inst_file_bytes(root, manifest, 501, 501, 0o600, f"private/var/mobile/Library/Preferences/{fn}", src.read_bytes())
    sc_src = tpl_dir / "preferences.plist"
    if sc_src.is_file():
        _inst_file_bytes(
            root,
            manifest,
            0,
            0,
            0o644,
            "private/var/preferences/SystemConfiguration/preferences.plist",
            sc_src.read_bytes(),
        )

    # 24C69 build-stamped prefs (DataMigrator, Messages, MobileTimer, PurpleBuddy, Watchdog relaxation)
    build = IOS_BUILD
    sv_path = root / "System" / "Library" / "CoreServices" / "SystemVersion.plist"
    if sv_path.is_file():
        try:
            build = plistlib.loads(sv_path.read_bytes()).get("ProductBuildVersion", build)
        except Exception:
            pass

    def _merge_pref(rel: str, updates: dict[str, Any], uid: int, gid: int, mode: int, fmt=plistlib.FMT_BINARY) -> None:
        dst = root / rel
        cur: dict[str, Any] = {}
        if dst.is_file():
            try:
                cur = plistlib.loads(dst.read_bytes())
            except Exception:
                cur = {}
        cur.update(updates)
        _inst_file_bytes(root, manifest, uid, gid, mode, rel, plistlib.dumps(cur, fmt=fmt))

    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.migration.plist",
        {"LastSystemVersion": build, "DMLastMigrationResults": {"success": True, "buildVersion": build}},
        501,
        501,
        0o600,
    )
    for rel in (
        "private/var/mobile/Library/Preferences/com.apple.imdsmsrecordstore.plist",
        "private/var/mobile/Library/Preferences/ByHost/com.apple.imdsmsrecordstore..plist",
    ):
        _merge_pref(rel, {"kIMDPersistenceLastBuild": build}, 501, 501, 0o600)

    _merge_pref(
        "private/var/preferences/FeatureFlags/Domain/MobileTimerFlags.plist",
        {"core_data": {"Enabled": True}},
        0,
        0,
        0o644,
        fmt=plistlib.FMT_XML,
    )
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
        {"SetupState": "SetupUsingAssistant", "SetupLastExit": datetime.datetime(2026, 10, 1)},
        501,
        501,
        0o600,
    )
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.frontboard.plist",
        {"FBDisableWatchdog": True, "BKNoWatchdogs": True},
        501,
        501,
        0o644,
    )
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.backboardd.plist",
        {"BKNoWatchdogs": True, "FBDisableWatchdog": True},
        501,
        501,
        0o644,
    )
    # SYS-03 / audio L2: narrow built-in mic route to primary 'imic' sub-port for Codec_Aspen 2-ch limit
    _merge_pref(
        "private/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist",
        {"BuiltInMicSelection": 1},
        501,
        501,
        0o600,
        fmt=plistlib.FMT_XML,
    )
    # TEL-03 / cellular L9: enable CommCenter DataConnection context assignment (clears ctxId=-2)
    _merge_pref(
        "private/var/wireless/Library/Preferences/com.apple.commcenter.device_specific_nobackup.plist",
        {"kPostponementTicket": {}},
        25,
        25,
        0o644,
    )

    # SSH authorized_keys if supplied
    if ssh_pubkey and ssh_pubkey.is_file():
        key_bytes = ssh_pubkey.read_bytes()
        for who, uid, gid in (("root", 0, 0), ("mobile", 501, 501)):
            _inst_dir(root, manifest, uid, gid, 0o755, f"private/var/{who}")
            _inst_dir(root, manifest, uid, gid, 0o700, f"private/var/{who}/.ssh")
            _inst_file_bytes(root, manifest, uid, gid, 0o600, f"private/var/{who}/.ssh/authorized_keys", key_bytes)
        log(f"  installed SSH authorized_keys from {ssh_pubkey.name}")


def run_build(
    cfg: BuildConfig,
    log: LogFn = print,
    on_stage: StageFn | None = None,
) -> dict[str, Any]:
    """Execute the complete end-to-end NamiOS build pipeline."""
    t0 = time.time()

    def stage(sid: str, pct: int, msg: str) -> None:
        log(f"[{pct:3d}%] {msg}")
        if on_stage:
            on_stage(sid, pct, msg)

    cfg.work_dir.mkdir(parents=True, exist_ok=True)
    cfg.output_dir.mkdir(parents=True, exist_ok=True)

    # ---- Stage 1: Validate inputs & resolve OSS pack ----
    stage("validate", 2, "Scanning supplied inputs and host tools...")
    if cfg.dtb_path is not None:
        _load_fdt_bytes(cfg.dtb_path)
    if str(ACTIVE_DEVICE.boot_header_version) != "3":
        if cfg.dtb_path is None:
            raise InstallerError(
                f"header v{ACTIVE_DEVICE.boot_header_version} boot image requires --dtb <live device DTB>"
            )
        _require_lz4()
    report = scan_inputs(
        input_dir=cfg.input_dir,
        extra_paths=cfg.extra_input_paths,
        repo_root=cfg.repo_root,
        pf27_dir=cfg.pf27_dir,
        work_dir=cfg.work_dir,
    )
    if not report["can_build"]:
        raise InstallerError(
            "Missing required inputs: " + ", ".join(report["required_missing"]) + ". Run 'ios27-installer guide' for details."
        )
    slots = {s["id"]: s for s in report["slots"]}
    use_touchid = (
        cfg.enable_touchid
        and ACTIVE_DEVICE.supports_touchid
        and slots["ipsw_touchid"]["status"] == "ready"
    )
    if cfg.enable_touchid and not ACTIVE_DEVICE.supports_touchid:
        log(f"  note: device pack '{ACTIVE_DEVICE.codename}' does not support Touch ID -> building without Touch ID.")
    elif cfg.enable_touchid and not use_touchid:
        log("  note: Touch ID IPSW not provided -> building without Touch ID (passcode still works).")

    oss_root = resolve_oss_bundle(
        slots["oss_bundle"]["artifacts"],
        work_dir=cfg.work_dir,
        repo_root=cfg.repo_root,
        pf27_dir=cfg.pf27_dir,
        log=log,
    )
    kernel_path = find_staged_kernel(oss_root)
    if kernel_path is None:
        raise InstallerError(f"Missing kernel binary under {oss_root / 'kernel'}")

    # Collect and pre-validate any drop-in .kext modules BEFORE unpacking large IPSWs
    kext_sdk = find_staged_kext_sdk(oss_root)
    kext_exports_dir = (kext_sdk / "kpi-exports.txt") if (kext_sdk and (kext_sdk / "kpi-exports.txt").is_file()) else None
    all_kexts = collect_dropin_kexts(
        oss_root=oss_root,
        slot_artifacts=slots.get("kexts", {}).get("artifacts", []),
        kexts_dir=cfg.kexts_dir,
        kext_paths=cfg.kext_paths,
        work_dir=cfg.work_dir,
    )
    all_kexts = select_device_kexts(all_kexts, ACTIVE_DEVICE.codename, cfg.repo_root)
    log(f"  selected {len(all_kexts)} drop-in kext(s) for device pack '{ACTIVE_DEVICE.codename}'")
    validated_kexts: list[dict[str, Any]] = []
    if all_kexts:
        log(f"  validating {len(all_kexts)} drop-in kext(s) against staged kernel KPI ABI...")
        validated_kexts = validate_kexts_for_kernel(
            kernel_path=kernel_path,
            kext_paths=all_kexts,
            repo_root=cfg.repo_root,
            exports_dir=kext_exports_dir,
            log=log,
        )

    pacstrip = ensure_pacstrip(cfg.work_dir, oss_root, cfg.repo_root, log)

    # ---- Stage 2: Extract Apple IPSWs ----
    stage("extract_ipsw", 10, "Unpacking iOS 27.3 (24C69) IPSW & DeviceTree...")
    ipsw_main = extract_ipsw_main(slots["ipsw_main"]["artifacts"], cfg.work_dir, log)
    touchid_sources = (
        extract_ipsw_touchid_sources(slots["ipsw_touchid"]["artifacts"], cfg.work_dir, log) if use_touchid else {}
    )

    # ---- Stage 3: Extract device firmware & calibration ----
    stage("extract_firmware", 24, f"Extracting {ACTIVE_DEVICE.model} hardware firmware & calibration...")
    fw_stage = extract_pixel_firmware(
        slots["pixel_factory"]["artifacts"],
        slots["pixel_device_unique"]["artifacts"],
        cfg.work_dir,
        log,
    )

    # ---- Stage 4: Stage rootfs, pacstrip, patch launchd, install OSS + firmware ----
    stage("stage_rootfs", 32, "Mounting Apple DMGs and staging iOS 27.3 rootfs (rootless)...")
    rootfs_stage = cfg.work_dir / "rootfs-stage"
    if rootfs_stage.exists():
        shutil.rmtree(rootfs_stage)
    rootfs_stage.mkdir(parents=True)
    manifest = cfg.work_dir / "rootfs.manifest"
    manifest.write_text("", encoding="utf-8")

    dsc_cache_dir = cfg.work_dir / "dsc-d421-stripped"
    rsync = find_executable(("rsync",))
    if not rsync:
        raise InstallerError("Missing 'rsync' required to stage the iOS rootfs.")

    with tempfile.TemporaryDirectory(prefix="ios27-mnt-") as mnt_base_s:
        mnt_base = Path(mnt_base_s)
        with (
            _ApfsMount(ipsw_main["os_dmg"], mnt_base / "os", mnt_base, "os") as os_src,
            _ApfsMount(ipsw_main["sysos_dmg"], mnt_base / "sys", mnt_base, "sys") as sys_src,
            _ApfsMount(ipsw_main["appos_dmg"], mnt_base / "app", mnt_base, "app") as app_src,
        ):
            log("  copying OS rootfs -> / ...")
            _record_tree_manifest(os_src, "", manifest)
            _run(
                [rsync, "-aH", "--no-owner", "--no-group", "--chmod=u+rwX", "--exclude", "/.fseventsd", f"{os_src}/", f"{rootfs_stage}/"],
                log,
            )

            stage("stage_rootfs", 42, "Copying SystemOS & AppOS Cryptexes + stripping arm64e DSC...")
            sys_dst = rootfs_stage / "private" / "preboot" / "Cryptexes" / "OS"
            sys_dst.mkdir(parents=True, exist_ok=True)
            _record_tree_manifest(sys_src, "private/preboot/Cryptexes/OS", manifest)

            if (dsc_cache_dir / "dyld_shared_cache_arm64e").is_file():
                log(f"  reusing cached stripped 81-subcache DSC from {dsc_cache_dir}")
                _run(
                    [
                        rsync,
                        "-aH",
                        "--no-owner",
                        "--no-group",
                        "--chmod=u+rwX",
                        "--exclude",
                        "/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e*",
                        f"{sys_src}/",
                        f"{sys_dst}/",
                    ],
                    log,
                )
            else:
                _run(
                    [rsync, "-aH", "--no-owner", "--no-group", "--chmod=u+rwX", f"{sys_src}/", f"{sys_dst}/"],
                    log,
                )
                dsc_in_dir = sys_dst / "System" / "Library" / "Caches" / "com.apple.dyld"
                subcaches = sorted(str(p) for p in dsc_in_dir.glob("dyld_shared_cache_arm64e*"))
                if not subcaches:
                    raise InstallerError("SystemOS Cryptex does not contain dyld_shared_cache_arm64e*")
                dsc_tmp = cfg.work_dir / ".dsc-strip.tmp"
                if dsc_tmp.exists():
                    shutil.rmtree(dsc_tmp)
                dsc_tmp.mkdir(parents=True)
                log(f"  running pacstrip cache on {len(subcaches)} DSC subcaches...")
                _run([str(pacstrip), "cache", str(dsc_tmp), *subcaches], log)
                if dsc_cache_dir.exists():
                    shutil.rmtree(dsc_cache_dir)
                os.replace(dsc_tmp, dsc_cache_dir)

            dsc_target_dir = sys_dst / "System" / "Library" / "Caches" / "com.apple.dyld"
            dsc_target_dir.mkdir(parents=True, exist_ok=True)
            for f in dsc_cache_dir.glob("dyld_shared_cache_arm64e*"):
                shutil.copy2(f, dsc_target_dir / f.name)

            app_dst = rootfs_stage / "private" / "preboot" / "Cryptexes" / "App"
            app_dst.mkdir(parents=True, exist_ok=True)
            _record_tree_manifest(app_src, "private/preboot/Cryptexes/App", manifest)
            _run([rsync, "-aH", "--no-owner", "--no-group", "--chmod=u+rwX", f"{app_src}/", f"{app_dst}/"], log)

    # Free ~15 GiB of decrypted DMGs now that apfs-fuse is unmounted and rootfs is staged
    if cfg.auto_clean:
        ipsw_work_dir = cfg.work_dir / "ipsw-main"
        if ipsw_work_dir.is_dir():
            for dmg_f in ipsw_work_dir.glob("*.dmg*"):
                dmg_f.unlink(missing_ok=True)
            log("  freed temporary decrypted Apple DMGs (~15 GiB reclaimed before APFS pack)")

    # Strip all standalone arm64e Mach-Os
    stage("pacstrip", 52, "Rewriting standalone arm64e Mach-O binaries (pacstrip macho)...")
    _pacstrip_all_machos(rootfs_stage, pacstrip, log)

    # Hard-link DSC & Cryptex-only files to root paths
    log("  hard-linking DSC and Cryptex files to root paths...")
    dsc_root = rootfs_stage / "System" / "Library" / "Caches" / "com.apple.dyld"
    dsc_root.mkdir(parents=True, exist_ok=True)
    dsc_cryptex = rootfs_stage / "private" / "preboot" / "Cryptexes" / "OS" / "System" / "Library" / "Caches" / "com.apple.dyld"
    for f in dsc_cryptex.iterdir():
        dst = dsc_root / f.name
        if dst.exists() or dst.is_symlink():
            dst.unlink()
        os.link(f, dst)

    for cname in ("OS", "App"):
        cbase = rootfs_stage / "private" / "preboot" / "Cryptexes" / cname
        for dp, _dns, fns in os.walk(cbase):
            for fn in fns:
                src = Path(dp) / fn
                rel = src.relative_to(cbase)
                if rel.as_posix().startswith("System/Library/Caches/com.apple.dyld/"):
                    continue
                dst = rootfs_stage / rel
                if not dst.exists() and not dst.is_symlink():
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    if src.is_symlink():
                        os.symlink(os.readlink(src), dst)
                    else:
                        os.link(src, dst)

    # Move /private/var/staged_system_apps/*.app -> /Applications/
    staged_apps = rootfs_stage / "private" / "var" / "staged_system_apps"
    if staged_apps.is_dir():
        moved = 0
        (rootfs_stage / "Applications").mkdir(exist_ok=True)
        for app in sorted(staged_apps.glob("*.app")):
            dst = rootfs_stage / "Applications" / app.name
            if not dst.exists():
                shutil.move(str(app), str(dst))
                moved += 1
        if moved > 0:
            extra_lines = []
            with open(manifest, "r", encoding="utf-8", errors="surrogateescape") as mf:
                for line in mf:
                    parts = line.rstrip("\n").split("\t")
                    if len(parts) >= 4 and parts[3].startswith("private/var/staged_system_apps/"):
                        parts[3] = "Applications/" + parts[3][len("private/var/staged_system_apps/") :]
                        extra_lines.append("\t".join(parts) + "\n")
            with open(manifest, "a", encoding="utf-8", errors="surrogateescape") as mf:
                mf.writelines(extra_lines)
            log(f"  moved {moved} staged system apps into /Applications/")

    # Patch /sbin/launchd & /System/Library/xpc/launchd.plist
    stage("patch_system", 60, "Patching launchd, generating launchd.plist, and overlaying NamiOS drivers...")
    launchd_path = rootfs_stage / "sbin" / "launchd"
    launchd_tmp = cfg.work_dir / "launchd.patched"
    _run(
        [
            sys.executable,
            "-I",
            str(cfg.repo_root / "tools" / "launchd-fips-noverify.py"),
            str(launchd_path),
            str(launchd_tmp),
            "--no-reboot-task",
            "sysstatuscheck",
        ],
        log,
    )
    launchd_path.write_bytes(launchd_tmp.read_bytes())
    launchd_tmp.unlink(missing_ok=True)

    stock_lp = rootfs_stage / "System" / "Library" / "xpc" / "launchd.plist"
    patched_lp = cfg.work_dir / "launchd.plist.patched"
    _run(
        [
            sys.executable,
            "-I",
            str(cfg.repo_root / "tools" / "ios27root" / "gen-launchd-plist.py"),
            str(stock_lp),
            str(patched_lp),
        ],
        log,
    )
    stock_lp.write_bytes(patched_lp.read_bytes())

    # Optional Touch ID: relink libBKDM1.dylib + mesa launchd.plist into /private/var/local/dsc-alt/
    if use_touchid:
        log("  preparing Touch ID support (libBKDM1.dylib + biometrickitd.mesa)...")
        bkdm1, alt_lp = _prepare_touchid_files(
            touchid_sources,
            dsc_cache_dir,
            patched_lp,
            cfg.work_dir,
            pacstrip,
            cfg.repo_root,
            log,
        )
        _inst_dir(rootfs_stage, manifest, 0, 0, 0o755, "private/var/local/dsc-alt")
        _inst_file_bytes(rootfs_stage, manifest, 0, 0, 0o755, "private/var/local/dsc-alt/libBKDM1.dylib", bkdm1.read_bytes())
        _inst_file_bytes(rootfs_stage, manifest, 0, 0, 0o644, "private/var/local/dsc-alt/launchd.plist", alt_lp.read_bytes())

    # Seed /private/var skeleton, keybags, prefs, and SSH key
    ssh_art = next(iter(slots["ssh_pubkey"]["artifacts"]), None)
    ssh_pub = Path(ssh_art["path"]) if ssh_art else None
    _seed_ios27_var_and_prefs(rootfs_stage, manifest, cfg.repo_root, ssh_pub, log)

    # Overlay open-source NamiOS components (NamiMetal, RedwoodAudio, shims, tools)
    oss_rootfs = oss_root / "rootfs"
    if oss_rootfs.is_dir():
        log("  overlaying open-source NamiOS drivers, shims, and tools...")
        shutil.copytree(oss_rootfs, rootfs_stage, dirs_exist_ok=True)
        for sub in (
            "System/Library/Extensions/NamiMetal.bundle",
            "System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver",
            "private/var/local/bin",
            "private/var/local/lib",
            "private/var/local/hmetal",
        ):
            p = rootfs_stage / sub
            if p.is_dir():
                _record_fixed_tree_manifest(p, rootfs_stage, manifest, uid=0, gid=0)

    # Dropbear, /bin/sh, and toybox-full symlinks
    if (rootfs_stage / "private" / "var" / "local" / "bin" / "dropbearmulti").is_file():
        for link_name in ("dropbear", "dropbearkey", "scp"):
            _inst_symlink(rootfs_stage, manifest, "dropbearmulti", f"private/var/local/bin/{link_name}")
    if (rootfs_stage / "private" / "var" / "local" / "bin" / "dash").is_file():
        _inst_symlink(rootfs_stage, manifest, "/var/local/bin/dash", "bin/sh")
    if (rootfs_stage / "private" / "var" / "local" / "bin" / "toybox-full").is_file():
        for applet in TOYBOX_LINKS:
            _inst_symlink(rootfs_stage, manifest, "/var/local/bin/toybox-full", f"private/var/local/bin/{applet}")

    # Install extracted device firmware, Hexagon sensor/audio trees, FPC TA, TZ persist
    log(f"  installing {ACTIVE_DEVICE.model} firmware, Hexagon sensor/ACDB trees, and per-device files...")
    for src_sub, dst_rel in (
        ("fw", "private/var/local/fw"),
        ("hexagon", "private/var/local/hexagon"),
        ("fpc", "private/var/local/fpc"),
        ("tz", "private/var/local/tz"),
    ):
        src_d = fw_stage / src_sub
        if src_d.is_dir():
            dst_d = rootfs_stage / dst_rel
            shutil.copytree(src_d, dst_d, dirs_exist_ok=True)
            _record_fixed_tree_manifest(dst_d, rootfs_stage, manifest, uid=0, gid=0)

    # ---- Stage 5: Pack native APFS rootfs image ----
    stage("pack_apfs", 68, f"Packing {cfg.apfs_size_gb} GiB native APFS rootfs (tools/mkapfs.py)...")
    rootfs_img = cfg.output_dir / f"namios-{ACTIVE_DEVICE.codename}-{IOS_BUILD}-{cfg.partition_name}.apfs.img"
    _run(
        [
            sys.executable,
            "-I",
            str(cfg.repo_root / "tools" / "mkapfs.py"),
            "--xattrs",
            "--hardlinks",
            "--cprotect-default",
            "--size-gb",
            str(cfg.apfs_size_gb),
            "-o",
            str(rootfs_img),
            f"iOSRoot27={rootfs_stage},manifest={manifest}",
        ],
        log,
    )
    if not cfg.keep_stage:
        shutil.rmtree(rootfs_stage, ignore_errors=True)

    # ---- Stage 6: Build device boot.img ----
    stage("build_boot", 80, f"Building {ACTIVE_DEVICE.model} boot.img (shim + XNU + ADT + GPU fw)...")
    cmdline = build_cmdline(
        partition_name=cfg.partition_name,
        enable_touchid=use_touchid,
        extra_args=cfg.extra_bootargs,
    )
    boot_img = cfg.output_dir / f"namios-{ACTIVE_DEVICE.codename}-{IOS_BUILD}-{cfg.partition_name}-boot.img"
    boot_info = build_boot_image(
        kernel_path=kernel_path,
        shim_lz4_path=oss_root / "shim" / "shim-Image.lz4",
        d421ap_adt_path=ipsw_main["d421ap_adt"],
        gpufw_dir=fw_stage / "gpufw",
        output_boot_img=boot_img,
        cmdline=cmdline,
        enable_touchid=use_touchid,
        kext_paths=all_kexts or None,
        exports_dir=kext_exports_dir,
        repo_root=cfg.repo_root,
        log=log,
        device=ACTIVE_DEVICE,
        dtb_path=cfg.dtb_path,
    )
    (cfg.output_dir / f"namios-{ACTIVE_DEVICE.codename}-{IOS_BUILD}-{cfg.partition_name}.cmdline").write_text(cmdline + "\n", encoding="utf-8")

    # ---- Stage 7: Package TWRP ZIP & optional Android sparse image ----
    outputs: dict[str, Any] = {
        "boot_img": boot_info,
        "rootfs_img": {"path": str(rootfs_img), "size_bytes": rootfs_img.stat().st_size},
    }

    if cfg.make_twrp_zip:
        stage("package_twrp", 86, "Creating TWRP flashable ZIP archive...")
        twrp_zip = cfg.output_dir / f"namios-{ACTIVE_DEVICE.codename}-{IOS_BUILD}-{cfg.partition_name}-twrp.zip"
        outputs["twrp_zip"] = build_twrp_zip(
            boot_img=boot_img,
            rootfs_img=rootfs_img,
            output_zip=twrp_zip,
            partition_name=cfg.partition_name,
            enable_touchid=use_touchid,
            cmdline=cmdline,
            gzip_level=cfg.gzip_level,
            log=log,
        )

    if cfg.make_sparse_img:
        stage("package_sparse", 95, "Encoding Android sparse rootfs image (.simg) for direct fastboot...")
        simg_path = cfg.output_dir / f"namios-{ACTIVE_DEVICE.codename}-{IOS_BUILD}-{cfg.partition_name}.simg"
        stats = raw_to_sparse(rootfs_img, simg_path)
        outputs["sparse_img"] = {"path": str(simg_path), **stats}

    # Drop the huge 36+ GiB raw APFS image once packaged into TWRP ZIP (unless user opted to keep it)
    if cfg.make_twrp_zip and not cfg.keep_raw_apfs and rootfs_img.is_file():
        raw_gb = rootfs_img.stat().st_size / (1024**3)
        rootfs_img.unlink(missing_ok=True)
        outputs.pop("rootfs_img", None)
        log(f"  removed temporary raw APFS image ({raw_gb:.1f} GiB freed; TWRP ZIP supports both TWRP & direct USB flash)")

    if cfg.auto_clean:
        stage("cleanup", 98, "Cleaning up temporary work files...")
        clean_work_dir(cfg.work_dir, log=log)

    elapsed = round(time.time() - t0, 1)
    summary = {
        "installer_version": __version__,
        "ios_version": IOS_VERSION,
        "ios_build": IOS_BUILD,
        "partition": cfg.partition_name,
        "apfs_size_gb": cfg.apfs_size_gb,
        "touchid_enabled": use_touchid,
        "kexts": validated_kexts,
        "cmdline": cmdline,
        "elapsed_seconds": elapsed,
        "completed_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "outputs": outputs,
    }
    (cfg.output_dir / "build-summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    stage("done", 100, f"Build complete in {elapsed}s! Ready to flash via TWRP or USB.")
    return summary
