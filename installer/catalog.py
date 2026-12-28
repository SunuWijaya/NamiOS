"""Authoritative catalog of proprietary inputs, open-source artifacts, firmware groups,
host prerequisites, and canonical boot/ADT defaults for NamiOS (Pixel 5, iOS 27.3).

Every proprietary file listed here is supplied by the end user; nothing proprietary is
included in this repository or in prebuilt open-source release packs.
"""

from __future__ import annotations

import os
import shutil
import tomllib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

_REPO_ROOT = Path(__file__).resolve().parent.parent
_DEVICES_DIR = _REPO_ROOT / "devices"


@dataclass(frozen=True)
class DeviceProfile:
    codename: str
    model: str
    vendor: str
    soc: str
    soc_codename: str
    soc_marketing: str
    gpu: str
    gpu_chip_id: int
    ios_version: str
    ios_build: str
    ios_product_main: str
    ios_device_class_main: str
    ios_product_touchid: str
    ios_device_class_touchid: str
    boot_partition_size: int
    boot_header_version: str
    boot_os_version: str
    boot_os_patch_level: str
    boot_header_cmdline: str
    boot_avb_salt: str
    minimal_cmdline: tuple[str, ...]
    touchid_cmdline: tuple[str, ...]
    boot_defaults: dict[str, str]
    adt_config: dict[str, Any]
    gpu_boot_fw_files: tuple[str, ...]
    wlan_board_data: str
    modem_rfc: str
    factory_hint: str
    soc_addrs: dict[str, int]
    status: str = "reference"
    fdt_first: bool = False
    supports_touchid: bool = True
    boot_ramdisk_partition: str = "boot"
    init_boot_partition_size: int = 8 * 1024 * 1024
    vendor_boot_partition_size: int = 64 * 1024 * 1024

    @property
    def base_bootargs(self) -> list[str]:
        return [*self.minimal_cmdline, *(f"{k}={v}" for k, v in self.boot_defaults.items())]


def list_device_profiles(devices_dir: Path | None = None) -> list[str]:
    root = devices_dir or _DEVICES_DIR
    if not root.is_dir():
        return []
    return sorted(
        p.name for p in root.iterdir()
        if p.is_dir() and (p / "device.toml").is_file()
    )


def load_device_profile(codename: str = "redfin", devices_dir: Path | None = None) -> DeviceProfile:
    root = devices_dir or _DEVICES_DIR
    toml_path = root / codename / "device.toml"
    if not toml_path.is_file():
        raise FileNotFoundError(f"Unknown NamiOS device pack '{codename}' (missing {toml_path})")
    with toml_path.open("rb") as f:
        raw = tomllib.load(f)
    dev = raw["device"]
    ios = raw["ios"]
    boot = raw["boot"]
    adt = dict(raw.get("adt") or {})
    fw = raw.get("firmware") or {}
    soc_addrs = {k: int(v) for k, v in raw.get("soc", {}).get("addrs", {}).items()}
    return DeviceProfile(
        codename=str(dev["codename"]),
        model=str(dev["model"]),
        vendor=str(dev["vendor"]),
        soc=str(dev["soc"]),
        soc_codename=str(dev.get("soc_codename", "")),
        soc_marketing=str(dev.get("soc_marketing", "")),
        gpu=str(dev.get("gpu", "")),
        gpu_chip_id=int(dev.get("gpu_chip_id", 0)),
        ios_version=str(ios["version"]),
        ios_build=str(ios["build"]),
        ios_product_main=str(ios["product_main"]),
        ios_device_class_main=str(ios["device_class_main"]),
        ios_product_touchid=str(ios.get("product_touchid", ios["product_main"])),
        ios_device_class_touchid=str(ios.get("device_class_touchid", ios["device_class_main"])),
        boot_partition_size=int(boot["partition_size"]),
        boot_header_version=str(boot["header_version"]),
        boot_os_version=str(boot["os_version"]),
        boot_os_patch_level=str(boot["os_patch_level"]),
        boot_header_cmdline=str(boot["header_cmdline"]),
        boot_avb_salt=str(boot["avb_salt"]),
        minimal_cmdline=tuple(str(x) for x in boot["minimal_cmdline"]),
        touchid_cmdline=tuple(str(x) for x in boot.get("touchid_cmdline", ())),
        boot_defaults={str(k): str(v) for k, v in boot.get("defaults", {}).items()},
        adt_config=adt,
        gpu_boot_fw_files=tuple(str(x) for x in fw.get("gpu_boot_files", ())),
        wlan_board_data=str(fw.get("wlan_board_data", "")),
        modem_rfc=str(fw.get("modem_rfc", "")),
        factory_hint=str(fw.get("factory_hint", "")),
        soc_addrs=soc_addrs,
        status=str(dev.get("status", "reference")),
        fdt_first=bool(raw.get("soc", {}).get("fdt_first", False)),
        supports_touchid=bool(raw.get("features", {}).get("touchid", False)),
        boot_ramdisk_partition=str(boot.get("ramdisk_partition", "boot")).strip().lower() or "boot",
        init_boot_partition_size=int(boot.get("init_boot_partition_size", 8 * 1024 * 1024)),
        vendor_boot_partition_size=int(boot.get("vendor_boot_partition_size", 64 * 1024 * 1024)),
    )


