"""Unified CLI for the NamiOS installer (shares 100% of backend logic with the Web UI).

Subcommands:
  guide         Show exactly which proprietary files to obtain and where to place them
  check         Scan an inputs folder, host tools, and disk space; report build readiness
  pull-device   Read-only pull of Pixel 5 firmware & per-device calibration over USB (ADB/TWRP)
  build         Build APFS rootfs + AVB boot.img + TWRP flashable ZIP end-to-end
  flash         Flash built outputs to Pixel 5 (ram-boot, push-twrp-zip, or flash-full)
  report        Explain a failed boot: one file with how far it got, private data removed
  pack-oss      Maintainer helper: package clean open-source builds into a release tarball
  ui            Launch the local drag-and-drop Web UI (auto-opens in your browser)
"""

from __future__ import annotations

import argparse
import json
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

from . import InstallerError, REPO_ROOT, __version__, default_data_dir, default_pf27_dir
from .builder import BuildConfig, clean_work_dir, run_build
from .catalog import (
    ACTIVE_DEVICE,
    DeviceProfile,
    INPUT_SLOTS,
    IOS_BUILD,
    IOS_VERSION,
    PIXEL_MODEL,
    build_input_slots,
    list_device_profiles,
    load_device_profile,
)
from .device import boot_twrp_ram, flash_device, probe_device, pull_from_device
from .oss_pack import pack_oss_bundle, pack_oss_release
from .release_builds import check_kexts, stage_current_builds
from .report import DEFAULT_PARTITIONS, SSH_HOST, make_report
from .scanner import scan_inputs

USE_COLOR = sys.stdout.isatty()


def _c(code: str, text: str) -> str:
    return f"\033[{code}m{text}\033[0m" if USE_COLOR else text


def _bold(t: str) -> str:
    return _c("1", t)


def _green(t: str) -> str:
    return _c("92", t)


def _yellow(t: str) -> str:
    return _c("93", t)


def _red(t: str) -> str:
    return _c("91", t)


def _cyan(t: str) -> str:
    return _c("96", t)


def _dim(t: str) -> str:
    return _c("2", t)


def _fmt_size(n: int) -> str:
    if n >= 1024**3:
        return f"{n / (1024**3):.2f} GiB"
    if n >= 1024**2:
        return f"{n / (1024**2):.1f} MiB"
    if n >= 1024:
        return f"{n / 1024:.1f} KiB"
    return f"{n} B"


def _resolve_device(args: argparse.Namespace) -> DeviceProfile:
    codename = getattr(args, "sub_device", None) or getattr(args, "device", None) or ACTIVE_DEVICE.codename
    try:
        return load_device_profile(codename, devices_dir=REPO_ROOT / "devices")
    except FileNotFoundError as exc:
        raise InstallerError(str(exc)) from exc


def cmd_guide(args: argparse.Namespace) -> int:
    prof = _resolve_device(args)
    bringup = bool(getattr(args, "bringup", False))
    slots = build_input_slots(prof, bringup=bringup)
    base = default_data_dir()
    print(_bold(f"=== NamiOS Installer v{__version__} — Required User-Supplied Files ==="))
    print(
        f"Target: {prof.model} ({prof.codename}, {prof.soc}) running iOS {prof.ios_version} "
        f"({prof.ios_build}, {prof.ios_product_main} / {prof.ios_device_class_main.upper()})"
        + (" [bring-up mode]" if bringup else "")
    )
    print(f"Available device packs: {', '.join(list_device_profiles()) or prof.codename}")
    print("Zero proprietary Apple, Google, or Qualcomm files are bundled with this tool.\n")
    print(f"Put your files into a single folder (default: {_cyan(str(base / 'inputs'))})")
    print("or launch the drag-and-drop Web UI with: " + _bold("ios27-installer ui") + "\n")

    for idx, slot in enumerate(slots, 1):
        req_tag = _red("[REQUIRED]") if slot.required else _cyan("[OPTIONAL]")
        print(f"{idx}. {req_tag} {_bold(slot.title)}")
        print(f"   What it does : {slot.enables}")
        print(f"   Where to get : {slot.where_to_get}")
        print(f"   Drop any of  : {' | '.join(slot.accepted_formats)}\n")

    dev_flag = f"--device {prof.codename} " if prof.codename != "redfin" else ""
    print(_bold("Quickstart (CLI):"))
    print(f"  1. ios27-installer {dev_flag}check --inputs {base / 'inputs'}")
    print(f"  2. (New device bring-up, zero proprietary files) ios27-installer {dev_flag}build --bringup --output {base / 'out'}")
    print(f"  3. (Optional, phone in TWRP) ios27-installer {dev_flag}pull-device --out {base / 'inputs' / f'{prof.codename}-pulled'}")
    print(f"  4. ios27-installer {dev_flag}build --inputs {base / 'inputs'} --output {base / 'out'}")
    print(f"  5. ios27-installer {dev_flag}flash --mode ram-boot --output {base / 'out'}   # safe RAM test")
    return 0


