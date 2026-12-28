#!/usr/bin/env python3
"""Build the project website (GitHub Pages) from site/, the device packs, the kext registry and the GitHub releases.

  python3 tools/build-site.py --out DIR              read the releases from GitHub, write the finished site to DIR
  python3 tools/build-site.py --out DIR --releases F read them from a JSON file instead ('[]' for none)
  python3 tools/build-site.py --check                only check the sources and kexts/community/*.toml; no network

Nothing on the site is typed in twice: phones come from devices/*/, kexts from kexts/**/kext.toml, the status tables from
README.md, downloads from the release assets. The site is static and loads nothing from other hosts, and every download is a
link to GitHub's release files. catalog.json holds the community kexts for the installer (installer/releases.py).
.github/workflows/pages.yml runs this. Set GITHUB_TOKEN to raise GitHub's request limit.
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import sys
import tomllib
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
REPO_SLUG = "DenialOfGravity/NamiOS"
PAGES = ("index.html", "download.html", "kexts.html")
DATA_MARK = "__SITE_DATA__"

sys.path.insert(0, str(REPO_ROOT))
from installer.releases import entry, pick_release  # noqa: E402  the installer offers the same release as the website

SYSTEMS = ("windows-x64", "macos-arm64", "macos-x64", "linux-x64")     # .github/workflows/installer.yml builds these

LEVELS = ("host-only", "verified (driver)", "verified (userland)", "human-verified")
COMMUNITY_KEYS = {
    "name": str, "version": str, "author": str, "description": str, "license": str, "source": str,
    "kpi_abi_version": int, "devices": list, "verification": str,
}
DOWNLOAD_KEYS = {"url": str, "sha256": str, "size_bytes": int}


class SiteError(Exception):
    pass


def _toml(path: Path) -> dict:
    try:
        return tomllib.loads(path.read_text(encoding="utf-8"))
    except tomllib.TOMLDecodeError as exc:
        raise SiteError(f"{path}: {exc}") from exc


def load_kexts(root: Path) -> dict[str, dict]:
    kexts = {}
    for path in sorted((root / "kexts").rglob("kext.toml")):
        k = _toml(path)["kext"]
        kexts[k["name"]] = {
            "version": k["version"], "category": k["category"], "description": k["description"],
            "depends": k.get("depends", []), "status": k["status"], "abi": k["kpi_abi_version"],
        }
    if not kexts:
        raise SiteError("no kext.toml found under kexts/")
    return kexts


def load_devices(root: Path, kexts: dict[str, dict]) -> list[dict]:
    devices = []
    for path in sorted((root / "devices").glob("*/device.toml")):
        dev, pack = _toml(path), _toml(path.with_name("kexts.toml"))
        info, names = dev["device"], pack["kexts"] if "kexts" in pack else pack["pack"]["kexts"]
        unknown = [n for n in names if n not in kexts]
        if unknown:
            raise SiteError(f"{path.parent.name}/kexts.toml names unknown kexts: {', '.join(unknown)}")
        have = {kexts[n]["category"] for n in names}
        devices.append({
            "codename": info["codename"], "model": info["model"], "chip": info["soc_marketing"], "gpu": info["gpu"],
            "status": pack["pack"]["status"], "kexts": names,
            "missing": [what for what, cat in (("panel", "periph/panel"), ("touch", "periph/touch")) if cat not in have],
        })
    return sorted(devices, key=lambda d: (d["status"] != "verified", d["model"]))


def _plain(cell: str) -> str:
    """README table cell -> plain text, without task references such as ([SYS-07](tasks/SYS-07.md))."""
    cell = re.sub(r"\s*\((?:\[[^]]+\]\(tasks/[^)]+\)(?:,\s*)?)+\)", "", cell)
    cell = re.sub(r"\[([^]]+)\]\([^)]+\)", r"\1", cell)
    return re.sub(r"\*\*|`", "", cell).strip()


def load_status(root: Path) -> dict:
    text = (root / "README.md").read_text(encoding="utf-8")

    def rows(title: str, width: int) -> list[list[str]]:
        m = re.search(rf"^### {re.escape(title)}\n(.*?)(?=^#)", text, re.S | re.M)
        found = [[_plain(c) for c in line.strip().strip("|").split("|")]
                 for line in (m.group(1).splitlines() if m else []) if line.startswith("| **")]
        if not found or any(len(r) != width for r in found):
            raise SiteError(f"README.md: '### {title}' has no table with {width} columns; the website shows it")
        return found

    as_of = re.search(r"^As of ([^,]+),", text, re.M)
    if not as_of:
        raise SiteError("README.md: no 'As of DATE,' line under Status; the website shows it")
    return {"as_of": as_of.group(1), "works": rows("Works", 2), "partly": rows("Partly works", 3)}


def _check_fields(where: str, table: dict, keys: dict[str, type]) -> list[str]:
    errs = [f"{where}: '{k}' is missing or not {t.__name__}" for k, t in keys.items()
            if type(table.get(k)) is not t or table[k] in ("", [])]
    return errs + [f"{where}: unknown field '{k}'" for k in table if k not in keys]


def load_community(root: Path, kexts: dict[str, dict], codenames: set[str]) -> list[dict]:
    """Read kexts/community/*.toml (format: kexts/community/README.md); every problem is reported at once."""
    entries, errs = [], []
    for path in sorted((root / "kexts" / "community").glob("*.toml")):
        where, doc = f"kexts/community/{path.name}", _toml(path)
        kext, dl = dict(doc.get("kext", {})), doc.get("download", {})
        replaces, tested_on = kext.pop("replaces", ""), kext.pop("tested_on", [])
        bad = _check_fields(where, kext, COMMUNITY_KEYS) + _check_fields(f"{where} [download]", dl, DOWNLOAD_KEYS)
        if bad:
            errs += bad
            continue
        if kext["name"] != path.stem or not re.fullmatch(r"[A-Za-z][A-Za-z0-9]{2,46}", kext["name"]):
            bad.append(f"{where}: name must be the file's name, 3 to 47 letters and digits")
        if kext["name"] in kexts:
            bad.append(f"{where}: {kext['name']} is the name of a NamiOS kext; pick another and set 'replaces'")
        if replaces and replaces not in kexts:
            bad.append(f"{where}: 'replaces' names an unknown kext: {replaces}")
        if not re.fullmatch(r"\d+\.\d+\.\d+", kext["version"]):
            bad.append(f"{where}: version must be MAJOR.MINOR.PATCH")
        bad += [f"{where}: {f} must start with https://" for f, v in (("source", kext["source"]), ("url", dl["url"]))
                if not re.fullmatch(r"https://[^\s/]+/\S+", v)]
        if not re.fullmatch(r"[0-9a-f]{64}", dl["sha256"]):
            bad.append(f"{where}: sha256 must be 64 lower-case hex digits")
        if kext["verification"] not in LEVELS:
            bad.append(f"{where}: verification must be one of: {', '.join(LEVELS)}")
        if kext["verification"] != "host-only" and not tested_on:
            bad.append(f"{where}: name the phones it ran on in 'tested_on'")
        for field, vals in (("devices", kext["devices"]), ("tested_on", tested_on)):
            unknown = [str(d) for d in vals if d not in codenames | ({"any"} if field == "devices" else set())]
            if unknown:
                bad.append(f"{where}: {field} names unknown phones: {', '.join(unknown)}")
        errs += bad
        entries.append({**kext, "replaces": replaces, "tested_on": tested_on, "download": dl})
    if errs:
        raise SiteError("\n".join(errs))
    return entries


def _get(url: str, api: bool = False) -> bytes:
    req = urllib.request.Request(url)
    if api and os.environ.get("GITHUB_TOKEN"):
        req.add_header("Authorization", f"Bearer {os.environ['GITHUB_TOKEN']}")
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def fetch_releases(slug: str) -> list[dict]:
    """GitHub's release list, with each release-manifest.json added as 'manifest'."""
    releases = json.loads(_get(f"https://api.github.com/repos/{slug}/releases?per_page=30", api=True))
    for rel in releases:
        for asset in rel["assets"]:
            if asset["name"] == "release-manifest.json":
                raw = _get(asset["browser_download_url"])
                if asset.get("digest") not in (None, "sha256:" + hashlib.sha256(raw).hexdigest()):
                    raise SiteError(f"{rel['tag_name']}: release-manifest.json does not match GitHub's checksum")
                rel["manifest"] = json.loads(raw)
    return releases


def pick_installer(releases: list[dict]) -> dict | None:
    """The newest release that has the installer programs. It need not be the one a phone uses: the installer reads every pack."""
    for rel in sorted(releases, key=lambda r: r["published_at"] or "", reverse=True):
        files = {sys_: entry(a) for sys_ in SYSTEMS for a in rel["assets"] if a["name"].split(".")[0] == f"NamiOS-Installer-{sys_}"}
        if files and not rel.get("draft"):
            return {"tag": rel["tag_name"], "url": rel["html_url"], "date": rel["published_at"][:10], "files": files}
    return None


def load_sources(root: Path) -> dict:
    kexts = load_kexts(root)
    devices = load_devices(root, kexts)
    for page in PAGES:
        if (root / "site" / page).read_text(encoding="utf-8").count(DATA_MARK) != 1:
            raise SiteError(f"site/{page} must contain {DATA_MARK} exactly once")
    return {"kexts": kexts, "devices": devices, "status": load_status(root),
            "community": load_community(root, kexts, {d["codename"] for d in devices})}


def build(root: Path, out: Path, releases: list[dict], slug: str) -> dict:
    data = load_sources(root)
    if out.exists() and any(out.iterdir()) and not (out / ".nojekyll").is_file():
        raise SiteError(f"{out} is not empty and was not made by this tool")
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(root / "site", out)
    shutil.copytree(root / "docs" / "assets", out / "assets")
    (out / ".nojekyll").touch()
    for dev in data["devices"]:
        dev["release"] = pick_release(releases, dev["codename"])
    data |= {"repo": f"https://github.com/{slug}", "installer": pick_installer(releases),
             "built": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")}
    (out / "catalog.json").write_text(json.dumps({"built": data["built"], "community": data["community"]}, indent=1), encoding="utf-8")
    blob = json.dumps(data, ensure_ascii=False, separators=(",", ":")).replace("<", "\\u003c")
    # A browser may keep an old script or style sheet for a while; a changed file gets a new address.
    versions = {n: hashlib.sha256((out / n).read_bytes()).hexdigest()[:10] for n in ("app.js", "style.css")}
    for page in PAGES:
        path = out / page
        html = path.read_text(encoding="utf-8")
        for name, ver in versions.items():
            html = html.replace(f'"{name}"', f'"{name}?v={ver}"')
        path.write_text(html.replace(DATA_MARK, blob), encoding="utf-8")
    return data


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--out", type=Path, help="folder to write the site to (replaced)")
    mode.add_argument("--check", action="store_true", help="check the sources only; no network, writes nothing")
    ap.add_argument("--releases", type=Path, help="JSON file with GitHub's release list, instead of asking GitHub")
    ap.add_argument("--repo", default=REPO_SLUG, help="GitHub repository (default: %(default)s)")
    a = ap.parse_args(argv)
    try:
        if a.check:
            data = load_sources(REPO_ROOT)
            print(f"ok: {len(data['devices'])} phones, {len(data['kexts'])} kexts, {len(data['community'])} community kexts")
            return 0
        releases = json.loads(a.releases.read_text(encoding="utf-8")) if a.releases else fetch_releases(a.repo)
        data = build(REPO_ROOT, a.out, releases, a.repo)
    except (SiteError, OSError, KeyError) as exc:
        print(f"build-site: {type(exc).__name__ + ': ' if not isinstance(exc, SiteError) else ''}{exc}", file=sys.stderr)
        return 1
    for d in data["devices"]:
        print(f"{d['codename']:10} {d['status']:13} {d['release']['tag'] if d['release'] else 'no release'}")
    print("installer ", " ".join([data["installer"]["tag"], *data["installer"]["files"]]) if data["installer"] else "in no release")
    print(f"site written to {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