ACTIVE_DEVICE: DeviceProfile = load_device_profile(os.environ.get("NAMI_DEVICE", "redfin"))

# Target iOS release & device profile (derived from devices/<NAMI_DEVICE>/device.toml)
IOS_VERSION = ACTIVE_DEVICE.ios_version
IOS_BUILD = ACTIVE_DEVICE.ios_build
IOS_PRODUCT_MAIN = ACTIVE_DEVICE.ios_product_main
IOS_DEVICE_CLASS_MAIN = ACTIVE_DEVICE.ios_device_class_main
IOS_PRODUCT_TOUCHID = ACTIVE_DEVICE.ios_product_touchid
IOS_DEVICE_CLASS_TOUCHID = ACTIVE_DEVICE.ios_device_class_touchid
PIXEL_CODENAME = ACTIVE_DEVICE.codename
PIXEL_MODEL = ACTIVE_DEVICE.model

# Known 24C69 filenames (fallback if BuildManifest.plist is absent in unpacked folders)
MAIN_IPSW_DEFAULTS = {
    "os_dmg": "141-81209-101.dmg",
    "os_aea": "141-81209-101.dmg.aea",
    "sysos_dmg": "141-81129-109.dmg",
    "sysos_aea": "141-81129-109.dmg.aea",
    "appos_dmg": "141-82350-110.dmg",
    "devicetree_im4p": "Firmware/all_flash/DeviceTree.d421ap.im4p",
    "devicetree_adt": "d421ap.adt",
}

TOUCHID_IPSW_DEFAULTS = {
    "os_dmg": "141-82506-101.dmg",
    "os_aea": "141-82506-101.dmg.aea",
    "sysos_dmg": "141-81412-109.dmg",
    "sysos_aea": "141-81412-109.dmg.aea",
}

# Boot image v3 / AVB parameters (from devices/<NAMI_DEVICE>/device.toml)
BOOT_PARTITION_SIZE = ACTIVE_DEVICE.boot_partition_size
BOOT_HEADER_VERSION = ACTIVE_DEVICE.boot_header_version
BOOT_OS_VERSION = ACTIVE_DEVICE.boot_os_version
BOOT_OS_PATCH_LEVEL = ACTIVE_DEVICE.boot_os_patch_level
BOOT_HEADER_CMDLINE = ACTIVE_DEVICE.boot_header_cmdline
BOOT_AVB_SALT = ACTIVE_DEVICE.boot_avb_salt

# Canonical [adt] settings (from devices/<NAMI_DEVICE>/device.toml)
DEFAULT_ADT_CONFIG: dict[str, Any] = {
    k: v for k, v in ACTIVE_DEVICE.adt_config.items() if k != "mesa"
}

# Canonical XNU boot-args (full list for compatibility; minimal list when kernel board defaults are active)
MINIMAL_BOOTARGS = list(ACTIVE_DEVICE.minimal_cmdline)
BASE_BOOTARGS = ACTIVE_DEVICE.base_bootargs