def cmd_check(args: argparse.Namespace) -> int:
    prof = _resolve_device(args)
    bringup = bool(getattr(args, "bringup", False))
    data = default_data_dir()
    inputs_dir = Path(args.inputs).expanduser().resolve() if args.inputs else (data / "inputs")
    work_dir = Path(args.work).expanduser().resolve() if args.work else (data / "work")
    extra = [Path(p).expanduser().resolve() for p in (args.extra or [])]
    if getattr(args, "kexts", None):
        extra.append(Path(args.kexts).expanduser().resolve())
    for kp in getattr(args, "kext", None) or []:
        extra.append(Path(kp).expanduser().resolve())

    report = scan_inputs(
        input_dir=inputs_dir,
        extra_paths=extra,
        repo_root=REPO_ROOT,
        pf27_dir=Path(args.pf27).expanduser() if args.pf27 else None,
        work_dir=work_dir,
        device=prof,
        bringup=bringup,
    )
    if args.json:
        print(json.dumps(report, indent=2))
        return 0 if report["can_build"] else 1

    print(_bold(f"=== NamiOS Input & Environment Check ==="))
    print(f"Inputs folder: {inputs_dir} {'(exists)' if inputs_dir.is_dir() else '(not created yet)'}")
    disk = report["disk"]
    disk_badge = _green("OK") if disk["ok"] else _yellow("LOW")
    print(f"Disk space   : {disk['free_gb']} GiB free at {disk['path']} [{disk_badge}] (recommended >= {disk['recommended_gb']} GiB)\n")

    print(_bold("Input Slots:"))
    for s in report["slots"]:
        st = s["status"]
        if st == "ready":
            badge = _green("READY  ")
        elif st == "partial":
            badge = _yellow("PARTIAL")
        elif st == "warning":
            badge = _yellow("WARN   ")
        else:
            badge = _red("MISSING") if s["required"] else _dim("SKIP   ")
        req = "required" if s["required"] else "optional"
        print(f"  [{badge}] {s['title']} ({req})")
        if s["note"]:
            print(f"            {s['note']}")
        for art in s["artifacts"]:
            sz = f" ({_fmt_size(art['size_bytes'])})" if art.get("size_bytes") else ""
            print(f"            -> {art['path']}{sz}")

    print("\n" + _bold("Host Tools:"))
    for t in report["tools"]:
        b = _green("OK  ") if t["available"] else _yellow("MISS")
        loc = t["path"] or t["install_hint"]
        print(f"  [{b}] {t['name']:10s} — {loc}")

    if report["warnings"]:
        print("\n" + _yellow("Warnings:"))
        for w in report["warnings"]:
            print(f"  - {w}")

    if report["can_build"]:
        print("\n" + _green("All required inputs are present! Ready to run: ios27-installer build"))
        return 0
    print("\n" + _red("Missing required inputs: " + ", ".join(report["required_missing"])))
    print("Run 'ios27-installer guide' for exact instructions on where to get each file.")
    return 1


