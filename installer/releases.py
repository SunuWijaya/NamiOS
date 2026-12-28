"""The project's releases on GitHub: which one fits a phone, and getting its files."""

from __future__ import annotations

import hashlib
import json
import os
import re
import tomllib
from pathlib import Path
from typing import Any, Callable

from . import InstallerError, REPO_ROOT, net

REPO = "DenialOfGravity/NamiOS"
SITE = "https://denialofgravity.github.io/NamiOS"
HOSTS = ("github.com", "githubusercontent.com")
LogFn = Callable[[str], None]


def entry(asset: dict | None) -> dict | None:
    return asset and {"name": asset["name"], "url": asset["browser_download_url"], "size": asset["size"],
                      "sha256": (asset.get("digest") or "").removeprefix("sha256:")}


def pick_release(releases: list[dict], codename: str) -> dict | None:
    """The newest release with a kext pack for this phone. Kernel and kexts always come from the same release."""
    for rel in sorted(releases, key=lambda r: r["published_at"] or "", reverse=True):
        files = {a["name"]: a for a in rel["assets"]}
        kexts = next((a for n, a in files.items() if n.startswith(f"namios-kexts-{codename}-")), None)
        oss = next((a for n, a in files.items() if n.startswith("namios-oss-")), None)
        if rel.get("draft") or not kexts or not oss:
            continue
        man = rel.get("manifest", {})
        return {
            "tag": rel["tag_name"], "url": rel["html_url"], "date": rel["published_at"][:10],
            "prerelease": rel["prerelease"], "abi": man.get("kpi_abi_version"), "commit": man.get("git_sha", ""),
            "files": {"oss": entry(oss), "kexts": entry(kexts), "kernel": entry(files.get("kernel.development.nami.gz"))},
            "kexts_in_oss": man.get("device") == codename,
            "kexts": [{"name": k["name"], "version": k["version"], "size": k["size_bytes"], "sha256": k["sha256"]}
                      for k in man.get("kexts", [])] if man.get("device") == codename else [],
        }
    return None


def newest(codename: str) -> dict | None:
    """The newest release for a phone, asked from GitHub now."""
    with net.open_url(f"https://api.github.com/repos/{REPO}/releases?per_page=30", HOSTS,
                      headers={"Accept": "application/vnd.github+json"}) as r:
        rels = json.loads(r.read())
    rel = pick_release(rels, codename)
    if rel is None:
        return None
    assets = next(x for x in rels if x["tag_name"] == rel["tag"])["assets"]
    man = next((a for a in assets if a["name"] == "release-manifest.json"), None)
    if man:
        with net.open_url(man["browser_download_url"], HOSTS) as r:
            raw = r.read()
        if man.get("digest") not in (None, "sha256:" + hashlib.sha256(raw).hexdigest()):
            raise InstallerError(f"{rel['tag']}: the release's manifest does not match GitHub's checksum.")
        next(x for x in rels if x["tag_name"] == rel["tag"])["manifest"] = json.loads(raw)
        rel = pick_release(rels, codename)
    return rel


def fetch(file: dict[str, Any], folder: Path, log: LogFn = print, progress: net.ProgressFn | None = None,
          hosts: tuple[str, ...] = HOSTS) -> Path:
    """Download one file {name, url, sha256} into a folder, unless the same file is there already."""
    name = os.path.basename(file["name"])
    if not re.fullmatch(r"[A-Za-z0-9][\w.+-]*", name):
        raise InstallerError(f"Unexpected file name in the release: {file['name']!r}")
    want, out = file.get("sha256") or "", folder / name
    if not want:
        raise InstallerError(f"GitHub gives no checksum for {name}; download it by hand.")
    if out.is_file() and _sha256(out) == want:
        log(f"{name} is already here.")
        return out
    log(f"Downloading {name}...")
    tmp = net.download(file["url"], folder / (name + ".new"), hosts, progress)
    got = _sha256(tmp)
    if got != want:
        tmp.unlink()
        raise InstallerError(f"The download of {name} is damaged (its SHA-256 is wrong). Try again.")
    os.replace(tmp, out)
    return out


def community(repo_root: Path = REPO_ROOT, online: bool = True) -> list[dict[str, Any]]:
    """Kexts by other people: the website's list, or the one this installer came with."""
    if online:
        try:
            with net.open_url(f"{SITE}/catalog.json", ("denialofgravity.github.io",), timeout=8) as r:
                return list(json.loads(r.read(4 << 20))["community"])
        except (InstallerError, ValueError, KeyError, TypeError):
            pass
    out = []
    for path in sorted((repo_root / "kexts" / "community").glob("*.toml")):
        doc = tomllib.loads(path.read_text(encoding="utf-8"))
        out.append({"replaces": "", "tested_on": [], **doc["kext"], "download": doc["download"]})
    return out


def _sha256(path: Path) -> str:
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()