def build_cmdline(
    partition_name: str = "userdata",
    enable_touchid: bool = False,
    extra_args: list[str] | None = None,
    minimal: bool = False,
    device: DeviceProfile | None = None,
) -> str:
    """Build the canonical XNU boot-args line from a NamiOS device pack.

    With minimal=True, emits only the minimal override flags (relying on the
    kernel's compiled-in [boot.defaults] from nami_board_gen.h).
    """
    prof = device or ACTIVE_DEVICE
    args = list(prof.minimal_cmdline) if minimal else list(prof.base_bootargs)
    # Insert ufsroot immediately after rd=ufsroot0 / rd=namiroot0
    rd_idx = next((i for i, a in enumerate(args) if a.startswith("rd=")), len(args) - 1)
    args.insert(rd_idx + 1, f"ufsroot={partition_name}")
    if enable_touchid:
        args.extend(prof.touchid_cmdline)
    if not minimal:
        # INS-03: normal installer images restart into the boot slot instead of stopping in fastboot.
        # Kept out of devices/*/device.toml [boot.defaults] so pa27 RAM boots and bring-up images stay at 1.
        if not any(a.split("=", 1)[0] in ("sweetrebootfb", "namirebootfb") for a in args):
            args.append("sweetrebootfb=0")
    if extra_args:
        # Replace matching key=val args cleanly (XNU honors the first occurrence)
        extra_keys = {a.split("=", 1)[0] for a in extra_args if a.strip()}
        if "namirebootfb" in extra_keys:
            extra_keys.add("sweetrebootfb")
        elif "sweetrebootfb" in extra_keys:
            extra_keys.add("namirebootfb")
        args = [a for a in args if a.split("=", 1)[0] not in extra_keys]
        args.extend([a.strip() for a in extra_args if a.strip()])
    return " ".join(args)


def build_bringup_cmdline(
    partition_name: str = "userdata",
    extra_args: list[str] | None = None,
    device: DeviceProfile | None = None,
) -> str:
    """Build safe minimal XNU boot-args for first-boot bring-up on a new device.

    Keeps USB Ethernet (`sweetusb=2`), early serial/framebuffer logging, and `nami.nodefaults=1`
    so unverified peripheral defaults do not probe unknown hardware on an unfamiliar board.
    """
    prof = device or ACTIVE_DEVICE
    bringup_extras = ["nami.nodefaults=1", "sweetusb=2", "wdt=-1", *(extra_args or ())]
    return build_cmdline(
        partition_name=partition_name,
        enable_touchid=False,
        extra_args=bringup_extras,
        minimal=True,
        device=prof,
    )


# Required GPU firmware files embedded into boot ADT by tools/mkpayload.py --gpufw
GPU_BOOT_FW_FILES = ACTIVE_DEVICE.gpu_boot_fw_files


@dataclass(frozen=True)
class InputSlotSpec:
    id: str
    title: str
    required: bool
    category: str  # "apple", "google_qualcomm", "device_unique", "oss", "optional"
    summary: str
    where_to_get: str
    accepted_formats: tuple[str, ...]
    enables: str