def cmd_pull_device(args: argparse.Namespace) -> int:
    prof = _resolve_device(args)
    data = default_data_dir()
    out_dir = Path(args.out).expanduser().resolve() if args.out else (data / "inputs" / f"{prof.codename}-pulled")

    if args.boot_twrp:
        boot_twrp_ram(Path(args.boot_twrp).expanduser().resolve(), dry_run=args.dry_run, expected_device=prof.codename)
        if not args.dry_run:
            # Wait up to 45s for TWRP ADB to appear
            for _ in range(15):
                st = probe_device(expected_device=prof.codename)
                if st.connected and st.mode == "twrp":
                    break
                time.sleep(3)

    res = pull_from_device(out_dir, dry_run=args.dry_run, expected_device=prof.codename)
    if args.json:
        print(json.dumps(res, indent=2))
    return 0


def cmd_build(args: argparse.Namespace) -> int:
    prof = _resolve_device(args)
    data = default_data_dir()
    inputs_dir = Path(args.inputs).expanduser().resolve() if args.inputs else (data / "inputs")
    output_dir = Path(args.output).expanduser().resolve() if args.output else (data / "out")
    work_dir = Path(args.work).expanduser().resolve() if args.work else (data / "work")
    extra = [Path(p).expanduser().resolve() for p in (args.extra or [])]
    kexts_dir = Path(args.kexts).expanduser().resolve() if getattr(args, "kexts", None) else None
    kext_files = [Path(p).expanduser().resolve() for p in (getattr(args, "kext", None) or [])]
    dtb_path = Path(args.dtb).expanduser().resolve() if getattr(args, "dtb", None) else None

    cfg = BuildConfig(
        input_dir=inputs_dir,
        output_dir=output_dir,
        work_dir=work_dir,
        device=prof.codename,
        bringup=bool(getattr(args, "bringup", False)),
        partition_name=args.partition,
        apfs_size_gb=args.size_gb,
        enable_touchid=not args.no_touchid,
        make_twrp_zip=not args.no_twrp_zip,
        make_sparse_img=args.sparse,
        keep_raw_apfs=args.keep_apfs,
        auto_clean=not args.keep_work,
        gzip_level=args.gzip_level,
        extra_bootargs=args.extra_bootarg or [],
        extra_input_paths=extra,
        kexts_dir=kexts_dir,
        kext_paths=kext_files,
        repo_root=REPO_ROOT,
        pf27_dir=Path(args.pf27).expanduser() if args.pf27 else None,
        dtb_path=dtb_path,
    )
    summary = run_build(cfg)
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print("\n" + _green("=== Build Outputs ==="))
        outs = summary["outputs"]
        if "twrp_zip" in outs:
            print(f"  TWRP ZIP  : {outs['twrp_zip']['path']} ({_fmt_size(outs['twrp_zip']['size_bytes'])})")
        print(f"  Boot IMG  : {outs['boot_img']['path']} ({_fmt_size(outs['boot_img']['size_bytes'])})")
        if "rootfs_img" in outs:
            print(f"  APFS IMG  : {outs['rootfs_img']['path']} ({_fmt_size(outs['rootfs_img']['size_bytes'])})")
        if "sparse_img" in outs:
            print(f"  Sparse IMG: {outs['sparse_img']['path']} ({_fmt_size(outs['sparse_img']['sparse_bytes'])})")
    return 0


