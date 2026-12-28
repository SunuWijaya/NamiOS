"""Authoritative catalog of proprietary inputs, open-source artifacts, firmware groups,
host prerequisites, and canonical boot/ADT defaults for NamiOS (Pixel 5, iOS 27.3).

Every proprietary file listed here is supplied by the end user; nothing proprietary is
included in this repository or in prebuilt open-source release packs.
"""

from __future__ import annotations

import os
import shutil
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from . import default_data_dir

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


_IPHONES = {"iPhone12,3": "iPhone 11 Pro", "iPhone14,6": "iPhone SE (3rd generation)"}


def build_input_slots(device: DeviceProfile | None = None, *, bringup: bool = False) -> tuple[InputSlotSpec, ...]:
    """Return input slot specifications tailored to `device` (and optional `bringup` mode).

    In `bringup=True`, only the open-source NamiOS build pack (`oss_bundle`) is required:
    a porter can pack a RAM-bootable bring-up `boot.img` with zero proprietary Apple/Android files.
    """
    d = device or ACTIVE_DEVICE
    code = d.codename
    main, touch = (_IPHONES.get(p, p) for p in (d.ios_product_main, d.ios_product_touchid))
    hint = f" ({d.factory_hint})" if d.factory_hint else ""
    return (
        InputSlotSpec(
            id="oss_bundle",
            title="NamiOS release",
            required=True,
            category="oss",
            summary="The kernel, boot shim, Metal driver and phone tools, all open source.",
            where_to_get="The installer downloads the newest release for you. Building from source also works: it finds your builds.",
            accepted_formats=("namios-oss-*.tar.gz from the project's releases", "a NamiOS checkout with its builds"),
            enables="Everything NamiOS adds",
        ),
        InputSlotSpec(
            id="ipsw_main",
            title=f"iOS {d.ios_version} for the {main} (IPSW)",
            required=not bringup,
            category="apple",
            summary=f"Apple's own system file for iOS {d.ios_version} ({d.ios_build}), about 11 GB.",
            where_to_get=f"https://ipsw.me/download/{d.ios_product_main}/{d.ios_build}/",
            accepted_formats=(
                f"{d.ios_product_main}*_{d.ios_version}_{d.ios_build}_Restore.ipsw",
                "a folder with its decrypted disk images and device tree",
            ),
            enables="iOS itself",
        ),
        InputSlotSpec(
            id="pixel_factory",
            title=f"{d.model} ({code}) factory image",
            required=not bringup,
            category="google_qualcomm",
            summary=f"The phone's stock firmware for its chips{hint}.",
            where_to_get=f"https://developers.google.com/android/images#{code}",
            accepted_formats=(
                f"{code}-*-factory-*.zip",
                f"image-{code}-*.zip or vendor.img, with radio-{code}-*.img",
                "a folder made by 'Copy from the phone'",
            ),
            enables="Graphics, Wi-Fi, Bluetooth, sound, cellular, video and sensors",
        ),
        InputSlotSpec(
            id="pixel_device_unique",
            title="Your phone's own data",
            required=False,
            category="device_unique",
            summary="Modem data and sensor calibration that exist only on your phone. They stay on this computer and on the phone.",
            where_to_get="Start TWRP on the phone, connect it and choose 'Copy from the phone'. That only reads.",
            accepted_formats=("the folder that the copy made, or a .tar.gz of it",),
            enables="Calls, mobile data and calibrated sensors",
        ),
        InputSlotSpec(
            id="ipsw_touchid",
            title=f"iOS {d.ios_version} for the {touch} (IPSW)",
            required=False,
            category="apple",
            summary="A second system file, from an iPhone with a Touch ID button. The installer takes two files out of it.",
            where_to_get=f"https://ipsw.me/download/{d.ios_product_touchid}/{d.ios_build}/",
            accepted_formats=(
                f"{d.ios_product_touchid}_{d.ios_version}_{d.ios_build}_Restore.ipsw",
                "libBKDM1.dylib and com.apple.biometrickitd.mesa.plist from an earlier build",
            ),
            enables="Touch ID with the phone's fingerprint sensor",
        ),
        InputSlotSpec(
            id="twrp_img",
            title=f"TWRP for {code}",
            required=False,
            category="optional",
            summary="A recovery system. The installer starts it from memory to copy files, read logs and install.",
            where_to_get="https://twrp.me/Devices/",
            accepted_formats=(f"twrp-*-{code}.img",),
            enables="Copying from the phone and installing over USB",
        ),
        InputSlotSpec(
            id="kexts",
            title="Extra kexts",
            required=False,
            category="optional",
            summary="Drivers to use instead of, or next to, those in the release.",
            where_to_get="A release's kext pack, a community kext, or your own (docs/building-and-releasing-kexts.md).",
            accepted_formats=(f"namios-kexts-{code}-*.tar.gz or .zip", "*.kext, or a folder of them"),
            enables="Other drivers from the start",
        ),
        InputSlotSpec(
            id="ssh_pubkey",
            title="SSH public key",
            required=False,
            category="optional",
            summary="For a root shell on the phone over USB (192.168.7.2).",
            where_to_get="Your .pub file. One in your .ssh folder is found by itself.",
            accepted_formats=("*.pub",),
            enables="SSH access",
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
    """A program on this computer: in the installer's own platform-tools folder, on PATH, or where Google's tools usually are."""
    home = Path.home()
    exe = ".exe" if sys.platform == "win32" else ""
    own = default_data_dir() / "platform-tools"
    for name in names:
        if (own / f"{name}{exe}").is_file():
            return str(own / f"{name}{exe}")
    extra_dirs = [
        home / "bin", "/usr/sbin", "/sbin", "/usr/local/bin", "/opt/homebrew/bin",
        home / "Library" / "Android" / "sdk" / "platform-tools",
        home / "Android" / "Sdk" / "platform-tools",
        home / "AppData" / "Local" / "Android" / "Sdk" / "platform-tools",
    ]
    search_path = os.pathsep.join([os.environ.get("PATH", ""), *map(str, extra_dirs)])
    for name in names:
        if hit := shutil.which(name, path=search_path):
            return hit
    return None


def check_host_tools() -> list[ToolCheck]:
    """The programs the installer does not bring along: only what talks to the phone."""
    hint = "Get Android platform-tools in the installer, or from " + "https://developer.android.com/studio/releases/platform-tools"
    return [
        ToolCheck("adb", find_executable(("adb", "adb.exe")), "Reading files from the phone, and installing from TWRP", hint),
        ToolCheck("fastboot", find_executable(("fastboot", "fastboot.exe")), "Starting an image from memory, and installing", hint),
    ]