def build_input_slots(device: DeviceProfile | None = None, *, bringup: bool = False) -> tuple[InputSlotSpec, ...]:
    """Return input slot specifications tailored to `device` (and optional `bringup` mode).

    In `bringup=True`, only the open-source NamiOS build pack (`oss_bundle`) is required:
    a porter can pack a RAM-bootable bring-up `boot.img` with zero proprietary Apple/Android files.
    """
    d = device or ACTIVE_DEVICE
    code = d.codename
    model = d.model
    soc = d.soc_marketing or d.soc.upper()
    hint = f" ({d.factory_hint})" if d.factory_hint else ""
    fw_formats = (
        f"{code}-*-factory-*.zip ({model} factory image)",
        f"image-{code}-*.zip + radio-{code}-*.img",
        f"vendor.img + radio-{code}-*.img",
        f"Pre-pulled fw-{code}/ + hexagon/ folder (or live ADB/TWRP pull)",
    )
    return (
        InputSlotSpec(
            id="ipsw_main",
            title=f"iOS {d.ios_version} IPSW ({d.ios_product_main} / {d.ios_device_class_main.upper()}, build {d.ios_build})",
            required=not bringup,
            category="apple",
            summary=(
                f"Apple's official iOS {d.ios_version} ({d.ios_build}) restore image for {d.ios_product_main} "
                f"({d.ios_device_class_main.upper()}). Provides the OS rootfs, SystemOS & AppOS Cryptexes, "
                "and Apple DeviceTree."
            ),
            where_to_get=(
                f"Download the official {d.ios_product_main} iOS {d.ios_version} ({d.ios_build}) Restore IPSW "
                "from Apple (e.g. via ipsw.me). You may drop the .ipsw file directly or a folder containing "
                "the 3 decrypted DMGs + d421ap.adt."
            ),
            accepted_formats=(
                f"{d.ios_product_main}_*_{d.ios_version}_{d.ios_build}_Restore.ipsw",
                "Folder with 141-81209-101.dmg, 141-81129-109.dmg, 141-82350-110.dmg + d421ap.adt",
            ),
            enables="Core iOS operating system, frameworks, apps, and Apple DeviceTree",
        ),
        InputSlotSpec(
            id="pixel_factory",
            title=f"{model} ({code}) Stock Firmware",
            required=not bringup,
            category="google_qualcomm",
            summary=(
                f"Qualcomm/OEM hardware firmware for {soc} ({d.gpu}): GPU microcode, "
                "Hexagon ADSP, speaker/audio firmware, Wi-Fi/BT, Modem/IPA, Venus video, Camera, and TA blobs."
            ),
            where_to_get=(
                f"Download the official {model} ({code}) stock factory image{hint} and drop it here, "
                f"run 'ios27-installer --device {code} pull-device' over ADB/TWRP, "
                f"or drop an extracted vendor.img + radio.img / fw-{code} folder."
            ),
            accepted_formats=fw_formats,
            enables="GPU acceleration, Wi-Fi, Bluetooth, Audio, Cellular/VoLTE, Video, Sensors",
        ),
        InputSlotSpec(
            id="oss_bundle",
            title="NamiOS Open-Source Build Pack",
            required=True,
            category="oss",
            summary=(
                "Compiled open-source NamiOS components (ZERO proprietary files): "
                "generic NamiOS XNU kernel, boot shim, NamiMetal (Mesa 25.0.7), RedwoodAudio HAL, "
                "NamiHaptics, NamiFPS, iOS 27 shims, SSH/shell tools, and pacstrip."
            ),
            where_to_get=(
                "Auto-detected if you have a local NamiOS build checkout, OR drop a "
                "namios-oss-*.tar.gz release pack (maintainers build it with "
                "'ios27-installer pack-oss')."
            ),
            accepted_formats=(
                "namios-oss-*.tar.gz / .tar.xz / .zip (prebuilt open-source release pack)",
                "Auto-detected from local NamiOS repo + ~/ios27-redfin-data/builds",
            ),
            enables="XNU kernel, bootloader shim, Adreno Metal driver, audio/haptics/FPS/UI shims",
        ),
        InputSlotSpec(
            id="pixel_device_unique",
            title=f"Your {model} Per-Device Calibration & Modem EFS (Recommended)",
            required=False,
            category="device_unique",
            summary=(
                f"Hardware-unique files from your own {model}: modem EFS partitions "
                "(modemst1, modemst2, fsg, fsc — hold your IMEI & radio NV) and /persist "
                "factory sensor/speaker calibration + /sys/devices/soc0."
            ),
            where_to_get=(
                "Cannot be downloaded because these files are unique to your physical phone. "
                f"Boot your {model} into TWRP, connect USB, and run 'ios27-installer --device {code} pull-device' "
                "(read-only) — or drop a previously pulled device-backup.tar.gz / folder."
            ),
            accepted_formats=(
                "Live read-only TWRP pull via USB ('pull-device')",
                "device-backup/ folder or .tar.gz containing rmtfs/*.img + persist/ + soc0/",
            ),
            enables="Cellular SIM/calls/VoLTE/mobile data, factory-calibrated ALS/gyro/accel sensors, TrustZone persist",
        ),
        InputSlotSpec(
            id="ipsw_touchid",
            title=f"iOS {d.ios_version} Touch ID IPSW ({d.ios_product_touchid}, build {d.ios_build})",
            required=False,
            category="apple",
            summary=(
                f"Optional second iOS {d.ios_version} ({d.ios_build}) IPSW for a Touch ID iPhone ({d.ios_product_touchid}). "
                "Only 1 library (libBKDM1.dylib, relinked via dsc-relink.py) and the biometrickitd.mesa "
                "launchd job are extracted so a hardware fingerprint sensor works as Touch ID."
            ),
            where_to_get=(
                f"Download {d.ios_product_touchid}_{d.ios_version}_{d.ios_build}_Restore.ipsw from Apple, "
                "OR drop pre-relinked libBKDM1.dylib + com.apple.biometrickitd.mesa.plist."
            ),
            accepted_formats=(
                f"{d.ios_product_touchid}_{d.ios_version}_{d.ios_build}_Restore.ipsw",
                "Folder containing pre-relinked libBKDM1.dylib + mesa launchd plist",
            ),
            enables="Fingerprint sensor as Apple Touch ID (enrolment, unlock, Rest Finger to Open)",
        ),
        InputSlotSpec(
            id="ssh_pubkey",
            title="SSH Public Key (Optional)",
            required=False,
            category="optional",
            summary=(
                "Installed into /private/var/root/.ssh/authorized_keys and mobile's "
                "authorized_keys so you can SSH over USB Ethernet (192.168.7.2) with Dropbear."
            ),
            where_to_get=(
                "Drop your ~/.ssh/id_ed25519.pub (or id_rsa.pub) file, paste your public key "
                "in the UI, or let the installer auto-detect ~/.ssh/*.pub."
            ),
            accepted_formats=("*.pub (OpenSSH public key)",),
            enables="Passwordless root/mobile SSH access over USB Ethernet (192.168.7.2)",
        ),
        InputSlotSpec(
            id="twrp_img",
            title=f"TWRP Recovery Image for {model} ({code}) (Optional)",
            required=False,
            category="optional",
            summary=(
                f"Official TWRP image for {model} ({code}). Used only if you want the installer "
                "to automatically RAM-boot TWRP over Fastboot for pulling device files, reading logs, "
                "or direct flashing."
            ),
            where_to_get=f"Download twrp-*-{code}.img from https://twrp.me/.",
            accepted_formats=(f"twrp-*-{code}.img",),
            enables="One-click RAM boot into TWRP for firmware pull, boot reports, and direct USB flashing",
        ),
        InputSlotSpec(
            id="kexts",
            title="Drop-In NamiOS Driver Kexts (Optional)",
            required=False,
            category="optional",
            summary=(
                "Standalone precompiled ARM64 NamiOS `.kext` driver modules (`NAMI_KEXT_META`). "
                "Validated against the base kernel's KPI ABI before building and prelinked into "
                "the boot payload via `tools/mkpayload.py --kext` without compiling XNU."
            ),
            where_to_get=(
                f"Build device kexts with `python3 tools/build-device-kexts.py --device {code} --out OUT` "
                f"or drop a `namios-kexts-{code}-*.tar.gz` / `.zip` pack or folder here "
                "(or pass `--kexts DIR_OR_TARBALL` on the CLI)."
            ),
            accepted_formats=(
                f"namios-kexts-{code}-*.tar.gz / .zip (release kext pack archive)",
                "*.kext (relocatable ARM64 Mach-O with NAMI_KEXT_META)",
                "Folder containing *.kext files",
            ),
            enables="Drop-in hardware drivers on top of a generic NamiOS base kernel without recompiling XNU",
        ),
    )