def cmd_flash(args: argparse.Namespace) -> int:
    explicit_dev = getattr(args, "sub_device", None) or getattr(args, "device", None)
    data = default_data_dir()
    out_dir = Path(args.output).expanduser().resolve() if args.output else (data / "out")

    boot_img = Path(args.boot).expanduser().resolve() if args.boot else None
    rootfs_img = Path(args.rootfs).expanduser().resolve() if args.rootfs else None
    twrp_zip = Path(args.twrp_zip).expanduser().resolve() if args.twrp_zip else None
    sparse_img = Path(args.sparse).expanduser().resolve() if args.sparse else None
    partition = args.partition
    target_device = explicit_dev

    # Auto-resolve from build-summary.json if --output was given
    summary_file = out_dir / "build-summary.json"
    if summary_file.is_file():
        s = json.loads(summary_file.read_text(encoding="utf-8"))
        outs = s.get("outputs", {})
        if not target_device and s.get("device"):
            target_device = str(s["device"])
        if not partition:
            partition = s.get("partition", "userdata")
        if boot_img is None and "boot_img" in outs:
            boot_img = Path(outs["boot_img"]["path"])
        if rootfs_img is None and "rootfs_img" in outs:
            rootfs_img = Path(outs["rootfs_img"]["path"])
        if twrp_zip is None and "twrp_zip" in outs:
            twrp_zip = Path(outs["twrp_zip"]["path"])
        if sparse_img is None and "sparse_img" in outs:
            sparse_img = Path(outs["sparse_img"]["path"])

    target_device = target_device or ACTIVE_DEVICE.codename
    partition = partition or "userdata"

    if args.boot_twrp:
        boot_twrp_ram(Path(args.boot_twrp).expanduser().resolve(), dry_run=args.dry_run, expected_device=target_device)

    confirmed = bool(args.yes)
    if args.mode == "flash-full" and not confirmed and not args.dry_run:
        if not sys.stdin.isatty():
            raise InstallerError("Non-interactive flash-full requires --yes to confirm overwriting device storage.")
        print(_yellow(f"\nWARNING: This will overwrite partition '{partition}' and the active boot slot on '{target_device}'!"))
        ans = input(f"Type 'FLASH {partition}' to proceed: ").strip()
        if ans != f"FLASH {partition}":
            print("Aborted.")
            return 1
        confirmed = True

    res = flash_device(
        mode=args.mode,
        boot_img=boot_img,
        rootfs_img=rootfs_img,
        twrp_zip=twrp_zip,
        sparse_img=sparse_img,
        partition_name=partition,
        confirmed=confirmed,
        dry_run=args.dry_run,
        expected_device=target_device,
    )
    if args.json:
        print(json.dumps(res, indent=2))
    return 0


def cmd_report(args: argparse.Namespace) -> int:
    target_device = getattr(args, "sub_device", None) or getattr(args, "device", None) or ACTIVE_DEVICE.codename
    res = make_report(
        from_paths=[Path(p).expanduser().resolve() for p in args.from_paths or []],
        recovery=Path(args.recovery).expanduser().resolve() if args.recovery else None,
        partitions=tuple(args.partition or DEFAULT_PARTITIONS),
        host=args.host,
        ssh_key=Path(args.ssh_key).expanduser() if args.ssh_key else None,
        screen=args.screen or "",
        out=Path(args.out).expanduser().resolve() if args.out else None,
        log=(lambda _s: None) if args.json else print,
        device=target_device,
    )
    if args.json:
        print(json.dumps(res, indent=2))
        return 0
    print("\n" + _bold(res["verdict"]))
    for line in res["advice"]:
        print(f"  - {line}")
    print(f"\nReport: {_cyan(res['report'])}")
    print("Serial numbers, addresses, accounts and app names were removed, and nothing was sent anywhere.")
    print("Please read it before you attach it to a GitHub issue.")
    return 0


