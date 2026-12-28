"""Pick the builds for a release: only those made from the source that is checked out (SYS-49).

pack_oss_bundle() takes what state/redfin.toml records as installed on the phone. That is right for a copy of that phone, but
v27.3-alpha3 shipped a day-old Metal driver that way, because the record was behind. For a release, every part must
come from a build in PF27/builds whose source files are the same as in HEAD.
"""
from __future__ import annotations

import gzip
import json
import shutil
import subprocess
from pathlib import Path
from typing import Callable

from . import InstallerError
from .oss_pack import OSS_BIN_ALLOWLIST, OSS_LIB_ALLOWLIST

# build target -> (what of the repository it is made from, how to build it)
_NOT_CODE = (":(exclude,glob)**/*.md", ":(exclude,glob)**/LICENSE*", ":(exclude,glob)**/tests/**")
TARGETS = {
    "xnu": (("xnu/src",), "NAMI_NO_DRIVERS=1 LB_SUFFIX=-nodrivers tools/agent/localbuild/build.sh xnu main"),
    "shim": (("shim",), "tools/agent/localbuild/build.sh shim main"),
    "metal-mesa": (("metal",), "tools/agent/localbuild/build.sh metal-mesa main"),
    "ios27-userland": (("phone",), "tools/agent/localbuild/build.sh ios27-userland main"),
    "kexts": (("xnu/src", "kexts", "devices/{device}/kexts.toml"), "add --build-kexts"),
}


def _git(repo_root: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", "-C", str(repo_root), *args], capture_output=True, text=True, check=False)


def changed_since(repo_root: Path, sha: str, target: str, device: str = "redfin") -> list[str]:
    """Source files of `target` that differ between commit `sha` and HEAD."""
    paths = [p.format(device=device) for p in TARGETS[target][0]]
    r = _git(repo_root, "diff", "--name-only", sha, "HEAD", "--", *paths, *_NOT_CODE)
    if r.returncode != 0:
        return [f"(commit {sha[:10]} is not in this repository)"]
    return r.stdout.split("\n")[:-1]


def _build_info(build_dir: Path) -> dict[str, str]:
    f = build_dir / "BUILD.txt"
    if not f.is_file():
        return {}
    return dict(line.split(" ", 1) for line in f.read_text(encoding="utf-8").splitlines() if " " in line)


def current_build(repo_root: Path, pf27_dir: Path, target: str, wanted: str, suffix: str = "") -> Path:
    """The newest good build of `target` that holds `wanted` and was made from HEAD's sources; refuses when there is none."""
    newest = ""
    dirs = [d for d in (pf27_dir / "builds" / target).glob(f"*{suffix}") if (d / wanted).exists()]
    for d in sorted(dirs, key=lambda p: (p / "BUILD.txt").stat().st_mtime if (p / "BUILD.txt").is_file() else 0, reverse=True):
        info = _build_info(d)
        if info.get("result") != "ok" or not info.get("source"):
            continue
        changed = changed_since(repo_root, info["source"], target)
        if not changed:
            return d
        newest = newest or f" The newest, {d.name}, lacks changes in {len(changed)} file(s), such as {changed[0]}."
    raise InstallerError(f"No current {target} build for this release.{newest} Build it: {TARGETS[target][1]}")


def check_kexts(repo_root: Path, kexts_dir: Path, device: str) -> None:
    """Refuse kexts that were built from uncommitted or older sources."""
    mf = kexts_dir / "kexts-manifest.json"
    if not mf.is_file():
        raise InstallerError(f"{kexts_dir} has no kexts-manifest.json, so its sources are unknown: {TARGETS['kexts'][1]}")
    for k in json.loads(mf.read_text(encoding="utf-8")).get("kext_entries", []):
        if k.get("dirty") or not k.get("git_sha"):
            raise InstallerError(f"{k.get('name')} was built from uncommitted sources: {TARGETS['kexts'][1]}")
        paths = [*k["sources"], *(p for p in changed_since(repo_root, k["git_sha"], "kexts", device) if p.endswith((".h", ".toml")))]
        r = _git(repo_root, "diff", "--name-only", k["git_sha"], "HEAD", "--", *paths)
        if r.returncode != 0 or r.stdout.strip():
            what = r.stdout.split("\n")[0] or "its commit is not in this repository"
            raise InstallerError(f"{k['name']} in {kexts_dir} is out of date ({what}): {TARGETS['kexts'][1]}")


def stage_current_builds(
    repo_root: Path,
    pf27_dir: Path,
    work: Path,
    generic_kernel: Path | None = None,
    log: Callable[[str], None] = print,
) -> tuple[Path, Path]:
    """Lay out only current builds under `work`, for pack_oss_release(). Returns (pf27_dir, generic kernel).

    A `generic_kernel` named by hand must be the current build's kernel.
    """
    if _git(repo_root, "status", "--porcelain", "--untracked-files=no").stdout.strip():
        raise InstallerError("Uncommitted changes: a release is packed from a commit")
    kern = current_build(repo_root, pf27_dir, "xnu", "kernel.development.nami.gz", suffix="-nodrivers")
    shim = current_build(repo_root, pf27_dir, "shim", "shim-Image.lz4")
    metal = current_build(repo_root, pf27_dir, "metal-mesa", "bench/NamiMetal.bundle/NamiMetal")
    user = current_build(repo_root, pf27_dir, "ios27-userland", "var/local/bin/namictl")
    for name, d in (("kernel", kern), ("shim", shim), ("Metal driver", metal), ("phone tools", user)):
        log(f"  {name}: {d.parent.name}/{d.name}")

    # The folders pack_oss_bundle() searches when the phone's record names nothing in this tree
    builds = work / "builds"
    for sub, d in (("shim", shim), ("hmetal-mesa", metal)):
        (builds / sub).mkdir(parents=True)
        (builds / sub / d.name).symlink_to(d.resolve(), target_is_directory=True)
    out = builds / "ios27-userland" / user.name
    audio = Path("System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver")
    shutil.copytree(user / audio, out / audio)
    for rel in [f"var/local/bin/{n}" for n in OSS_BIN_ALLOWLIST] + [f"var/local/lib/{n}" for n in OSS_LIB_ALLOWLIST]:
        src = metal / "bench" / "hmbench" if rel == "var/local/bin/hmbench" else user / rel
        if src.is_file():
            (out / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, out / rel)
    raw = work / "kernel.development.nami"
    with gzip.open(kern / "kernel.development.nami.gz", "rb") as fin, open(raw, "wb") as fout:
        shutil.copyfileobj(fin, fout)
    if generic_kernel is not None:
        with (gzip.open if generic_kernel.suffix == ".gz" else open)(generic_kernel, "rb") as f:
            if f.read() != raw.read_bytes():
                raise InstallerError(f"{generic_kernel} is not the kernel of the current build {kern}")
    return work, raw
