#!/usr/bin/env python3
"""Boot image packaging configuration and mkbootimg arguments.

`boot_packaging()` reads the `[boot]` table from a device pack's `device.toml`
and returns normalized values (strings for numeric fields, bool for booleans).
`mkboot_args()` turns that configuration into the argv passed to AOSP
`mkbootimg.py` (supporting boot image header versions 0-4).

Generic device logic only: no device name or address is hardcoded outside the
mkbootimg/redfin v3 defaults used when a device pack leaves a field unset.
"""
from __future__ import annotations

import os
import tomllib

# mkbootimg defaults for header v0-v2 (and the existing redfin v3 packaging).
DEFAULT_HEADER_VERSION = "3"
DEFAULT_BASE = "0x10000000"
DEFAULT_PAGESIZE = "2048"
DEFAULT_KERNEL_OFFSET = "0x00008000"
DEFAULT_RAMDISK_OFFSET = "0x01000000"
DEFAULT_TAGS_OFFSET = "0x00000100"
DEFAULT_KERNEL_COMPRESSION = "lz4"
DEFAULT_AVB_FOOTER = True
DEFAULT_PARTITION_SIZE = "100663296"
DEFAULT_OS_VERSION = "14.0.0"
DEFAULT_OS_PATCH_LEVEL = "2023-11"
DEFAULT_CMDLINE = "console=null"
DEFAULT_AVB_NAME = "boot"

# Header versions that carry the legacy load-address fields on the mkbootimg
# command line. (mkbootimg accepts them for v3 and ignores them in the v3
# header; v4/vendor_boot use separate arguments.)
_LEGACY_ADDR_HEADERS = ("0", "1", "2", "3")


def _as_str(value, default: str) -> str:
    if value is None or value == "":
        return default
    if isinstance(value, bool):
        return "1" if value else "0"
    return str(value)


def _as_hex(value, default: str) -> str:
    if value is None or value == "":
        return default
    if isinstance(value, int) and not isinstance(value, bool):
        return f"0x{value:08x}"
    return str(value)


def _as_bool(value, default: bool) -> bool:
    if value is None:
        return default
    if isinstance(value, str):
        return value.strip().lower() not in ("", "0", "false", "no", "off")
    return bool(value)


def boot_packaging(toml_path: str) -> dict:
    """Return normalized `[boot]` packaging settings from `toml_path`.

    A missing file (standalone probe image) yields the existing redfin v3
    defaults, matching the previous embedded Python in shim/build.sh.
    """
    boot = {}
    if toml_path and os.path.isfile(toml_path):
        with open(toml_path, "rb") as f:
            boot = tomllib.load(f).get("boot") or {}

    dtb = boot.get("dtb")
    return {
        "header_version": _as_str(boot.get("header_version"), DEFAULT_HEADER_VERSION),
        "base": _as_hex(boot.get("base"), DEFAULT_BASE),
        "pagesize": _as_str(boot.get("pagesize"), DEFAULT_PAGESIZE),
        "kernel_offset": _as_hex(boot.get("kernel_offset"), DEFAULT_KERNEL_OFFSET),
        "ramdisk_offset": _as_hex(boot.get("ramdisk_offset"), DEFAULT_RAMDISK_OFFSET),
        "tags_offset": _as_hex(boot.get("tags_offset"), DEFAULT_TAGS_OFFSET),
        "kernel_compression": _as_str(boot.get("kernel_compression"), DEFAULT_KERNEL_COMPRESSION),
        "avb_footer": _as_bool(boot.get("avb_footer"), DEFAULT_AVB_FOOTER),
        "dtb": str(dtb) if dtb else None,
        "partition_size": _as_str(boot.get("partition_size"), DEFAULT_PARTITION_SIZE),
        "os_version": _as_str(boot.get("os_version"), DEFAULT_OS_VERSION),
        "os_patch_level": _as_str(boot.get("os_patch_level"), DEFAULT_OS_PATCH_LEVEL),
        "header_cmdline": _as_str(
            boot.get("header_cmdline", boot.get("cmdline")), DEFAULT_CMDLINE
        ),
        "avb_partition_name": _as_str(boot.get("avb_partition_name"), DEFAULT_AVB_NAME),
    }


def mkboot_args(cfg: dict, kernel: str, ramdisk: str, out: str,
                dtb: str | None = None) -> list[str]:
    """Build the mkbootimg.py argv for `cfg`, `kernel`, `ramdisk` -> `out`."""
    header_version = str(cfg.get("header_version", DEFAULT_HEADER_VERSION))
    args = [
        "--header_version", header_version,
        "--kernel", str(kernel),
        "--ramdisk", str(ramdisk),
        "--os_version", str(cfg.get("os_version", DEFAULT_OS_VERSION)),
        "--os_patch_level", str(cfg.get("os_patch_level", DEFAULT_OS_PATCH_LEVEL)),
        "--cmdline", str(cfg.get("header_cmdline", cfg.get("cmdline", DEFAULT_CMDLINE))),
        "-o", str(out),
    ]

    if header_version in _LEGACY_ADDR_HEADERS:
        for flag, key, default in (
            ("--base", "base", DEFAULT_BASE),
            ("--pagesize", "pagesize", DEFAULT_PAGESIZE),
            ("--kernel_offset", "kernel_offset", DEFAULT_KERNEL_OFFSET),
            ("--ramdisk_offset", "ramdisk_offset", DEFAULT_RAMDISK_OFFSET),
            ("--tags_offset", "tags_offset", DEFAULT_TAGS_OFFSET),
        ):
            value = cfg.get(key)
            if value is None or str(value) == "":
                value = default
            args.extend([flag, str(value)])

    dtb_path = dtb if dtb is not None else cfg.get("dtb")
    # Header v1 has no dtb_size/dtb_addr fields, so mkbootimg must not be
    # asked for --dtb; v0/v2/v3/v4 keep the DTB path when one is supplied.
    if dtb_path and header_version != "1":
        args.extend(["--dtb", str(dtb_path)])

    return args