def cmd_pack_oss(args: argparse.Namespace) -> int:
    data = default_data_dir()
    if getattr(args, "release_pack", False):
        out_dir = (
            Path(args.output).expanduser().resolve()
            if args.output
            else (data / "dist" / f"release-{args.tag or time.strftime('%Y%m%d')}")
        )
        kexts_dir = Path(args.kexts_dir).expanduser().resolve() if args.kexts_dir else None
        if kexts_dir is not None:
            check_kexts(REPO_ROOT, kexts_dir, args.device)
        with tempfile.TemporaryDirectory(prefix="namios-release-") as td:
            pf27, kernel = stage_current_builds(
                REPO_ROOT,
                Path(args.pf27).expanduser() if args.pf27 else default_pf27_dir(),
                Path(td) / "pf27",
                generic_kernel=Path(args.generic_kernel).expanduser().resolve() if args.generic_kernel else None,
            )
            res = pack_oss_release(
                release_dir=out_dir,
                tag=args.tag,
                device=args.device,
                repo_root=REPO_ROOT,
                pf27_dir=pf27,
                generic_kernel=kernel,
                kexts_dir=kexts_dir,
                include_host_pacstrip=not args.no_pacstrip,
                verify_driverless=not args.allow_drivers,
            )
        if args.json:
            print(json.dumps(res, indent=2))
        return 0
    out_path = (
        Path(args.output).expanduser().resolve()
        if args.output
        else (data / "dist" / f"namios-oss-{time.strftime('%Y%m%d')}.tar.gz")
    )
    res = pack_oss_bundle(
        output_path=out_path,
        repo_root=REPO_ROOT,
        pf27_dir=Path(args.pf27).expanduser() if args.pf27 else default_pf27_dir(),
        include_host_pacstrip=not args.no_pacstrip,
        kernel_override=Path(args.generic_kernel).expanduser().resolve() if args.generic_kernel else None,
        kexts_dir=Path(args.kexts_dir).expanduser().resolve() if args.kexts_dir else None,
        include_kext_sdk=bool(args.include_kext_sdk),
    )
    if args.json:
        print(json.dumps(res, indent=2))
    return 0


def cmd_clean(args: argparse.Namespace) -> int:
    data = default_data_dir()
    work_dir = Path(args.work).expanduser().resolve() if args.work else (data / "work")
    freed = clean_work_dir(work_dir)
    if args.json:
        print(json.dumps({"work_dir": str(work_dir), "freed_bytes": freed}, indent=2))
    else:
        print(_green(f"Cleaned temporary work cache at {work_dir} ({_fmt_size(freed)} freed)."))
    return 0


def cmd_selftest(_args: argparse.Namespace) -> int:
    from .selftest import run

    return 0 if run() else 1


