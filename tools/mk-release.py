#!/usr/bin/env python3
"""One-command reproducible NamiOS OSS Release Packager (SYS-31).

Builds the device's drop-in `.kext` pack (optional, via `tools/build-device-kexts.py`),
validates all `.kext` bundles against the zero-driver `NAMI_NO_DRIVERS=1` base kernel,
and invokes `installer.oss_pack.pack_oss_release()` to produce a clean, verified
GitHub Release artifact directory:
  - `namios-oss-<tag>.tar.gz` (directly consumable by `installer/`)
  - `nami-kext-sdk-<tag>.tar.gz`
  - `namios-kexts-<device>-<tag>.tar.gz`
  - `shim-Image.lz4`
  - `kernel.development.nami.gz` (generic `NAMI_NO_DRIVERS=1`)
  - `namios-licenses-<tag>.tar.gz` (also inside each archive as `licenses/`)
  - `release-manifest.json` + `SHA256SUMS`

Takes only builds whose sources are the same as in HEAD, and refuses otherwise (SYS-49, installer/release_builds.py).
Strictly enforces `PROPRIETARY_DENY_RE` + `secret-scan.py` (zero proprietary/PII files).
Never uploads or publishes a GitHub Release on its own.

Usage:
  python3 tools/mk-release.py --out dist/release-v27.3 --tag v27.3 [--build-kexts]
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from installer import InstallerError, default_pf27_dir  # noqa: E402
from installer.oss_pack import pack_oss_release  # noqa: E402
from installer.release_builds import check_kexts, stage_current_builds  # noqa: E402


def _load_builder():
    p = REPO_ROOT / "tools" / "build-device-kexts.py"
    spec = importlib.util.spec_from_file_location("build_device_kexts", p)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["build_device_kexts"] = mod
    spec.loader.exec_module(mod)
    return mod


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a verified, reproducible NamiOS OSS release pack")
    ap.add_argument("--out", "-o", type=Path, required=True, help="Output release directory")
    ap.add_argument("--tag", default=None, help="Release tag (e.g. v27.3-redfin)")
    ap.add_argument("--device", default="redfin", help="Device codename (default: redfin)")
    ap.add_argument("--generic-kernel", type=Path, default=None, help="Generic NAMI_NO_DRIVERS=1 base kernel Mach-O")
    ap.add_argument("--kexts-dir", type=Path, default=None, help="Prebuilt *.kext directory (skips --build-kexts)")
    ap.add_argument("--build-kexts", action="store_true", help="Compile devices/<device>/kexts.toml before packaging")
    ap.add_argument("--pf27", type=Path, default=None, help="Local PF27 builds directory")
    ap.add_argument("--no-pacstrip", action="store_true", help="Omit host pacstrip binary")
    ap.add_argument("--allow-drivers", action="store_true", help="Skip NAMI_NO_DRIVERS=1 check (testing only)")
    ap.add_argument("--json", action="store_true", help="Print release-manifest.json to stdout")
    args = ap.parse_args()

    try:
        with tempfile.TemporaryDirectory(prefix="mk-release-kexts-") as td:
            kdir = args.kexts_dir.expanduser().resolve() if args.kexts_dir else None
            pf27, kpath = stage_current_builds(
                REPO_ROOT,
                args.pf27.expanduser().resolve() if args.pf27 else default_pf27_dir(),
                Path(td) / "pf27",
                generic_kernel=args.generic_kernel.expanduser().resolve() if args.generic_kernel else None,
            )
            if kdir is None and args.build_kexts:
                kdir = Path(td) / "kexts"
                bdk = _load_builder()
                bdk.build_device_kexts(
                    args.device,
                    kdir,
                    kernel_path=kpath,
                    repo_root=REPO_ROOT,
                )
            if kdir is not None:
                check_kexts(REPO_ROOT, kdir, args.device)

            manifest = pack_oss_release(
                release_dir=args.out.expanduser().resolve(),
                tag=args.tag,
                device=args.device,
                repo_root=REPO_ROOT,
                pf27_dir=pf27,
                generic_kernel=kpath,
                kexts_dir=kdir,
                include_host_pacstrip=not args.no_pacstrip,
                verify_driverless=not args.allow_drivers,
            )
        if args.json:
            print(json.dumps(manifest, indent=2))
        return 0
    except (InstallerError, Exception) as exc:
        print(f"mk-release: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