INPUT_SLOTS: tuple[InputSlotSpec, ...] = build_input_slots(ACTIVE_DEVICE)

INPUT_SLOT_MAP: dict[str, InputSlotSpec] = {s.id: s for s in INPUT_SLOTS}


@dataclass(frozen=True)
class FirmwareGroupSpec:
    id: str
    label: str
    required_for_boot: bool
    source: str  # "vendor", "radio", "device_unique"
    description: str
    expected_files: tuple[str, ...]  # relative to staged fw root or hexagon/fpc root


def firmware_groups_for(device: DeviceProfile | None = None) -> tuple[FirmwareGroupSpec, ...]:
    """Build firmware group expectations from a device pack (defaults to ACTIVE_DEVICE)."""
    dev = device or ACTIVE_DEVICE
    gpu_files = tuple(dev.gpu_boot_fw_files)
    wlan_board_data = dev.wlan_board_data.strip()
    wifi_expected = ["fw/modem/wlanmdsp.mbn", "fw/modem/modemuw.jsn"]
    if wlan_board_data:
        wifi_expected.append(f"fw/modem/{wlan_board_data}")
    dev_label = dev.model.replace("Google ", "") if dev.vendor == "Google" else dev.model
    wifi_description = f"WLAN user PD and {dev_label} board data"
    if wlan_board_data:
        wifi_description += f" ({wlan_board_data})"
    return (
        FirmwareGroupSpec(
            id="gpu",
            label=f"{dev.gpu} GPU",
            required_for_boot=True,
            source="vendor",
            description="GMU, SQE microcode, and ZAP shader embedded in boot ADT",
            expected_files=tuple(f"gpufw/{name}" for name in gpu_files),
        ),
        FirmwareGroupSpec(
            id="adsp",
            label="Hexagon ADSP & Speakers",
            required_for_boot=False,
            source="vendor",
            description="Audio DSP, PD JSON tables, and CS35L41 stereo speaker firmware",
            expected_files=("fw/adsp.mdt", "fw/adspr.jsn", "fw/adsps.jsn", "fw/adspua.jsn"),
        ),
        FirmwareGroupSpec(
            id="wifi",
            label="Wi-Fi",
            required_for_boot=False,
            source="vendor",
            description=wifi_description,
            expected_files=tuple(wifi_expected),
        ),
        FirmwareGroupSpec(
            id="bluetooth",
            label="Bluetooth (WCN3998)",
            required_for_boot=False,
            source="vendor",
            description="Rampatch TLV and NVM calibration binaries",
            expected_files=("fw/crbtfw32.tlv", "fw/crnv32.bin"),
        ),
        FirmwareGroupSpec(
            id="modem",
            label="Cellular Modem & RF Cards",
            required_for_boot=False,
            source="radio",
            description="MPSS modem firmware and per-board RFC modules (549_38_0.mbn)",
            expected_files=("fw/modem/modem.mdt", "fw/modem/modemr.jsn", "fw/modem/549_38_0.mbn"),
        ),
        FirmwareGroupSpec(
            id="ipa_volte",
            label="IPA Cellular Data & VoLTE MCFG",
            required_for_boot=False,
            source="vendor",
            description="IPA offload firmware and carrier VoLTE MCFG profiles",
            expected_files=("fw/ipa/ipa_fws.mdt", "fw/mbn/mcfg_sw/mbn_sw.dig"),
        ),
        FirmwareGroupSpec(
            id="venus_cam",
            label="Venus Video & Camera ICP",
            required_for_boot=False,
            source="vendor",
            description="Hardware H.264/HEVC video decoder (Venus) and Titan 175 ICP",
            expected_files=("fw/venus/venus.mdt", "fw/CAMERA_ICP.elf"),
        ),
        FirmwareGroupSpec(
            id="fpc_ta",
            label="Touch ID TrustZone TA",
            required_for_boot=False,
            source="vendor",
            description="FPC fingerprint Trusted Application (fpctzappfingerprint)",
            expected_files=("fpc/ta/fpctzappfingerprint.mdt",),
        ),
        FirmwareGroupSpec(
            id="hexagon_vendor",
            label="Sensors Registry & ACDB",
            required_for_boot=False,
            source="vendor",
            description="ADSP sensor configs, ACDB audio calibration, and DSP shared libs",
            expected_files=("hexagon/vendor/etc/sensors/sns_reg_config", "hexagon/vendor/etc/acdbdata/General_cal.acdb"),
        ),
        FirmwareGroupSpec(
            id="rmtfs_efs",
            label="Per-Device Modem EFS (IMEI)",
            required_for_boot=False,
            source="device_unique",
            description="Your phone's modemst1/modemst2/fsg/fsc images for SIM & cellular",
            expected_files=(
                "fw/rmtfs/modemst1.img",
                "fw/rmtfs/modemst2.img",
                "fw/rmtfs/fsg.img",
                "fw/rmtfs/fsc.img",
            ),
        ),
        FirmwareGroupSpec(
            id="persist_cal",
            label="Per-Device /persist Calibration",
            required_for_boot=False,
            source="device_unique",
            description="Your phone's factory sensor calibration and TrustZone persist data",
            expected_files=("hexagon/persist/sensors/als.csv",),
        ),
    )