def cmd_ui(args: argparse.Namespace) -> int:
    from .server import serve_ui

    data = default_data_dir()
    inputs_dir = Path(args.inputs).expanduser().resolve() if args.inputs else (data / "inputs")
    output_dir = Path(args.output).expanduser().resolve() if args.output else (data / "out")
    work_dir = Path(args.work).expanduser().resolve() if args.work else (data / "work")
    serve_ui(
        host=args.host,
        port=args.port,
        inputs_dir=inputs_dir,
        output_dir=output_dir,
        work_dir=work_dir,
        open_browser=not args.no_browser,
        pf27_dir=Path(args.pf27).expanduser() if args.pf27 else None,
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="ios27-installer",
        description="Build TWRP-flashable and RAM-bootable NamiOS (iOS 27.3) images from your own proprietary files.",
    )
    p.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    p.add_argument("--device", "-d", default=None, help=f"Target device pack codename (default: {ACTIVE_DEVICE.codename})")
    sub = p.add_subparsers(dest="command")

    # guide
    sp = sub.add_parser("guide", help="Show what proprietary files you need and how to get them")
    sp.add_argument("--device", "-d", dest="sub_device", default=None, help="Target device pack codename")
    sp.add_argument("--bringup", action="store_true", help="Show requirements for minimal bring-up boot.img mode")
    sp.set_defaults(func=cmd_guide)

    # check
    sp = sub.add_parser("check", help="Scan inputs folder, host tools, and disk space")
    sp.add_argument("--device", "-d", dest="sub_device", default=None, help="Target device pack codename")
    sp.add_argument("--bringup", action="store_true", help="Check readiness for minimal bring-up boot.img (OSS pack only)")
    sp.add_argument("--inputs", "-i", help="Folder containing your dropped proprietary files")
    sp.add_argument("--extra", "-e", action="append", help="Additional file or folder path to inspect (repeatable)")
    sp.add_argument("--kexts", help="Optional folder or archive (.tar.gz/.zip) of drop-in *.kext driver modules")
    sp.add_argument("--kext", action="append", help="Optional individual drop-in .kext file or pack archive (repeatable)")
    sp.add_argument("--work", "-w", help="Work/cache directory (for disk space check)")
    sp.add_argument("--pf27", help="Optional local PF27 builds directory")
    sp.add_argument("--json", action="store_true", help="Print machine-readable JSON")
    sp.set_defaults(func=cmd_check)

    # pull-device
    sp = sub.add_parser("pull-device", help="Read-only pull of firmware & calibration from connected target phone")
    sp.add_argument("--device", "-d", dest="sub_device", default=None, help="Target device pack codename")
    sp.add_argument("--out", "-o", help="Destination folder inside your inputs directory")
    sp.add_argument("--boot-twrp", help="Optional twrp-*.img to RAM-boot first if phone is in Fastboot")
    sp.add_argument("--dry-run", action="store_true", help="Print plan without touching device")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_pull_device)

    # build
    sp = sub.add_parser("build", help="Build APFS rootfs, boot.img, and TWRP flashable ZIP (or --bringup boot.img)")
    sp.add_argument("--device", "-d", dest="sub_device", default=None, help="Target device pack codename")
    sp.add_argument(
        "--bringup",
        action="store_true",
        help="Build only a RAM-bootable minimal bring-up boot.img (framebuffer + USB console; zero proprietary files required)",
    )
    sp.add_argument("--inputs", "-i", help="Folder containing your proprietary files")
    sp.add_argument("--extra", "-e", action="append", help="Additional file or folder path (repeatable)")
    sp.add_argument("--kexts", help="Folder or archive (.tar.gz/.zip) of drop-in *.kext driver modules to bundle into boot.img")
    sp.add_argument("--kext", action="append", help="Individual drop-in .kext module or pack archive to bundle (repeatable)")
    sp.add_argument(
        "--dtb",
        metavar="PATH",
        help="Live device FDT/DTB (required for boot header v0/v1/v2 devices such as munch/flame/sunfish; never committed)",
    )
    sp.add_argument("--output", "-o", help="Output folder for TWRP ZIP, boot.img, and rootfs")
    sp.add_argument("--work", "-w", help="Temporary/cached extraction & staging folder")
    sp.add_argument("--partition", choices=("userdata", "ios27"), default="userdata", help="Target UFS partition (default: userdata)")
    sp.add_argument("--size-gb", type=int, default=36, help="APFS rootfs container size in GiB (default: 36)")
    sp.add_argument("--no-touchid", action="store_true", help="Disable Touch ID even if iPhone14,6 IPSW is present")
    sp.add_argument("--no-twrp-zip", action="store_true", help="Skip creating the TWRP flashable ZIP")
    sp.add_argument("--sparse", action="store_true", help="Also emit an Android sparse .simg for fastboot flash")
    sp.add_argument("--keep-apfs", action="store_true", help="Keep the 36+ GiB raw .apfs.img alongside the TWRP ZIP")
    sp.add_argument("--keep-work", action="store_true", help="Keep extracted work/ cache after build (faster rebuilds, more disk)")
    sp.add_argument("--gzip-level", type=int, default=1, choices=range(1, 10), help="Gzip level for TWRP chunks (default: 1)")
    sp.add_argument("--extra-bootarg", action="append", help="Append/override an XNU boot-arg (repeatable)")
    sp.add_argument("--pf27", help="Optional local PF27 builds directory")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_build)

    # flash
    sp = sub.add_parser("flash", help="Flash built images to target device (or safely RAM-boot test)")
    sp.add_argument("--device", "-d", dest="sub_device", default=None, help="Target device pack codename")
    sp.add_argument(
        "--mode",
        choices=("ram-boot", "push-twrp-zip", "flash-full"),
        default="ram-boot",
        help="ram-boot (safe, no flash writes), push-twrp-zip (copy ZIP to TWRP), or flash-full (direct USB install)",
    )
    sp.add_argument("--output", "-o", help="Build output folder containing build-summary.json")
    sp.add_argument("--boot", help="Explicit boot.img path")
    sp.add_argument("--rootfs", help="Explicit .apfs.img path")
    sp.add_argument("--twrp-zip", help="Explicit TWRP .zip path")
    sp.add_argument("--sparse", help="Explicit Android sparse .simg path (enables fastboot flash)")
    sp.add_argument("--partition", choices=("userdata", "ios27"), help="Target partition (default from build-summary.json)")
    sp.add_argument("--boot-twrp", help="Optional TWRP image to RAM-boot before TWRP streaming/push")
    sp.add_argument("--yes", action="store_true", help="Confirm destructive flash-full without interactive prompt")
    sp.add_argument("--dry-run", action="store_true", help="Show exact actions without touching the phone")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_flash)

    # report
    sp = sub.add_parser("report", help="Explain a failed boot: one file with how far it got, private data removed")
    sp.add_argument("--device", "-d", dest="sub_device", default=None, help="Target device pack codename")
    sp.add_argument("--recovery", help="Recovery image (twrp.img) to start from memory when the phone is in fastboot mode")
    sp.add_argument("--from", dest="from_paths", action="append", metavar="PATH",
                    help="Use logs you already have (file or folder, repeatable) instead of a phone")
    sp.add_argument("--screen", help="What the phone's screen showed, in your own words")
    sp.add_argument("--partition", action="append", help="Partition NamiOS was installed to (default: userdata, then ios27)")
    sp.add_argument("--host", default=SSH_HOST, help=f"Address of a running NamiOS (default: {SSH_HOST}, over USB)")
    sp.add_argument("--ssh-key", help="SSH key for a running NamiOS (default: your usual ones)")
    sp.add_argument("--out", "-o", help="Where to save the report")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_report)

    # pack-oss
    sp = sub.add_parser("pack-oss", help="Maintainer: bundle open-source binaries (zero proprietary files)")
    sp.add_argument("--output", "-o", help="Output .tar.gz path (or release directory when --release-pack is set)")
    sp.add_argument("--pf27", help="Local PF27 builds directory")
    sp.add_argument("--generic-kernel", help="Optional generic base kernel Mach-O (e.g. NAMI_NO_DRIVERS=1)")
    sp.add_argument("--kexts-dir", help="Optional folder of open-source *.kext files to pack under kexts/")
    sp.add_argument("--include-kext-sdk", action="store_true", help="Include open-source nami-kext-sdk headers & KPI export list")
    sp.add_argument("--release-pack", action="store_true", help="Emit complete reproducible GitHub Release dir (tarballs + SDK + kexts + SHA256SUMS + release-manifest.json)")
    sp.add_argument("--tag", default=None, help="Release tag name for --release-pack (e.g. v27.3-sys31)")
    sp.add_argument("--device", default="redfin", help="Target device codename for --release-pack (default: redfin)")
    sp.add_argument("--allow-drivers", action="store_true", help="Skip NAMI_NO_DRIVERS=1 check on base kernel (testing only)")
    sp.add_argument("--no-pacstrip", action="store_true", help="Omit host pacstrip binary from bundle")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_pack_oss)

    # clean
    sp = sub.add_parser("clean", help="Delete temporary extracted work/ cache files to reclaim disk space")
    sp.add_argument("--work", "-w", help="Work/cache folder to clean")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_clean)

    # selftest
    sp = sub.add_parser("selftest", help="Check that the installer works on this computer (no phone, network or files needed)")
    sp.set_defaults(func=cmd_selftest)

    # ui
    sp = sub.add_parser("ui", help="Open the installer's window")
    sp.add_argument("--host", default="127.0.0.1", help="Bind address (default: 127.0.0.1)")
    sp.add_argument("--port", type=int, default=8766, help="Port (default: 8766; 0 = auto)")
    sp.add_argument("--inputs", "-i", help="Folder for dropped proprietary files")
    sp.add_argument("--output", "-o", help="Output folder for TWRP ZIP & boot.img")
    sp.add_argument("--work", "-w", help="Work/cache folder")
    sp.add_argument("--pf27", help="Optional local PF27 builds directory")
    sp.add_argument("--no-browser", action="store_true", help="Do not auto-open the web browser")
    sp.set_defaults(func=cmd_ui)

    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not getattr(args, "command", None):
        parser.print_help()
        return 0
    try:
        return int(args.func(args))
    except InstallerError as e:
        print(_red(f"Error: {e}"), file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("\nInterrupted.", file=sys.stderr)
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
