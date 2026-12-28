#!/usr/bin/env python3
"""Generate a starter NamiOS device pack (device.toml, kexts.toml, device.conf, pull-soc.sh)
from a phone's pulled Linux Flattened Device Tree (/sys/firmware/fdt).

Pure Python (no external dependencies). Reuses tools/soc-args.py for SoC address,
IRQ, SMMU stream, display, and feature extraction, and matches enabled DTB nodes
against the central kexts/ registry.

Usage:
  python3 tools/fdt-to-device.py DTB                        # print device.toml to stdout
  python3 tools/fdt-to-device.py DTB --codename foo --write # write devices/foo/{device.toml,kexts.toml,device.conf,pull-soc.sh}
  python3 tools/fdt-to-device.py DTB --write /tmp/pack --check-adt
  python3 tools/fdt-to-device.py DTB --json                 # machine-readable summary + generated files
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import os
import re
import stat
import struct
import sys
import tomllib
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO / "tools"


def _load_soc_args():
    if "soc_args" in sys.modules:
        return sys.modules["soc_args"]
    spec = importlib.util.spec_from_file_location("soc_args", TOOLS_DIR / "soc-args.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["soc_args"] = mod
    spec.loader.exec_module(mod)
    return mod


# Known Qualcomm Snapdragon SoCs (matching qcom/nami_a6xx_catalog.h & devices/*).
SOC_CATALOG: dict[str, dict[str, Any]] = {
    "sdm845": {
        "soc": "sdm845",
        "soc_codename": "sdm845",
        "soc_marketing": "Snapdragon 845",
        "gpu": "Adreno 630",
        "gpu_chip_id": 0x06030001,
        "gpu_boot_files": ("a630_gmu.bin", "a630_sqe.fw", "a630_zap.mdt", "a630_zap.b02"),
        "header_version": "1",
        "partition_size": 67108864,
    },
    "sm7150": {
        "soc": "sm7150",
        "soc_codename": "sdmmagpie",
        "soc_marketing": "Snapdragon 730G",
        "gpu": "Adreno 618",
        "gpu_chip_id": 0x06010800,
        "gpu_boot_files": ("a630_sqe.fw", "a615_zap.mdt", "a615_zap.b02"),
        "header_version": "2",
        "partition_size": 67108864,
    },
    "sm7250": {
        "soc": "sm7250",
        "soc_codename": "lito",
        "soc_marketing": "Snapdragon 765G",
        "gpu": "Adreno 620",
        "gpu_chip_id": 0x06020000,
        "gpu_boot_files": ("a650_gmu.bin", "a650_sqe.fw", "a620_zap.mdt", "a620_zap.b02"),
        "header_version": "3",
        "partition_size": 100663296,
    },
    "sm8150": {
        "soc": "sm8150",
        "soc_codename": "msmnile",
        "soc_marketing": "Snapdragon 855",
        "gpu": "Adreno 640",
        "gpu_chip_id": 0x06040001,
        "gpu_boot_files": ("a630_gmu.bin", "a630_sqe.fw", "a640_zap.mdt", "a640_zap.b02"),
        "header_version": "2",
        "partition_size": 67108864,
    },
    "sm8250": {
        "soc": "sm8250",
        "soc_codename": "kona",
        "soc_marketing": "Snapdragon 865",
        "gpu": "Adreno 650",
        "gpu_chip_id": 0x06050002,
        "gpu_boot_files": ("a650_gmu.bin", "a650_sqe.fw", "a650_zap.mdt", "a650_zap.b02"),
        "header_version": "2",
        "partition_size": 100663296,
    },
    "sm8350": {
        "soc": "sm8350",
        "soc_codename": "lahaina",
        "soc_marketing": "Snapdragon 888",
        "gpu": "Adreno 660",
        "gpu_chip_id": 0x06060001,
        "gpu_boot_files": ("a660_gmu.bin", "a660_sqe.fw", "a660_zap.mdt", "a660_zap.b02"),
        "header_version": "3",
        "partition_size": 100663296,
    },
    "sm8450": {
        "soc": "sm8450",
        "soc_codename": "waipio",
        "soc_marketing": "Snapdragon 8 Gen 1",
        "gpu": "Adreno 730",
        "gpu_chip_id": 0x07030001,
        "gpu_boot_files": ("gmu_gen70000.bin", "gen70000_sqe.fw", "a730_zap.mdt", "a730_zap.b02"),
        "header_version": "4",
        "partition_size": 100663296,
    },
    "sm8550": {
        "soc": "sm8550",
        "soc_codename": "kalama",
        "soc_marketing": "Snapdragon 8 Gen 2",
        "gpu": "Adreno 740",
        "gpu_chip_id": 0x07040001,
        "gpu_boot_files": ("gmu_gen70200.bin", "gen70200_sqe.fw", "a740_zap.mdt", "a740_zap.b02"),
        "header_version": "4",
        "partition_size": 100663296,
    },
}

SOC_ALIASES: dict[str, str] = {
    "lito": "sm7250",
    "lagoon": "sm7250",
    "msmnile": "sm8150",
    "kona": "sm8250",
    "sdmmagpie": "sm7150",
    "atoll": "sm7150",
    "lahaina": "sm8350",
    "waipio": "sm8450",
    "kalama": "sm8550",
}

GPU_CHIP_NAMES: dict[int, tuple[str, tuple[str, ...]]] = {
    0x06010800: ("Adreno 618", ("a630_sqe.fw", "a615_zap.mdt", "a615_zap.b02")),
    0x06010900: ("Adreno 619", ("a650_gmu.bin", "a650_sqe.fw", "a619_zap.mdt", "a619_zap.b02")),
    0x06020000: ("Adreno 620", ("a650_gmu.bin", "a650_sqe.fw", "a620_zap.mdt", "a620_zap.b02")),
    0x06030001: ("Adreno 630", ("a630_gmu.bin", "a630_sqe.fw", "a630_zap.mdt", "a630_zap.b02")),
    0x06040001: ("Adreno 640", ("a630_gmu.bin", "a630_sqe.fw", "a640_zap.mdt", "a640_zap.b02")),
    0x06050002: ("Adreno 650", ("a650_gmu.bin", "a650_sqe.fw", "a650_zap.mdt", "a650_zap.b02")),
    0x06060001: ("Adreno 660", ("a660_gmu.bin", "a660_sqe.fw", "a660_zap.mdt", "a660_zap.b02")),
    0x07030001: ("Adreno 730", ("gmu_gen70000.bin", "gen70000_sqe.fw", "a730_zap.mdt", "a730_zap.b02")),
    0x07040001: ("Adreno 740", ("gmu_gen70200.bin", "gen70200_sqe.fw", "a740_zap.mdt", "a740_zap.b02")),
}

VENDOR_PRETTY: dict[str, str] = {
    "google": "Google",
    "qcom": "Qualcomm",
    "xiaomi": "Xiaomi",
    "oneplus": "OnePlus",
    "samsung": "Samsung",
    "sony": "Sony",
    "motorola": "Motorola",
    "asus": "ASUS",
    "nothing": "Nothing",
    "fairphone": "Fairphone",
    "lenovo": "Lenovo",
    "oppo": "OPPO",
    "vivo": "vivo",
    "realme": "realme",
    "nokia": "Nokia",
    "lg": "LG",
    "htc": "HTC",
}

DEFAULT_AVB_SALT = "a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4e5f60718293a4b5c6d7e8f90"
TOP_STASH_RESERVE = 0x1400000  # 20 MiB (pram +4M, mirror +6M, mailbox +12M, top guard +16M..+20M)
PRAM_OFFSET_ABOVE_XNU = 0x400000


def _sanitize_codename(raw: str) -> str:
    s = re.sub(r"[^a-z0-9_-]+", "-", raw.strip().lower()).strip("-_")
    return s or "unknown"


def _detect_identity(root, codename_arg: str | None, vendor_arg: str | None, model_arg: str | None) -> dict[str, Any]:
    compats = root.strs("compatible")
    model = model_arg or (root.strs("model")[0] if root.strs("model") else "")
    soc_key = ""
    vendor = vendor_arg or ""
    codename = codename_arg or ""

    for c in compats:
        low = c.lower()
        for cand in (*SOC_CATALOG.keys(), *SOC_ALIASES.keys()):
            if re.search(rf"(?:^|[,_-]){re.escape(cand)}(?:$|[,_-])", low):
                soc_key = SOC_ALIASES.get(cand, cand)
                break
        if soc_key:
            break

    if not soc_key and model:
        low = model.lower()
        for cand in (*SOC_CATALOG.keys(), *SOC_ALIASES.keys()):
            if re.search(rf"\b{re.escape(cand)}\b", low):
                soc_key = SOC_ALIASES.get(cand, cand)
                break

    for c in compats:
        if "," not in c:
            continue
        v_raw, board_raw = c.split(",", 1)
        v_low = v_raw.lower()
        if not vendor and v_low != "qcom":
            vendor = VENDOR_PRETTY.get(v_low, v_raw.capitalize())
        if not codename and v_low != "qcom":
            board_clean = re.sub(r"-(?:sm|sdm)\d+[a-z0-9]*$", "", board_raw.lower())
            board_clean = re.sub(r"-(?:lito|kona|msmnile|lahaina|waipio|kalama|sdmmagpie)$", "", board_clean)
            if board_clean:
                codename = _sanitize_codename(board_clean)

    if not vendor:
        if model:
            first_word = model.split()[0].lower()
            vendor = VENDOR_PRETTY.get(first_word, model.split()[0])
        else:
            vendor = "Unknown"

    if not codename:
        if compats and "," in compats[0]:
            codename = _sanitize_codename(compats[0].split(",", 1)[1])
        elif model:
            codename = _sanitize_codename(model.split()[-1])
        else:
            codename = "custom"
    else:
        codename = _sanitize_codename(codename)

    if not model:
        model = f"{vendor} {codename}"

    soc_info = dict(SOC_CATALOG.get(soc_key, {}))
    if not soc_info:
        soc_info = {
            "soc": soc_key or "unknown",
            "soc_codename": soc_key or "unknown",
            "soc_marketing": f"Qualcomm {soc_key.upper()}" if soc_key else "Unknown Snapdragon",
            "gpu": "Adreno 6xx",
            "gpu_chip_id": 0,
            "gpu_boot_files": (),
            "header_version": "3",
            "partition_size": 100663296,
        }

    # Check live qcom,chipid on kgsl-3d0 for exact Adreno chip ID
    for n in root.walk():
        if any(c == "qcom,kgsl-3d0" for c in n.strs("compatible")):
            cid = n.cells("qcom,chipid")
            if cid and cid[0]:
                chip_id = cid[0]
                soc_info["gpu_chip_id"] = chip_id
                if chip_id in GPU_CHIP_NAMES:
                    soc_info["gpu"], soc_info["gpu_boot_files"] = GPU_CHIP_NAMES[chip_id]
                else:
                    major = (chip_id >> 24) & 0xFF
                    minor = (chip_id >> 16) & 0xFF
                    patch = (chip_id >> 8) & 0xFF
                    soc_info["gpu"] = f"Adreno {major}{minor}{patch}" if major else soc_info["gpu"]
                break

    return {
        "codename": codename,
        "model": model,
        "vendor": vendor,
        **soc_info,
    }


def _detect_cpus(root) -> dict[str, Any]:
    cpus_node = next((c for c in root.children if c.name == "cpus"), None)
    cpu_rows: list[tuple[int, int, str]] = []
    if cpus_node is not None:
        for child in cpus_node.children:
            if not child.name.startswith("cpu@"):
                continue
            dt_type = child.strs("device_type")
            if dt_type and dt_type[0] != "cpu":
                continue
            reg = child.cells("reg")
            mpidr = reg[-1] if reg else len(cpu_rows)
            cap = child.cells("capacity-dmips-mhz")
            cap_val = cap[0] if cap else 0
            compat = ",".join(child.strs("compatible")).lower()
            cpu_rows.append((mpidr, cap_val, compat))

    if not cpu_rows:
        return {"cpus": 8, "amp": True, "amp_first_p": 4, "cpu_clusters": []}

    cpu_rows.sort(key=lambda r: r[0])
    n_cpus = len(cpu_rows)

    # Classify each CPU into E / M / P using capacity-dmips-mhz when present, else core compatible.
    caps = sorted({r[1] for r in cpu_rows if r[1] > 0})
    clusters: list[str] = []
    if len(caps) >= 3:
        lo, hi = caps[0], caps[-1]
        for _, cap, _ in cpu_rows:
            if cap <= lo:
                clusters.append("E")
            elif cap >= hi:
                clusters.append("P")
            else:
                clusters.append("M")
    elif len(caps) == 2:
        lo = caps[0]
        clusters = ["E" if cap <= lo else "P" for _, cap, _ in cpu_rows]
    else:
        for _, _, compat in cpu_rows:
            if any(k in compat for k in ("cortex-a53", "cortex-a55", "cortex-a510", "cortex-a520", "silver")):
                clusters.append("E")
            elif any(k in compat for k in ("cortex-x", "prime")):
                clusters.append("P")
            elif any(k in compat for k in ("cortex-a7", "gold")):
                clusters.append("P")
            else:
                clusters.append("E")

    unique = set(clusters)
    amp = len(unique) > 1
    first_non_e = next((i for i, c in enumerate(clusters) if c != "E"), n_cpus)
    return {
        "cpus": n_cpus,
        "amp": amp,
        "amp_first_p": first_non_e if amp else 0,
        "cpu_clusters": clusters if amp else [],
    }


def _detect_timer_intid(root) -> int:
    for n in root.walk():
        if any("armv8-timer" in c or "armv7-timer" in c for c in n.strs("compatible")):
            irqs = n.cells("interrupts")
            # GIC 3-cell tuples: (type, num, flags) x 4: sec-phys, nonsec-phys, virt, hyp
            if irqs and len(irqs) >= 9 and irqs[6] == 1:
                return 16 + irqs[7]
    return 19


def _detect_memory(root) -> dict[str, Any]:
    ac = root.ncells("#address-cells", 2)
    sc = root.ncells("#size-cells", 2)
    banks: list[tuple[int, int]] = []
    for child in root.children:
        dt_type = child.strs("device_type")
        if child.name == "memory" or child.name.startswith("memory@") or (dt_type and dt_type[0] == "memory"):
            cells = child.cells("reg") or []
            stride = ac + sc
            for i in range(0, len(cells) - stride + 1, stride):
                base = 0
                for c in cells[i : i + ac]:
                    base = (base << 32) | c
                size = 0
                for c in cells[i + ac : i + stride]:
                    size = (size << 32) | c
                if size:
                    banks.append((base, size))

    # Merge contiguous banks so split 3G+4G nodes coalesce cleanly (e.g. Pixel 5 0xc0000000+3G, 0x180000000+4G)
    banks.sort()
    merged: list[tuple[int, int]] = []
    for base, size in banks:
        if merged and merged[-1][0] + merged[-1][1] == base:
            merged[-1] = (merged[-1][0], merged[-1][1] + size)
        else:
            merged.append((base, size))

    high_phys_base = 0x100000000
    high_mem_size = 0xF8C00000
    for base, size in merged:
        top = base + size
        if top > 0x100000000:
            start = max(base, 0x100000000)
            avail = top - start
            if avail > TOP_STASH_RESERVE + 0x20000000:
                high_phys_base = start
                high_mem_size = avail - TOP_STASH_RESERVE
                break

    panic_log_pa = high_phys_base + high_mem_size + PRAM_OFFSET_ABOVE_XNU

    splash_pa = 0
    splash_size = 0x2300000
    for n in root.walk():
        if n.name.startswith("cont_splash_region"):
            p = n.parent
            pac = p.ncells("#address-cells", 2) if p else 2
            psc = p.ncells("#size-cells", 2) if p else 2
            cells = n.cells("reg") or []
            if len(cells) >= pac + psc:
                b = 0
                for c in cells[:pac]:
                    b = (b << 32) | c
                sz = 0
                for c in cells[pac : pac + psc]:
                    sz = (sz << 32) | c
                if b:
                    splash_pa = b
                if sz:
                    splash_size = sz
            break

    return {
        "banks": merged,
        "high_phys_base": high_phys_base,
        "high_mem_size": high_mem_size,
        "panic_log_pa": panic_log_pa,
        "early_fb_pa": splash_pa,
        "splash_fb_size": splash_size,
    }


def _detect_kexts(root, identity: dict[str, Any], hints: dict[str, Any]) -> tuple[list[str], list[str]]:
    """Select matching kexts from the central kexts/ registry based on enabled DTB nodes."""
    soc_args = _load_soc_args()
    enabled_compats: set[str] = set()
    enabled_names: set[str] = set()
    for n in root.walk():
        if not soc_args._node_enabled(n):
            continue
        enabled_names.add(n.name.lower())
        for c in n.strs("compatible"):
            enabled_compats.add(c.lower())

    def has_compat(pattern: str) -> bool:
        rx = re.compile(pattern)
        return any(rx.search(c) for c in enabled_compats)

    def has_name(pattern: str) -> bool:
        rx = re.compile(pattern)
        return any(rx.search(nm) for nm in enabled_names)

    selected: list[str] = ["NamiCoreCrypto", "NamiAMFI", "QcomSoC"]
    notes: list[str] = []

    chip_id = identity.get("gpu_chip_id", 0)
    if has_compat(r"^qcom,kgsl-3d0$"):
        if chip_id == 0 or ((chip_id >> 24) & 0xFF) == 6:
            selected.append("QcomAdrenoA6xx")
        else:
            notes.append(f"GPU {identity.get('gpu')} (chip_id={chip_id:#x}) is not Adreno 6xx; QcomAdrenoA6xx omitted")

    if has_compat(r"^qcom,(?:sde-kms|mdss|dsi-display)$"):
        selected.append("QcomDisplayMDSS")
    if has_compat(r"^qcom,(?:icnss|wcn399)"):
        selected.append("QcomWCN399x")
    if has_compat(r"^qcom,(?:lpass|apr|adsp)") or has_name(r"^qcom,lpass@"):
        selected.append("QcomAudioADSP")
    if has_compat(r"^qcom,(?:ipa|mss)") or has_name(r"^qcom,mss@"):
        selected.append("QcomModemIPA")
    if has_compat(r"^qcom,(?:msm-vidc|cam-cpas|vfe-lite)"):
        selected.append("QcomCameraVenus")

    # Board peripheral IC kexts (only when exact compatible/panel is present)
    panel_name = (hints.get("display", {}).get("panel") or "").lower()
    if "s6e3hc2" in panel_name or has_compat(r"s6e3hc2"):
        selected.append("NamiPanelS6E3HC2")
    elif panel_name:
        notes.append(f"Panel '{panel_name}' has no dedicated kext yet; bootloader splash / simple-fb will be used")

    if has_compat(r"^sec,sec_ts$"):
        selected.append("NamiTouchSecTS")
    if has_compat(r"^cirrus,cs35l41$"):
        selected.append("NamiAmpCS35L41")
    if has_compat(r"^ti,drv2624$"):
        selected.append("NamiHapticDRV2624")
    if has_compat(r"^st,(?:st21nfc|st54j)"):
        selected.append("NamiNFCST54J")
    if has_compat(r"^fpc,fpc1020"):
        selected.append("NamiFPC")
    if has_compat(r"^qcom,spmi-pmic-arb$"):
        selected.append("NamiPMICQcom")
    if has_compat(r"^realtek,rt5514$"):
        selected.append("NamiRT5514")

    return selected, notes


def generate_device_pack(
    dtb_bytes: bytes,
    *,
    codename: str | None = None,
    vendor: str | None = None,
    model: str | None = None,
    header_version: str | None = None,
    partition_size: int | None = None,
) -> dict[str, Any]:
    """Parse a Linux DTB and return generated device.toml, kexts.toml, device.conf, and summary."""
    soc_args = _load_soc_args()
    root = soc_args.parse(dtb_bytes)

    ident = _detect_identity(root, codename, vendor, model)
    if header_version:
        ident["header_version"] = str(header_version)
    if partition_size:
        ident["partition_size"] = int(partition_size)

    cpu = _detect_cpus(root)
    vtimer = _detect_timer_intid(root)
    mem = _detect_memory(root)
    hints = soc_args.recommend_device_hints(root)
    addr_rows = soc_args.resolve(root)
    irq_rows = soc_args.resolve_irqs(root)
    stream_rows = soc_args.resolve_streams(root)
    kexts, kext_notes = _detect_kexts(root, ident, hints)

    disp = hints["display"]
    ios = hints["ios"]
    feat = hints["features"]

    found_addrs = [(k, hits[0][0], hits[0][1]) for k, _, _, hits in addr_rows if hits]
    missing_addrs = [k for k, _, _, hits in addr_rows if not hits]
    found_irqs = [(k, hits[0][0], hits[0][1]) for k, _, _, hits in irq_rows if hits]
    missing_irqs = [k for k, _, _, hits in irq_rows if not hits]
    found_streams = [(k, hits[0][0], hits[0][1]) for k, _, _, hits in stream_rows if hits]
    missing_streams = [k for k, _, _, hits in stream_rows if not hits]

    b = lambda v: "true" if v else "false"
    lines: list[str] = [
        f'# NamiOS Experimental Starter Device Pack: {ident["model"]} ("{ident["codename"]}", {ident["soc"].upper()} / {ident["soc_codename"]})',
        "#",
        "# Generated by tools/fdt-to-device.py from a Linux FDT (/sys/firmware/fdt).",
        "# STATUS: experimental / unverified on hardware. Review [memory], [display], [boot], and [firmware] before booting.",
        "",
        "[device]",
        f'codename = "{ident["codename"]}"',
        f'model = "{ident["model"]}"',
        f'vendor = "{ident["vendor"]}"',
        'status = "experimental"',
        f'soc = "{ident["soc"]}"',
        f'soc_codename = "{ident["soc_codename"]}"',
        f'soc_marketing = "{ident["soc_marketing"]}"',
        f'gpu = "{ident["gpu"]}"',
        f'gpu_chip_id = {ident["gpu_chip_id"]:#x}',
        f'cpus = {cpu["cpus"]}',
        f'amp = {b(cpu["amp"])}',
        f'amp_first_p = {cpu["amp_first_p"]}',
    ]
    if cpu["cpu_clusters"]:
        cl_str = ", ".join(f'"{c}"' for c in cpu["cpu_clusters"])
        lines.append(f"cpu_clusters = [{cl_str}]")
    lines += [
        f"vtimer_intid = {vtimer}",
        "ipi_sgi = 1",
        "",
        "[memory]",
        f'high_phys_base = {mem["high_phys_base"]:#x}',
        f'high_mem_size = {mem["high_mem_size"]:#x}',
        f'panic_log_pa = {mem["panic_log_pa"]:#x}',
        f'splash_fb_size = {mem["splash_fb_size"]:#x}',
        "",
        "[display]",
        f'panel = "{disp["panel"] or "unknown"}"',
    ]
    if mem["early_fb_pa"]:
        lines.append(f'early_fb_pa = {mem["early_fb_pa"]:#x}')
        lines.append(f'early_fb_block_pa = {mem["early_fb_pa"]:#x}')
    width = disp["width"] or 1080
    height = disp["height"] or 2340
    lines += [
        f"width = {width}",
        f"height = {height}",
        f"stride = {width * 4}",
        f'refresh_hz = {disp["refresh_hz"]}',
        f'max_nits = {disp["max_nits"]}  # verify panel peak brightness',
        f'gamut = "{disp["gamut"]}"',
    ]
    if disp["phys_w_mm"] and disp["phys_h_mm"]:
        lines.append(f'# active display physical size from DTB: {disp["phys_w_mm"]}x{disp["phys_h_mm"]} mm')

    lines += [
        "",
        "[ios]",
        f'profile = "{ios["profile"]}"',
        f'version = "{ios["version"]}"',
        f'build = "{ios["build"]}"',
        f'product_main = "{ios["product_main"]}"',
        f'device_class_main = "{ios["device_class_main"]}"',
        f'target_type = "{ios["target_type"]}"',
        f'soc_generation = "{ios["soc_generation"]}"',
        "chip_id = 0x8030",
        "board_id = 0x06",
        f'baseband_chipset = "{ios["baseband_chipset"]}"',
        f'exclaves = {b(ios["exclaves"])}',
        f'product_touchid = "{ios.get("product_touchid", "iPhone14,6")}"',
        f'device_class_touchid = "{ios.get("device_class_touchid", "d49ap")}"',
        "",
        "[features]",
        f'camera_rear = {b(feat["camera_rear"])}',
        f'camera_front = {b(feat["camera_front"])}',
        f'flash = {b(feat["flash"])}',
        f'haptics = {b(feat["haptics"])}',
        f'touchid = {b(feat["touchid"])}',
        f'mesa_type = {feat["mesa_type"]}',
        f'backlight_node = {b(feat["backlight_node"])}',
        "",
        "[boot]",
        f'fish = "{ident["codename"]}"',
        f'partition_size = {ident["partition_size"]}',
        f'header_version = "{ident["header_version"]}"',
        'os_version = "14.0.0"',
        'os_patch_level = "2024-01"',
        'header_cmdline = "console=null"',
        f'avb_salt = "{DEFAULT_AVB_SALT}"',
        "minimal_cmdline = [",
        '    "debug=12",',
        '    "serial=1",',
        f'    "cpus={cpu["cpus"]}",',
        '    "keepsyms=1",',
        '    "rd=ufsroot0",',
        "]",
        "touchid_cmdline = [" + ('"sweettouchid=1", "sweetdsc=6"' if feat["touchid"] else "") + "]",
        "",
        "[boot.defaults]",
        'ufsrw = "1"',
        'rootrw = "1"',
        'unentitled_ios_sim_launch = "1"',
        'ignition_level = "1"',
        'launchd_unsecure_cache = "1"',
        'wdt = "-1"',
        'sweetusb = "2"',
        'sweetufs = "15"',
        'tb24 = "1"',
        'sweetfb_noconsole = "1"',
        "",
        "[adt]",
        f'soc_generation = "{ios["soc_generation"]}"',
        "exclaves = 0",
        f'flash = {1 if feat["flash"] else 0}',
        "osenvironment = 32",
        f'mesa = {1 if feat["touchid"] else 0}',
        f'baseband = "{ios["baseband_chipset"]}"',
        "",
        "[firmware]",
        'factory_hint = ""',
        "gpu_boot_files = [",
        *(f'    "{f}",' for f in ident["gpu_boot_files"]),
        "]",
        f'wlan_board_data = "bdwlan-{ident["codename"]}.bin"',
        'modem_rfc = ""',
        "",
        "# FDT-first: ABL's live FDT resolves SoC resources at boot; entries below are verified overrides from the pulled DTB.",
        "[soc]",
        "fdt_first = true",
        "board_only_addrs = []",
        "",
        "[soc.addrs]",
    ]
    for key, val, where in found_addrs:
        lines.append(f"{key} = {val:#x}  # {where}")
    for key in missing_addrs:
        lines.append(f"# {key} = 0x0  # not found in DTB")

    lines += ["", "[soc.irqs]"]
    for key, val, where in found_irqs:
        lines.append(f"{key} = {val}  # {where}")
    for key in missing_irqs:
        lines.append(f"# {key} = 0  # not found in DTB")

    lines += ["", "[soc.streams]"]
    for key, (sid, mask), where in found_streams:
        lines.append(f"{key} = [{sid:#x}, {mask:#x}]  # {where}")
    for key in missing_streams:
        lines.append(f"# {key} = [0x0, 0x0]  # not found in DTB")

    device_toml = "\n".join(lines) + "\n"

    # kexts.toml matching central kexts/ registry schema (SYS-38)
    klines = [
        f'# Experimental drop-in `.kext` selection manifest for {ident["model"]} ({ident["codename"]}, {ident["soc"].upper()}).',
        "#",
        "# Generated by tools/fdt-to-device.py from a Linux FDT.",
        "# Kext definitions live in the central `kexts/` registry (SYS-38).",
        *(f"# NOTE: {note}" for note in kext_notes),
        "",
        "[pack]",
        f'device = "{ident["codename"]}"',
        f'soc = "{ident["soc"]}"',
        "kpi_abi_version = 1",
        'status = "experimental"',
        "",
        "kexts = [",
        *(f'  "{k}",' for k in kexts),
        "]",
        "",
    ]
    kexts_toml = "\n".join(klines)

    device_conf = (
        f'# devices/{ident["codename"]}/device.conf: NamiOS experimental starter pack for {ident["model"]}.\n\n'
        f'device {ident["codename"]}\n'
        f'\ttitle       {ident["model"]} (iOS {ios["version"]} — experimental)\n'
        f'\tvendor      {ident["vendor"]}\n'
        f'\tsoc         {ident["soc"]} ({ident["soc_codename"]}, {ident["soc_marketing"]}, {ident["gpu"]})\n'
        f'\tios         iOS {ios["version"]} ({ios["build"]}, declarative {ios["profile"]} persona)\n'
        f'\tkernel      xnu-12377.121.6 (MACHINE_CONFIG=NAMI generic)\n'
        f'\tboot        RAM-only fastboot boot (generic shim + XNU payload, v{ident["header_version"]})\n'
        f'\tsoc-args    devices/{ident["codename"]}/pull-soc.sh + tools/soc-args.py\n'
        f'\tstatus      bringup     todo      generated starter pack (unverified on hardware)\n'
    )

    # Sanity-parse both generated TOML files before returning
    tomllib.loads(device_toml)
    tomllib.loads(kexts_toml)

    return {
        "identity": ident,
        "cpu": cpu,
        "memory": {k: v for k, v in mem.items() if k != "banks"},
        "memory_banks": [(hex(b0), hex(sz)) for b0, sz in mem["banks"]],
        "vtimer_intid": vtimer,
        "counts": {
            "addrs_found": len(found_addrs),
            "addrs_total": len(addr_rows),
            "irqs_found": len(found_irqs),
            "irqs_total": len(irq_rows),
            "streams_found": len(found_streams),
            "streams_total": len(stream_rows),
        },
        "missing": {
            "addrs": missing_addrs,
            "irqs": missing_irqs,
            "streams": missing_streams,
        },
        "kexts": kexts,
        "kext_notes": kext_notes,
        "device_toml": device_toml,
        "kexts_toml": kexts_toml,
        "device_conf": device_conf,
    }


def write_device_pack(pack: dict[str, Any], out_dir: Path, *, force: bool = False) -> list[Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    pull_src = REPO / "devices" / "bramble" / "pull-soc.sh"
    pull_text = pull_src.read_text(encoding="utf-8") if pull_src.is_file() else (
        "#!/bin/bash\nset -e\nexec python3 -I \"$(dirname \"$0\")/../../tools/soc-args.py\" \"$@\"\n"
    )
    targets = {
        out_dir / "device.toml": pack["device_toml"],
        out_dir / "kexts.toml": pack["kexts_toml"],
        out_dir / "device.conf": pack["device_conf"],
        out_dir / "pull-soc.sh": pull_text,
    }
    if not force:
        existing = [p for p in targets if p.exists()]
        if existing:
            raise FileExistsError(
                f"Refusing to overwrite existing file(s) without --force: {', '.join(str(p) for p in existing)}"
            )
    written: list[Path] = []
    for path, content in targets.items():
        path.write_text(content, encoding="utf-8")
        if path.name == "pull-soc.sh":
            path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        written.append(path)
    return written


def validate_generated_pack(pack: dict[str, Any], devices_dir: Path) -> None:
    """Validate that the written device pack loads cleanly in installer.catalog and tools/mkadt.py."""
    codename = pack["identity"]["codename"]
    if str(REPO) not in sys.path:
        sys.path.insert(0, str(REPO))
    if str(TOOLS_DIR) not in sys.path:
        sys.path.insert(0, str(TOOLS_DIR))
    from installer.catalog import load_device_profile
    import mkadt

    load_device_profile(codename, devices_dir=devices_dir)
    dev_data = tomllib.loads((devices_dir / codename / "device.toml").read_text(encoding="utf-8"))
    root = mkadt.build(highmem=True, device=codename, device_data=dev_data)
    mkadt.apply_nami_board(root, repo_dir=str(REPO), codename=codename, device_data=dev_data)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Generate a starter NamiOS device pack from a Linux DTB.")
    ap.add_argument("dtb", help="Path to pulled Linux FDT (/sys/firmware/fdt or *.dtb)")
    ap.add_argument("--codename", help="Override device codename (default: inferred from DTB compatible/model)")
    ap.add_argument("--vendor", help="Override vendor name")
    ap.add_argument("--model", help="Override marketing model name")
    ap.add_argument("--header-version", help="Override Android boot image header version (e.g. 2, 3, 4)")
    ap.add_argument("--partition-size", type=int, help="Override boot partition size in bytes")
    ap.add_argument("--write", nargs="?", const="", metavar="DIR",
                    help="Write device.toml, kexts.toml, device.conf, pull-soc.sh (default dir: devices/<codename>)")
    ap.add_argument("--force", action="store_true", help="Overwrite existing files when using --write")
    ap.add_argument("--check-adt", action="store_true", help="Validate generated device.toml via mkadt.py & installer.catalog")
    ap.add_argument("--json", action="store_true", help="Emit JSON summary + generated file contents")
    args = ap.parse_args(argv)

    try:
        dtb_bytes = Path(args.dtb).read_bytes()
        pack = generate_device_pack(
            dtb_bytes,
            codename=args.codename,
            vendor=args.vendor,
            model=args.model,
            header_version=args.header_version,
            partition_size=args.partition_size,
        )
    except (OSError, ValueError, struct.error) as exc:
        print(f"fdt-to-device: {args.dtb}: {exc}", file=sys.stderr)
        return 2

    written: list[Path] = []
    if args.write is not None:
        codename = pack["identity"]["codename"]
        out_dir = Path(args.write).resolve() if args.write else (REPO / "devices" / codename)
        try:
            written = write_device_pack(pack, out_dir, force=args.force)
        except FileExistsError as exc:
            print(f"fdt-to-device: {exc}", file=sys.stderr)
            return 1
        if args.check_adt:
            validate_generated_pack(pack, out_dir.parent)
    elif args.check_adt:
        import tempfile
        with tempfile.TemporaryDirectory(prefix="fdt2dev-") as td:
            codename = pack["identity"]["codename"]
            write_device_pack(pack, Path(td) / codename, force=True)
            validate_generated_pack(pack, Path(td))

    if args.json:
        out = dict(pack)
        out["written"] = [str(p) for p in written]
        print(json.dumps(out, indent=2))
        return 0

    c = pack["counts"]
    if written:
        print(
            f"Generated NamiOS device pack '{pack['identity']['codename']}' ({pack['identity']['model']}, "
            f"{pack['identity']['soc']}/{pack['identity']['gpu']}) -> {written[0].parent}"
        )
        print(
            f"  FDT resolved: {c['addrs_found']}/{c['addrs_total']} addrs, "
            f"{c['irqs_found']}/{c['irqs_total']} irqs, {c['streams_found']}/{c['streams_total']} streams"
        )
        print(f"  Kexts ({len(pack['kexts'])}): {', '.join(pack['kexts'])}")
        for note in pack["kext_notes"]:
            print(f"  Note: {note}")
        print(
            f"  Next: ./installer/ios27-installer --device {pack['identity']['codename']} build --bringup ..."
        )
    else:
        sys.stdout.write(pack["device_toml"])
        print(
            f"# fdt-to-device summary: {pack['identity']['codename']} ({pack['identity']['soc']}/{pack['identity']['gpu']}), "
            f"{c['addrs_found']}/{c['addrs_total']} addrs, {c['irqs_found']}/{c['irqs_total']} irqs, "
            f"{c['streams_found']}/{c['streams_total']} streams, {len(pack['kexts'])} kexts",
            file=sys.stderr,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