FIRMWARE_GROUPS: tuple[FirmwareGroupSpec, ...] = firmware_groups_for(ACTIVE_DEVICE)


@dataclass
class ToolCheck:
    name: str
    path: str | None
    required_for: str
    install_hint: str
    available: bool = field(init=False)

    def __post_init__(self) -> None:
        self.available = self.path is not None

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "path": self.path,
            "available": self.available,
            "required_for": self.required_for,
            "install_hint": self.install_hint,
        }


def find_executable(names: tuple[str, ...]) -> str | None:
    extra_dirs = [
        str(Path.home() / "bin"),
        "/usr/sbin",
        "/sbin",
        "/usr/local/bin",
        str(Path.home() / "redfin27-build" / "toolchain" / "bin"),
        str(Path.home() / "redfin-build" / "toolchain" / "bin"),
    ]
    path_env = os.environ.get("PATH", "")
    search_path = os.pathsep.join([path_env, *extra_dirs])
    for name in names:
        hit = shutil.which(name, path=search_path)
        if hit:
            return hit
    return None


def check_host_tools() -> list[ToolCheck]:
    """Probe host binaries required for rootless extraction, building, and flashing."""
    specs = [
        (
            "apfs-fuse",
            ("apfs-fuse",),
            "Mounting decrypted Apple APFS DMGs (rootless)",
            "Install apfs-fuse (https://github.com/sgan81/apfs-fuse) and ensure fusermount3 is installed",
        ),
        (
            "ipsw",
            ("ipsw",),
            "Decrypting Apple .dmg.aea files and extracting DeviceTree.im4p",
            "Install blacktop/ipsw (https://github.com/blacktop/ipsw/releases)",
        ),
        (
            "rsync",
            ("rsync",),
            "Staging iOS 27.3 rootfs and Cryptex trees",
            "sudo apt install rsync",
        ),
        (
            "debugfs",
            ("debugfs",),
            "Rootless extraction of Google Pixel 5 vendor.img (ext4)",
            "sudo apt install e2fsprogs",
        ),
        (
            "mcopy",
            ("mcopy",),
            "Rootless extraction of Pixel 5 radio.img (FAT modem partition)",
            "sudo apt install mtools",
        ),
        (
            "gcc",
            ("gcc", "clang"),
            "Compiling tools/pacstrip if not already in the open-source pack",
            "sudo apt install gcc libssl-dev",
        ),
        (
            "ldid",
            ("ldid",),
            "Ad-hoc codesigning relinked libBKDM1.dylib (only needed for Touch ID IPSW)",
            "Install ProcursusTeam/ldid (or run tools/agent/localbuild/setup.sh ldid)",
        ),
        (
            "adb",
            ("adb", "adb.exe"),
            "Pulling firmware/calibration from Pixel 5 & TWRP direct flashing",
            "sudo apt install adb (or Android Platform Tools)",
        ),
        (
            "fastboot",
            ("fastboot", "fastboot.exe"),
            "Booting TWRP, RAM-boot testing, and flashing boot.img",
            "sudo apt install fastboot (or Android Platform Tools)",
        ),
    ]
    return [ToolCheck(name=n, path=find_executable(bins), required_for=req, install_hint=hint) for n, bins, req, hint in specs]
