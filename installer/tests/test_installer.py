"""Comprehensive host test suite for the NamiOS installer (Web UI + CLI + codecs + safety guards).

All tests run 100% locally in temporary directories using synthetic fixtures or mocked subprocesses;
nothing here touches a physical Pixel 5 or commits any proprietary files.
"""

from __future__ import annotations

import gzip
import hashlib
import io
import json
import os
import plistlib
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from installer import InstallerError  # noqa: E402
from installer.builder import (  # noqa: E402
    _seed_ios27_var_and_prefs,
    build_boot_image,
)
from installer.catalog import (  # noqa: E402
    BOOT_PARTITION_SIZE,
    GPU_BOOT_FW_FILES,
    IOS_BUILD,
    build_cmdline,
)
from installer.cli import build_parser, main as cli_main  # noqa: E402
from installer.device import (  # noqa: E402
    _twrp_gzip_dd_cmd,
    _verify_twrp_chunk,
    flash_device,
    probe_device,
    pull_from_device,
    validate_write_partition,
)
from installer.oss_pack import (  # noqa: E402
    OSS_MANIFEST_NAME,
    assert_non_proprietary_path,
    resolve_oss_bundle,
    sha256_file,
)
from installer.rootfs import Rootfs, mkapfs  # noqa: E402
from installer.scanner import scan_inputs  # noqa: E402
from installer.server import DEFAULT_PORT, create_server  # noqa: E402
from installer.sparse import (  # noqa: E402
    FBPK_ENTRY_FMT,
    FBPK_HEADER_FMT,
    FBPK_MAGIC,
    extract_fbpk_entry,
    is_fbpk,
    is_sparse,
    parse_fbpk,
    raw_to_sparse,
    sparse_to_raw,
)
from installer.twrp import build_twrp_zip  # noqa: E402


# ---- Helpers for synthetic test fixtures ----

def _make_fake_ipsw(path: Path, products: list[str], build: str = IOS_BUILD, dev_class: str = "d421ap") -> Path:
    bm = {
        "ProductVersion": "27.3",
        "ProductBuildVersion": build,
        "SupportedProductTypes": products,
        "BuildIdentities": [
            {
                "Info": {"DeviceClass": dev_class, "RestoreBehavior": "Erase"},
                "Manifest": {
                    "OS": {"Info": {"Path": "141-81209-101.dmg.aea"}},
                    "Cryptex1,SystemOS": {"Info": {"Path": "141-81129-109.dmg.aea"}},
                    "Cryptex1,AppOS": {"Info": {"Path": "141-82350-110.dmg"}},
                    "DeviceTree": {"Info": {"Path": f"Firmware/all_flash/DeviceTree.{dev_class}.im4p"}},
                },
            }
        ],
    }
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("BuildManifest.plist", plistlib.dumps(bm, fmt=plistlib.FMT_XML))
    return path


def _make_fake_fbpk_radio(path: Path, payload: bytes) -> Path:
    hdr_sz = struct.calcsize(FBPK_HEADER_FMT)
    ent_sz = struct.calcsize(FBPK_ENTRY_FMT)
    assert hdr_sz == 84 and ent_sz == 56
    total_sz = hdr_sz + ent_sz + len(payload)
    hdr = struct.pack(FBPK_HEADER_FMT, FBPK_MAGIC, 1, b"SSD:g7250-test", 1, total_sz)
    ent = struct.pack(FBPK_ENTRY_FMT, 1, b"modem", len(payload), total_sz, 0x12345678)
    path.write_bytes(hdr + ent + payload)
    return path


def _make_fake_factory_zip(path: Path) -> Path:
    inner_buf = io.BytesIO()
    with zipfile.ZipFile(inner_buf, "w") as z2:
        z2.writestr("android-info.txt", "require board=redfin\n")
        # Minimal ext4 magic at 1024+56
        ext4 = bytearray(4096)
        ext4[1024 + 56 : 1024 + 58] = b"\x53\xef"
        z2.writestr("vendor.img", bytes(ext4))

    fat_boot = bytearray(512)
    fat_boot[0:3] = b"\xeb\x3c\x90"
    fat_boot[510:512] = b"\x55\xaa"
    hdr_sz = struct.calcsize(FBPK_HEADER_FMT)
    ent_sz = struct.calcsize(FBPK_ENTRY_FMT)
    radio_bytes = (
        struct.pack(FBPK_HEADER_FMT, FBPK_MAGIC, 1, b"SSD:g7250-test", 1, hdr_sz + ent_sz + len(fat_boot))
        + struct.pack(FBPK_ENTRY_FMT, 1, b"modem", len(fat_boot), hdr_sz + ent_sz + len(fat_boot), 0)
        + bytes(fat_boot)
    )
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("redfin-up1a.test/radio-redfin-g7250-test.img", radio_bytes)
        zf.writestr("redfin-up1a.test/image-redfin-up1a.test.zip", inner_buf.getvalue())
    return path


def _make_fake_oss_tar(path: Path, tamper: bool = False) -> Path:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td) / "namios-oss"
        files_spec = {
            "kernel/kernel.development.nami": b"FAKEKERN" * 64,
            "shim/shim-Image.lz4": b"\x04\x22\x4d\x18" + b"\x00" * 64,
            "rootfs/System/Library/Extensions/NamiMetal.bundle/NamiMetal": b"HM" * 32,
            "rootfs/System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver/RedwoodAudio": b"RA" * 32,
            "rootfs/private/var/local/bin/dash": b"DASH" * 16,
        }
        manifest_files = {}
        for rel, content in files_spec.items():
            fp = root / rel
            fp.parent.mkdir(parents=True, exist_ok=True)
            fp.write_bytes(content)
            h = hashlib.sha256(content).hexdigest()
            if tamper and rel.startswith("kernel/"):
                h = "0" * 64
            manifest_files[rel] = {"sha256": h, "size": len(content), "mode": "0o755"}
        manifest = {
            "schema": 1,
            "name": "namios-oss",
            "version": "0.1.0",
            "git_sha": "deadbeef01",
            "proprietary_files_included": False,
            "files": manifest_files,
        }
        (root / OSS_MANIFEST_NAME).write_text(json.dumps(manifest), encoding="utf-8")
        with tarfile.open(path, "w:gz") as tf:
            tf.add(root, arcname="namios-oss")
    return path


def _make_minimal_macho_kernel(path: Path) -> Path:
    """Create a minimal valid 64-bit ARM64 Mach-O with __TEXT segment + LC_UNIXTHREAD for mkpayload.py."""
    # Single __TEXT segment covering file [0..0x4000] mapped at 0xfffffe0007004000 (fileoff=0)
    page = 0x4000
    vmaddr = 0xFFFFFE0008000000
    entry_pc = vmaddr + 0x1000

    # LC_SEGMENT_64 (72 bytes, 0 sections)
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19,  # LC_SEGMENT_64
        72,
        b"__TEXT".ljust(16, b"\x00"),
        vmaddr,
        page,
        0,
        page,
        5,
        5,
        0,
        0,
    )
    # LC_UNIXTHREAD: header (8) + flavor (4) + count (4) + arm_thread_state64 (34 * 8 = 272) = 288
    regs = [0] * 34
    regs[32] = entry_pc  # pc
    thread_cmd = struct.pack("<IIII", 0x5, 16 + 34 * 8, 6, 68) + struct.pack("<34Q", *regs)
    cmds = seg_cmd + thread_cmd
    mach_hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(cmds), 0, 0)
    blob = bytearray(page)
    blob[: len(mach_hdr)] = mach_hdr
    blob[len(mach_hdr) : len(mach_hdr) + len(cmds)] = cmds
    path.write_bytes(bytes(blob))
    return path


def _make_minimal_d421ap_adt(path: Path) -> Path:
    """Create a tiny valid D421AP-shaped Apple DeviceTree for testing mkadt.py + build_boot_image."""
    tools_dir = REPO_ROOT / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))
    import adt  # noqa: E402

    def node(name: str, props: list[tuple[str, bytes]], children=None):
        n = adt.Node()
        n.props = [("name", 0, name.encode() + b"\x00")] + [(k, 0, v) for k, v in props]
        n.children = children or []
        return n

    haptics = node("haptics", [("AAPL,phandle", struct.pack("<I", 3)), ("actuator-type", b"closed-loop\x00")])
    product = node(
        "product",
        [
            ("AAPL,phandle", struct.pack("<I", 2)),
            ("product-name", b"iPhone 11 Pro\x00"),
            ("baseband-chipset", b"ice19\x00"),
        ],
        [haptics],
    )
    backlight = node(
        "backlight",
        [
            ("AAPL,phandle", struct.pack("<I", 4)),
            ("max-nit-value", struct.pack("<I", 800)),
            ("LmaxProduct", struct.pack("<I", 800 << 16)),
        ],
    )
    root = node("device-tree", [("AAPL,phandle", struct.pack("<I", 1))], [product, backlight])
    path.write_bytes(adt.serialize(root))
    return path


# ---- 1. Sparse image & FBPK tests ----

def test_sparse_roundtrip_and_zero_compression(tmp_path: Path):
    raw_in = tmp_path / "in.img"
    simg = tmp_path / "out.simg"
    raw_out = tmp_path / "roundtrip.img"

    blk = 4096
    # 64 blocks: mixed non-zero data + large zero gaps + non-zero tail
    buf = bytearray(64 * blk)
    buf[0 : 3 * blk] = os.urandom(3 * blk)
    buf[20 * blk : 22 * blk] = b"\xAB" * (2 * blk)
    buf[63 * blk : 64 * blk] = os.urandom(blk)
    raw_in.write_bytes(bytes(buf))

    assert not is_sparse(raw_in)
    stats = raw_to_sparse(raw_in, simg, block_size=blk)
    assert is_sparse(simg)
    assert stats["raw_blocks"] == 6
    assert stats["skipped_blocks"] == 58
    assert stats["sparse_bytes"] < len(buf) // 4

    out_len = sparse_to_raw(simg, raw_out)
    assert out_len == len(buf)
    assert raw_out.read_bytes() == bytes(buf)


def test_fbpk_parse_and_extract(tmp_path: Path):
    fat_payload = bytearray(2048)
    fat_payload[0:3] = b"\xeb\x3c\x90"
    fat_payload[510:512] = b"\x55\xaa"
    fat_payload[1024:1032] = b"MODEMIMG"

    radio = _make_fake_fbpk_radio(tmp_path / "radio-redfin-test.img", bytes(fat_payload))
    assert is_fbpk(radio)
    ver, entries = parse_fbpk(radio)
    assert ver == "SSD:g7250-test"
    assert len(entries) == 1 and entries[0].name == "modem"

    out_fat = tmp_path / "modem.fat"
    sz = extract_fbpk_entry(radio, out_fat, entry_name="modem")
    assert sz == len(fat_payload)
    assert out_fat.read_bytes() == bytes(fat_payload)

    # Also test raw FAT passthrough
    out_fat2 = tmp_path / "modem2.fat"
    sz2 = extract_fbpk_entry(out_fat, out_fat2, entry_name="modem")
    assert sz2 == len(fat_payload)
    assert out_fat2.read_bytes() == bytes(fat_payload)


# ---- 2. Catalog, cmdline & proprietary exclusion tests ----

def test_build_cmdline_variants():
    from installer.catalog import build_bringup_cmdline, list_device_profiles, load_device_profile

    cl_default = build_cmdline(partition_name="userdata", enable_touchid=False)
    assert "rd=ufsroot0 ufsroot=userdata " in cl_default
    assert "sweettouchid=1" not in cl_default
    assert "sweetdsc=6" not in cl_default
    assert "sweetrebootfb=0" in cl_default.split()
    assert len(cl_default.encode("utf-8")) <= 591

    cl_tid = build_cmdline(partition_name="ios27", enable_touchid=True, extra_args=["sweetfb_hz=60"])
    assert "rd=ufsroot0 ufsroot=ios27 " in cl_tid
    assert "sweettouchid=1 sweetdsc=6" in cl_tid
    assert "sweetfb_hz=60" in cl_tid
    assert "sweetrebootfb=0" in cl_tid.split()

    # INS-03: normal installer cmdline sets sweetrebootfb=0 and stays under the 591-byte limit
    # across all device packs (including redfin with Touch ID enabled), while bring-up omits it
    # and extra_args overrides win.
    for codename in list_device_profiles():
        prof = load_device_profile(codename)
        assert "sweetrebootfb" not in prof.boot_defaults
        assert "namirebootfb" not in prof.boot_defaults
        for tid in (False, True):
            cl = build_cmdline(partition_name="userdata", enable_touchid=tid, device=prof)
            assert "sweetrebootfb=0" in cl.split(), f"{codename} tid={tid} missing sweetrebootfb=0"
            assert len(cl.encode("utf-8")) <= 591, f"{codename} tid={tid} cmdline too long: {len(cl)}"
        cl_bringup = build_bringup_cmdline(partition_name="userdata", device=prof)
        assert "sweetrebootfb=0" not in cl_bringup.split()
        assert "namirebootfb=0" not in cl_bringup.split()

    cl_override = build_cmdline(partition_name="userdata", enable_touchid=True, extra_args=["sweetrebootfb=1"])
    assert "sweetrebootfb=1" in cl_override.split()
    assert "sweetrebootfb=0" not in cl_override.split()
    assert len(cl_override.encode("utf-8")) <= 591

    cl_override_nami = build_cmdline(partition_name="userdata", enable_touchid=True, extra_args=["namirebootfb=1"])
    assert "namirebootfb=1" in cl_override_nami.split()
    assert "sweetrebootfb=0" not in cl_override_nami.split()
    assert len(cl_override_nami.encode("utf-8")) <= 591


def test_proprietary_denylist_blocks_apple_and_firmware():
    forbidden = [
        "rootfs/System/Library/xpc/launchd.plist",
        "rootfs/private/var/local/dsc-alt/libBKDM1.dylib",
        "hmetal-cache-seed.tgz",
        "fw/adsp.mdt",
        "fw/adsp.b00",
        "fw/modem/549_38_0.mbn",
        "fw/rmtfs/modemst1.img",
        "persist.img",
        "foo/bar/secret.key",
        "iPhone12,3.ipsw",
        "141-81209-101.dmg.aea",
    ]
    for p in forbidden:
        with pytest.raises(InstallerError):
            assert_non_proprietary_path(p)

    # Clean OSS paths pass
    for ok in (
        "kernel/kernel.development.nami",
        "shim/shim-Image.lz4",
        "rootfs/System/Library/Extensions/NamiMetal.bundle/NamiMetal",
        "rootfs/private/var/local/bin/namictl",
        "host/pacstrip",
    ):
        assert_non_proprietary_path(ok)


# ---- 3. Smart input scanner & OSS pack verification ----

def test_scanner_classifies_all_slots(tmp_path: Path):
    inp = tmp_path / "inputs"
    inp.mkdir()

    _make_fake_ipsw(inp / "iPhone12,3,iPhone12,5_27.3_24C69_Restore.ipsw", ["iPhone12,3", "iPhone12,5"], IOS_BUILD, "d421ap")
    _make_fake_ipsw(inp / "iPhone14,6_27.3_24C69_Restore.ipsw", ["iPhone14,6"], IOS_BUILD, "d49ap")
    _make_fake_ipsw(inp / "iPhone16,1_27.3_24C69_Restore.ipsw", ["iPhone16,1"], IOS_BUILD, "d83ap")
    _make_fake_factory_zip(inp / "redfin-up1a.231105.001.b2-factory-deadbeef.zip")
    _make_fake_oss_tar(inp / "namios-oss-test.tar.gz")
    (inp / "id_ed25519.pub").write_text("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAITest user@host\n", encoding="utf-8")
    (inp / "twrp-3.7.0_11-0-redfin.img").write_bytes(b"ANDROID!" + b"\x00" * 4096)

    # Per-device backup directory
    dev_dir = inp / "device-backup"
    (dev_dir / "rmtfs").mkdir(parents=True)
    for n in ("modemst1.img", "modemst2.img", "fsg.img", "fsc.img"):
        (dev_dir / "rmtfs" / n).write_bytes(b"\x01" * 4096)
    (dev_dir / "persist" / "sensors").mkdir(parents=True)
    (dev_dir / "persist" / "sensors" / "als.csv").write_text("1,2,3\n", encoding="utf-8")

    report = scan_inputs(input_dir=inp, pf27_dir=tmp_path / "no-pf27", work_dir=tmp_path)
    assert report["can_build"] is True
    assert report["touchid_available"] is True
    slots = {s["id"]: s for s in report["slots"]}
    for sid in ("ipsw_main", "pixel_factory", "oss_bundle", "pixel_device_unique", "ipsw_touchid", "ssh_pubkey", "twrp_img"):
        assert slots[sid]["status"] == "ready", f"Expected {sid} ready, got {slots[sid]}"
    assert len(report["unrecognized"]) == 1
    assert report["unrecognized"][0]["kind"] == "wrong_ipsw"


def test_oss_pack_sha_verification_and_tamper_detection(tmp_path: Path):
    good = _make_fake_oss_tar(tmp_path / "good.tar.gz", tamper=False)
    stage = resolve_oss_bundle([{"kind": "oss_tar", "path": str(good)}], work_dir=tmp_path / "w1", log=lambda _: None)
    assert (stage / "kernel" / "kernel.development.nami").is_file()

    bad = _make_fake_oss_tar(tmp_path / "bad.tar.gz", tamper=True)
    with pytest.raises(InstallerError, match="SHA-256 mismatch"):
        resolve_oss_bundle([{"kind": "oss_tar", "path": str(bad)}], work_dir=tmp_path / "w2", log=lambda _: None)


# ---- 4. Real AVB boot.img build pipeline & TWRP ZIP packaging ----

def test_build_boot_image_and_twrp_zip_end_to_end(tmp_path: Path):
    kern = _make_minimal_macho_kernel(tmp_path / "kernel.development.nami")
    shim = tmp_path / "shim-Image.lz4"
    shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)
    d421_adt = _make_minimal_d421ap_adt(tmp_path / "d421ap.adt")
    gpufw = tmp_path / "gpufw"
    gpufw.mkdir()
    for fn in GPU_BOOT_FW_FILES:
        (gpufw / fn).write_bytes(b"FW" + fn.encode() + b"\x00" * 64)

    boot_out = tmp_path / "ios27-boot.img"
    cmdline = build_cmdline("userdata", enable_touchid=True)
    binfo = build_boot_image(
        kernel_path=kern,
        shim_lz4_path=shim,
        d421ap_adt_path=d421_adt,
        gpufw_dir=gpufw,
        output_boot_img=boot_out,
        cmdline=cmdline,
        enable_touchid=True,
        repo_root=REPO_ROOT,
        log=lambda _: None,
    )
    assert boot_out.is_file()
    assert boot_out.stat().st_size == BOOT_PARTITION_SIZE
    assert boot_out.read_bytes()[:8] == b"ANDROID!"

    # Verify AVB footer with avbtool info_image
    avbtool = REPO_ROOT / "tools" / "agent" / "vendor" / "avb" / "avbtool.py"
    info_r = subprocess.run([sys.executable, str(avbtool), "info_image", "--image", str(boot_out)], capture_output=True, text=True)
    assert info_r.returncode == 0, info_r.stderr
    assert "Partition Name:        boot" in info_r.stdout

    # Verify /chosen/nami-board is embedded in the boot image's ADT
    unpack_py = REPO_ROOT / "tools" / "agent" / "vendor" / "mkbootimg" / "unpack_bootimg.py"
    unpack_dir = tmp_path / "boot-unpack"
    subprocess.run([sys.executable, str(unpack_py), "--boot_img", str(boot_out), "--out", str(unpack_dir)], check=True, capture_output=True)
    pay = (unpack_dir / "ramdisk").read_bytes()
    assert pay[:8] == b"SWEETXNU"
    adt_off, adt_size = struct.unpack_from("<2Q", pay, 0x20)
    if str(REPO_ROOT / "tools") not in sys.path:
        sys.path.insert(0, str(REPO_ROOT / "tools"))
    import adt as adt_mod
    adt_root, _ = adt_mod.parse(pay[adt_off : adt_off + adt_size])
    chosen_node = next((c for c in adt_root.children if c.name == "chosen"), None)
    assert chosen_node is not None
    nb_node = next((c for c in chosen_node.children if c.name == "nami-board"), None)
    assert nb_node is not None
    assert nb_node.prop("codename") == b"redfin\0"
    assert nb_node.prop("soc") == b"sm7250\0"
    assert struct.unpack("<Q", nb_node.prop("apps_smmu"))[0] == 0x15000000

    # Build a synthetic 6 MiB rootfs with chunk_mib=2 (chunk 0 non-zero, chunk 1 all-zero, chunk 2 non-zero)
    rootfs = tmp_path / "rootfs.apfs.img"
    c0 = b"NXSB" + os.urandom(2 * 1024 * 1024 - 4)
    c1 = b"\x00" * (2 * 1024 * 1024)
    c2 = b"TAIL" + os.urandom(2 * 1024 * 1024 - 4)
    rootfs.write_bytes(c0 + c1 + c2)

    twrp_zip = tmp_path / "ios27-twrp.zip"
    tinfo = build_twrp_zip(
        boot_img=boot_out,
        rootfs_img=rootfs,
        output_zip=twrp_zip,
        partition_name="userdata",
        enable_touchid=True,
        cmdline=cmdline,
        chunk_mib=2,
        gzip_level=1,
        log=lambda _: None,
    )
    assert tinfo["total_chunks"] == 3
    assert tinfo["non_zero_chunks"] == 2  # middle zero slice skipped!

    with zipfile.ZipFile(twrp_zip, "r") as zf:
        names = set(zf.namelist())
        assert "META-INF/com/google/android/update-binary" in names
        assert "META-INF/com/google/android/updater-script" in names
        assert "boot.img" in names
        assert "manifest.json" in names
        assert "rootfs/chunks.tsv" in names
        assert "rootfs/chunk-000.gz" in names
        assert "rootfs/chunk-001.gz" not in names  # zero-only slice omitted
        assert "rootfs/chunk-002.gz" in names

        # Verify update-binary has valid POSIX sh syntax!
        ub_script = tmp_path / "update-binary"
        ub_script.write_bytes(zf.read("META-INF/com/google/android/update-binary"))
        sh_chk = subprocess.run(["sh", "-n", str(ub_script)], capture_output=True, text=True)
        assert sh_chk.returncode == 0, f"update-binary syntax error: {sh_chk.stderr}"

        # Verify boot.img & chunk reconstruction
        assert hashlib.sha256(zf.read("boot.img")).hexdigest() == binfo["sha256"]
        assert gzip.decompress(zf.read("rootfs/chunk-000.gz")) == c0
        assert gzip.decompress(zf.read("rootfs/chunk-002.gz")) == c2


# ---- 5. Device safety guardrails & mocked USB operations ----

def test_device_partition_safety_guards():
    for ok in ("boot", "boot_a", "boot_b", "userdata", "ios27"):
        validate_write_partition(ok)
    for bad in ("abl_a", "xbl_a", "tz_a", "modem_a", "vendor_a", "persist", "modemst1", "fsg", "bootloader", "super", "system_a"):
        with pytest.raises(InstallerError, match="SAFETY REFUSAL"):
            validate_write_partition(bad)


def test_probe_asks_the_windows_tools_when_the_linux_ones_see_nothing(monkeypatch):
    monkeypatch.setattr("installer.device.find_executable", lambda names: f"/mock/{names[0]}")
    asked = []

    def runner(cmd, timeout=30):
        asked.append(cmd[0])
        out = b"List of devices attached\n"
        if cmd[0] == "/mock/adb.exe":
            out = b"redfin\nredfin\n_a\n" if "shell" in cmd else out + b"X1 recovery\n"
        return subprocess.CompletedProcess(cmd, 0, stdout=out, stderr=b"")

    st = probe_device(runner=runner)
    assert (st.mode, st.adb_path, st.is_redfin) == ("twrp", "/mock/adb.exe", True)
    assert asked[:2] == ["/mock/adb", "/mock/fastboot"]


@pytest.mark.parametrize("adb,fastboot,want", [
    (b"List of devices attached\n0A1 unauthorized usb:1-1\n", b"", "allow USB debugging"),
    (b"List of devices attached\n0A1 no permissions (missing udev rules?); see [x] usb:1-1\n", b"", "Android USB rules"),
    (b"List of devices attached\n", b"0A1\tno permissions; see [x]\n", "Android USB rules"),
])
def test_probe_says_why_a_connected_phone_cannot_be_used(monkeypatch, adb, fastboot, want):
    monkeypatch.setattr("installer.device.find_executable", lambda names: names[0] if not names[0].endswith(".exe") else None)
    st = probe_device(lambda cmd, timeout=30: subprocess.CompletedProcess(cmd, 0, adb if cmd[0] == "adb" else fastboot, b""))
    assert not st.connected and want in st.to_dict()["hint"]


def test_device_probe_and_dry_run_flash_mocked(tmp_path: Path, monkeypatch):
    monkeypatch.setattr("installer.device.find_executable", lambda names: f"/mock/{names[0]}")

    def fake_twrp_runner(cmd: list[str], timeout: int = 30) -> subprocess.CompletedProcess[bytes]:
        joined = " ".join(cmd)
        if "devices -l" in joined:
            return subprocess.CompletedProcess(cmd, 0, b"List of devices attached\nFAKE123 recovery product:redfin\n", b"")
        if "getprop ro.product.device" in joined:
            return subprocess.CompletedProcess(cmd, 0, b"redfin\nredfin\n_a\n", b"")
        if "blockdev --getsize64" in joined:
            return subprocess.CompletedProcess(cmd, 0, b"userdata 68719476736\nios27 48434806784\n", b"")
        return subprocess.CompletedProcess(cmd, 0, b"", b"")

    st = probe_device(runner=fake_twrp_runner)
    assert st.connected is True
    assert st.mode == "twrp"
    assert st.is_redfin is True
    assert st.slot == "_a"
    assert st.partitions["userdata"] == 68719476736
    assert st.partitions["ios27"] == 48434806784

    # Flash-full without confirmed=True MUST fail
    boot = tmp_path / "boot.img"
    rootfs = tmp_path / "rootfs.apfs.img"
    boot.write_bytes(b"ANDROID!" + b"\x00" * 4096)
    rootfs.write_bytes(b"\x01" * 4096)
    with pytest.raises(InstallerError, match="confirmation"):
        flash_device(mode="flash-full", boot_img=boot, rootfs_img=rootfs, partition_name="userdata", confirmed=False, runner=fake_twrp_runner)

    # Dry-run modes succeed cleanly without touching hardware
    r1 = flash_device(mode="ram-boot", boot_img=boot, dry_run=True, log=lambda _: None, runner=fake_twrp_runner)
    assert r1["dry_run"] is True
    r2 = flash_device(mode="flash-full", boot_img=boot, rootfs_img=rootfs, partition_name="userdata", dry_run=True, log=lambda _: None, runner=fake_twrp_runner)
    assert r2["dry_run"] is True
    # Dry-run flash-full works from twrp_zip alone (without keeping a 36 GiB raw rootfs.apfs.img)
    twrp_zip = tmp_path / "test-twrp.zip"
    build_twrp_zip(boot, rootfs, twrp_zip, partition_name="userdata", chunk_mib=1, log=lambda _: None)
    with zipfile.ZipFile(twrp_zip, "r") as zf:
        ub = zf.read("META-INF/com/google/android/update-binary").decode("utf-8")
        assert 'bootctl set-active-boot-slot "$SLOT_NUM"' in ub
    r2b = flash_device(
        mode="flash-full",
        boot_img=boot,
        twrp_zip=twrp_zip,
        partition_name="userdata",
        dry_run=True,
        log=lambda _: None,
        runner=fake_twrp_runner,
    )
    assert r2b["dry_run"] is True and r2b["method"] == "twrp-zip-stream"

    r3 = pull_from_device(tmp_path / "pulled", dry_run=True, log=lambda _: None, runner=fake_twrp_runner)
    assert r3["dry_run"] is True

    # KRN-22: Fastboot sparse flash runs --set-active=<slot> after flashing boot_<slot> and before reboot
    sparse = tmp_path / "rootfs.simg"
    sparse.write_bytes(b"\x3a\xff\x26\xed" + b"\x00" * 64)
    fb_cmds: list[list[str]] = []

    def fake_fb_runner(cmd: list[str], timeout: int = 30):
        fb_cmds.append(cmd)
        s = " ".join(cmd)
        if "adb" in cmd[0]:
            return subprocess.CompletedProcess(cmd, 0, b"List of devices attached\n\n", b"")
        if "devices" in s:
            return subprocess.CompletedProcess(cmd, 0, b"0A061FDD4000DV\tfastboot\n", b"")
        if "getvar product" in s:
            return subprocess.CompletedProcess(cmd, 0, b"", b"product: redfin\nFinished.\n")
        if "getvar unlocked" in s:
            return subprocess.CompletedProcess(cmd, 0, b"", b"unlocked: yes\nFinished.\n")
        if "getvar current-slot" in s:
            return subprocess.CompletedProcess(cmd, 0, b"", b"current-slot: b\nFinished.\n")
        return subprocess.CompletedProcess(cmd, 0, b"OKAY\n", b"")

    r_fb = flash_device(
        mode="flash-full",
        boot_img=boot,
        sparse_img=sparse,
        partition_name="userdata",
        confirmed=True,
        dry_run=False,
        log=lambda _: None,
        runner=fake_fb_runner,
    )
    assert r_fb["method"] == "fastboot-sparse"
    assert r_fb["boot_partition"] == "boot_b"
    assert r_fb["slot_reset"] == "b"
    exec_verbs = [c[1:] for c in r_fb["commands"]]
    assert exec_verbs[0][0:2] == ["flash", "userdata"]
    assert exec_verbs[1][0:2] == ["flash", "boot_b"]
    assert exec_verbs[2] == ["--set-active=b"]
    assert exec_verbs[3] == ["reboot"]


# ---- 6. Local Web UI HTTP API, CSRF & streaming upload tests ----

def test_web_ui_server_api_security_and_upload(tmp_path: Path):
    httpd, state = create_server(
        host="127.0.0.1",
        port=0,
        inputs_dir=tmp_path / "inputs",
        output_dir=tmp_path / "out",
        work_dir=tmp_path / "work",
        repo_root=REPO_ROOT,
        pf27_dir=tmp_path / "no-pf27",
    )
    port = httpd.server_address[1]
    base = f"http://127.0.0.1:{port}"
    th = threading.Thread(target=httpd.serve_forever, daemon=True)
    th.start()
    try:
        # 1. GET / injects session token
        html = urllib.request.urlopen(f"{base}/").read().decode("utf-8")
        assert state.token in html
        assert "NamiOS Installer" in html

        # 2. Static assets serve cleanly
        js = urllib.request.urlopen(f"{base}/assets/app.js").read().decode("utf-8")
        assert "/api/upload" in js

        # 3. GET /api/status returns structured scan
        status = json.loads(urllib.request.urlopen(f"{base}/api/status").read().decode("utf-8"))
        assert "slots" in status and "tools" in status

        # 4. POST without CSRF token is rejected with 403
        req_unauth = urllib.request.Request(f"{base}/api/add-path", data=b"{}", method="POST")
        with pytest.raises(urllib.error.HTTPError) as exc:
            urllib.request.urlopen(req_unauth)
        assert exc.value.code == 403

        # 5. Path traversal upload is rejected with 400
        req_trav = urllib.request.Request(
            f"{base}/api/upload?filename=../escape.txt",
            data=b"bad",
            method="POST",
            headers={"X-Installer-Token": state.token},
        )
        with pytest.raises(urllib.error.HTTPError) as exc2:
            urllib.request.urlopen(req_trav)
        assert exc2.value.code == 400

        # 6. Streamed upload of SSH key succeeds and marks slot ready
        pub_bytes = b"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIWebUITest user@pixel5\n"
        req_up = urllib.request.Request(
            f"{base}/api/upload?filename=mykey.pub",
            data=pub_bytes,
            method="POST",
            headers={"X-Installer-Token": state.token, "Content-Type": "application/octet-stream"},
        )
        res = json.loads(urllib.request.urlopen(req_up).read().decode("utf-8"))
        assert res["ok"] is True
        assert res["bytes"] == len(pub_bytes)
        ssh_slot = next(s for s in res["scan"]["slots"] if s["id"] == "ssh_pubkey")
        assert ssh_slot["status"] == "ready"

        # 7. POST /api/clean-work frees temporary files in work_dir
        junk = tmp_path / "work" / "junk.bin"
        junk.write_bytes(b"X" * (2 * 1024 * 1024))
        req_clean = urllib.request.Request(
            f"{base}/api/clean-work",
            data=b"{}",
            method="POST",
            headers={"X-Installer-Token": state.token, "Content-Type": "application/json"},
        )
        cres = json.loads(urllib.request.urlopen(req_clean).read().decode("utf-8"))
        assert cres["ok"] is True
        assert cres["freed_bytes"] >= 2 * 1024 * 1024
        assert not junk.exists()
    finally:
        httpd.shutdown()
        httpd.server_close()


# ---- 7. CLI smoke tests ----

def test_cli_guide_and_check_json(tmp_path: Path, capsys):
    assert cli_main(["guide"]) == 0
    out = capsys.readouterr().out
    assert "iPhone12,3" in out
    assert "redfin" in out

    rc = cli_main(["check", "--inputs", str(tmp_path / "empty"), "--pf27", str(tmp_path / "none"), "--json"])
    assert rc == 1  # required inputs missing
    data = json.loads(capsys.readouterr().out)
    assert data["can_build"] is False
    assert "ipsw_main" in data["required_missing"]


# ---- 8. INS-02 regression tests (fresh-install prefs, hmetal cache mode, chunk integrity, port) ----

def test_ins02_seed_prefs_and_hmetal_cache_sticky_mode():
    tree = Rootfs(mkapfs.Node("", 0o40755))
    _seed_ios27_var_and_prefs(tree, REPO_ROOT, None, log=lambda _: None)

    va = tree.read("private/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist")
    assert plistlib.loads(va)["BuiltInMicSelection"] == 1
    cc = tree.read("private/var/wireless/Library/Preferences/com.apple.commcenter.device_specific_nobackup.plist")
    assert plistlib.loads(cc)["kPostponementTicket"] == {}

    # The shader cache is written by every app's user: it must stay sticky and writable for all
    cache = tree.get("private/var/local/hmetal/cache")
    assert cache is not None and cache.mode == 0o41777


def test_ins02_chunk_sha_verification_and_posix_pipe_error_detection(tmp_path: Path):
    raw = b"APFS_CHUNK_PAYLOAD" * 4096
    gz = gzip.compress(raw)
    gz_sha = hashlib.sha256(gz).hexdigest()
    raw_sha = hashlib.sha256(raw).hexdigest()

    # Valid chunk passes
    _verify_twrp_chunk(gz, idx_str="000", expected_raw_bytes=len(raw), expected_gz_sha=gz_sha, expected_raw_sha=raw_sha)

    # Bad gz_sha fails
    with pytest.raises(InstallerError, match="compressed SHA-256 mismatch"):
        _verify_twrp_chunk(gz, idx_str="000", expected_raw_bytes=len(raw), expected_gz_sha="0" * 64, expected_raw_sha=raw_sha)

    # Bad raw_sha fails
    with pytest.raises(InstallerError, match="raw SHA-256 mismatch"):
        _verify_twrp_chunk(gz, idx_str="000", expected_raw_bytes=len(raw), expected_gz_sha=gz_sha, expected_raw_sha="f" * 64)

    # Corrupt gzip fails
    bad_gz = gz[: len(gz) // 2]
    with pytest.raises(InstallerError, match="gzip integrity"):
        _verify_twrp_chunk(bad_gz, idx_str="000", expected_raw_bytes=len(raw), expected_gz_sha="", expected_raw_sha=raw_sha)

    # POSIX /bin/sh pipeline catches gzip -dc failure without pipefail!
    out_file = tmp_path / "target.img"
    out_file.write_bytes(b"\x00" * (2 * 1024 * 1024))
    cmd = _twrp_gzip_dd_cmd(str(out_file), "0")

    ok_res = subprocess.run(["sh", "-c", cmd], input=gz, capture_output=True)
    assert ok_res.returncode == 0, ok_res.stderr
    assert out_file.read_bytes()[: len(raw)] == raw

    bad_res = subprocess.run(["sh", "-c", cmd], input=bad_gz, capture_output=True)
    assert bad_res.returncode != 0, "POSIX sh pipeline must fail when gzip -dc fails on truncated/corrupt input"


def test_ins02_twrp_update_binary_verifies_chunk_shas(tmp_path: Path):
    boot = tmp_path / "boot.img"
    rootfs = tmp_path / "rootfs.apfs.img"
    boot.write_bytes(b"ANDROID!" + b"\x00" * 4096)
    rootfs.write_bytes(b"NXSB" + b"\x11" * (1024 * 1024 - 4))
    zpath = tmp_path / "out.zip"
    build_twrp_zip(boot, rootfs, zpath, partition_name="userdata", chunk_mib=1, log=lambda _: None)

    with zipfile.ZipFile(zpath, "r") as zf:
        ub = zf.read("META-INF/com/google/android/update-binary").decode("utf-8")
    assert "GOT_GZ_SHA" in ub and "GOT_RAW_SHA" in ub and "GZ_RC" in ub
    ub_path = tmp_path / "update-binary"
    ub_path.write_text(ub, encoding="utf-8")
    assert subprocess.run(["sh", "-n", str(ub_path)], capture_output=True).returncode == 0


def test_ins02_default_port_avoids_sweetmon_8765():
    assert DEFAULT_PORT == 8766
    assert DEFAULT_PORT != 8765
    args = build_parser().parse_args(["ui"])
    assert args.port == 8766


# ---- 9. SYS-10 Phase 2 tests (declarative device.toml packs, minimal cmdline, gen-board sync) ----


def test_sys10_device_pack_and_minimal_cmdline(tmp_path: Path):
    from installer.catalog import ACTIVE_DEVICE, list_device_profiles, load_device_profile

    assert "redfin" in list_device_profiles()
    assert ACTIVE_DEVICE.codename == "redfin"
    assert ACTIVE_DEVICE.soc == "sm7250"
    assert ACTIVE_DEVICE.gpu_chip_id == 0x06020000
    assert len(ACTIVE_DEVICE.soc_addrs) >= 26

    # Minimal cmdline shrinks 42+ flags down to 6 flags (8 with Touch ID), relying on nami_board_gen.h defaults
    cl_min = build_cmdline(partition_name="ios27", enable_touchid=False, minimal=True)
    assert cl_min == "debug=12 serial=1 cpus=8 keepsyms=1 rd=ufsroot0 ufsroot=ios27"
    cl_min_tid = build_cmdline(partition_name="ios27", enable_touchid=True, minimal=True, extra_args=["sweetgpu=0"])
    assert cl_min_tid.split() == [
        "debug=12", "serial=1", "cpus=8", "keepsyms=1", "rd=ufsroot0", "ufsroot=ios27",
        "sweettouchid=1", "sweetdsc=6", "sweetgpu=0",
    ]

    # Synthetic second device pack proves installer is device-agnostic
    bramble_dir = tmp_path / "bramble"
    bramble_dir.mkdir()
    redfin_toml = (REPO_ROOT / "devices" / "redfin" / "device.toml").read_text(encoding="utf-8")
    bramble_toml = redfin_toml.replace('codename = "redfin"', 'codename = "bramble"').replace(
        'model = "Google Pixel 5"', 'model = "Google Pixel 4a (5G)"'
    )
    (bramble_dir / "device.toml").write_text(bramble_toml, encoding="utf-8")
    assert list_device_profiles(tmp_path) == ["bramble"]
    prof = load_device_profile("bramble", devices_dir=tmp_path)
    assert prof.codename == "bramble"
    assert prof.model == "Google Pixel 4a (5G)"
    assert "ufsroot=userdata" in build_cmdline(device=prof, minimal=True)


def test_sys10_gen_board_header_in_sync():
    res = subprocess.run(
        [sys.executable, str(REPO_ROOT / "tools" / "gen-board.py"), "redfin", "--check"],
        capture_output=True,
        text=True,
    )
    assert res.returncode == 0, res.stderr + res.stdout
    assert "gen-board: ok" in res.stdout


def test_multi_device_starter_packs_and_twrp_guard(tmp_path: Path):
    import json
    import zipfile
    from installer.catalog import list_device_profiles, load_device_profile
    from installer.twrp import build_twrp_zip

    profs = list_device_profiles()
    for name in ("redfin", "bramble", "barbet", "sunfish", "flame", "munch"):
        assert name in profs
        p = load_device_profile(name)
        assert p.codename == name
        assert (p.status == "reference") if name == "redfin" else (p.status == "experimental" and p.fdt_first)

    boot = tmp_path / "boot.img"
    boot.write_bytes(b"ANDROID!" + b"\x00" * 4096)
    rootfs = tmp_path / "root.apfs"
    rootfs.write_bytes(b"\x00" * (1024 * 1024))
    out_zip = tmp_path / "sunfish-twrp.zip"
    build_twrp_zip(boot, rootfs, out_zip, device=load_device_profile("sunfish"), log=lambda _: None)
    with zipfile.ZipFile(out_zip) as zf:
        man = json.loads(zf.read("manifest.json"))
        ub = zf.read("META-INF/com/google/android/update-binary").decode("utf-8")
        assert man["device"] == "sunfish"
        assert man["model"] == "Google Pixel 4a"
        assert "Google Pixel 4a (sunfish)" in ub
        assert '"$DEV_PROP" != "sunfish"' in ub
        assert "redfin" not in ub


def test_munch_pack_fields_and_kext_selection(tmp_path: Path):
    import subprocess
    import sys
    import tomllib
    from installer.catalog import load_device_profile

    p = load_device_profile("munch")
    assert (p.codename, p.vendor, p.soc, p.soc_codename) == ("munch", "Xiaomi", "sm8250", "kona")
    assert (p.gpu, p.gpu_chip_id) == ("Adreno 650", 0x06050002)
    assert (p.status, p.fdt_first) == ("experimental", True)
    raw = tomllib.loads((REPO_ROOT / "devices/munch/device.toml").read_text(encoding="utf-8"))
    assert raw["memory"]["high_phys_base"] == 0x100000000
    assert raw["memory"]["high_mem_size"] == 0x17ec00000
    assert raw["memory"]["panic_log_pa"] == 0x27f000000
    assert raw["memory"]["splash_fb_size"] == 0x2300000
    assert raw["boot"]["partition_size"] == 201326592
    assert raw["boot"]["header_version"] == "1"
    assert raw["boot"]["avb_footer"] is False
    assert raw["boot"]["base"] == "0x10000000"
    assert raw["boot"]["pagesize"] == "2048"
    assert raw["boot"]["kernel_offset"] == "0x00008000"
    assert raw["boot"]["ramdisk_offset"] == "0x01000000"
    assert raw["boot"]["tags_offset"] == "0x00000100"
    assert raw["display"]["early_fb_pa"] == 0x9c000000
    assert (raw["display"]["width"], raw["display"]["height"], raw["display"]["stride"]) == (1080, 2400, 4320)

    ks = tomllib.loads((REPO_ROOT / "devices/munch/kexts.toml").read_text(encoding="utf-8"))
    names = set(ks["pack"]["kexts"])
    assert names == {"NamiCoreCrypto", "NamiAMFI", "QcomSoC", "QcomAdrenoA6xx", "QcomDisplayMDSS",
                     "QcomAudioADSP", "QcomModemIPA", "QcomCameraVenus", "NamiPMICQcom"}
    forbidden = {"QcomWCN399x", "NamiPanelS6E3HC2", "NamiTouchSecTS", "NamiAmpCS35L41",
                 "NamiRT5514", "NamiHapticDRV2624", "NamiNFCST54J", "NamiFPC"}
    assert not (names & forbidden)

    adt = tmp_path / "munch.adt"
    res = subprocess.run([sys.executable, "tools/mkadt.py", str(adt), "--device", "munch",
                          "--highmem", "--dump"], cwd=REPO_ROOT, capture_output=True, text=True)
    assert res.returncode == 0, res.stderr + res.stdout
    # mkadt's CLI emits the base ADT (apply_nami_board runs separately in mkimage/installer),
    # so verify the munch-specific framebuffer geometry from devices/munch/device.toml.
    assert "reg = <0x9c000000 0x2300000>" in res.stdout
    assert "height = 0x960" in res.stdout
    sync = subprocess.run([sys.executable, "tools/build-device-kexts.py", "--all-devices",
                           "--check-sync"], cwd=REPO_ROOT, capture_output=True, text=True)
    assert sync.returncode == 0, sync.stderr + sync.stdout


# ---- 10. SYS-29 drop-in kext pipeline tests ----


def _make_synthetic_kext(
    path: Path,
    *,
    name: str = "mock_drv",
    version: str = "1.2.3",
    kpi_abi: int = 1,
    undef_symbol: str | None = None,
) -> Path:
    """Create a minimal valid ARM64 Mach-O relocatable .kext with NAMI_KEXT_META."""
    import importlib.util

    link_py = REPO_ROOT / "tools" / "nami-kext-link.py"
    spec = importlib.util.spec_from_file_location("nami_kext_link", link_py)
    assert spec and spec.loader
    nkl = sys.modules.get("nami_kext_link") or importlib.util.module_from_spec(spec)
    if "nami_kext_link" not in sys.modules:
        sys.modules["nami_kext_link"] = nkl
        spec.loader.exec_module(nkl)

    text_bytes = struct.pack("<2I", 0x94000000 if undef_symbol else 0xD503201F, 0xD65F03C0)
    meta_blob = struct.pack(
        nkl.META_FMT,
        nkl.NAMI_KEXT_MAGIC,
        nkl.NAMI_KEXT_META_VERSION,
        kpi_abi,
        0,
        0,
        nkl._encode_fixed_cstr(name, nkl.NAMI_KEXT_NAME_MAX),
        nkl._encode_fixed_cstr(version, nkl.NAMI_KEXT_VERSION_MAX),
    )

    nsects = 2
    seg_cmd_size = 72 + 80 * nsects
    symtab_cmd_size = 24
    sizeofcmds = seg_cmd_size + symtab_cmd_size
    data_start = 32 + sizeofcmds

    text_off = data_start
    meta_off = text_off + len(text_bytes)
    reloc_off = meta_off + len(meta_blob)

    relocs = bytearray()
    nreloc = 0
    syms = []
    if undef_symbol:
        word = (0 & 0xFFFFFF) | (1 << 24) | (2 << 25) | (1 << 27) | (nkl.ARM64_RELOC_BRANCH26 << 28)
        relocs += struct.pack("<II", 0, word)
        nreloc = 1
        syms.append((undef_symbol, nkl.N_EXT | nkl.N_UNDF, 0, 0, 0))

    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for sname, n_type, n_sect, n_desc, n_value in syms:
        strx = len(strtab)
        strtab += sname.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQ", strx, n_type, n_sect, n_desc, n_value)

    symoff = reloc_off + len(relocs)
    stroff = symoff + len(symtab)

    hdr = struct.pack("<8I", nkl.MH_MAGIC_64, nkl.CPU_TYPE_ARM64, 0, 1, 2, sizeofcmds, 0, 0)
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        nkl.LC_SEGMENT_64,
        seg_cmd_size,
        b"",
        0,
        len(text_bytes) + len(meta_blob),
        data_start,
        len(text_bytes) + len(meta_blob),
        7,
        7,
        nsects,
        0,
    )
    sect1 = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text".ljust(16, b"\x00"),
        b"__TEXT".ljust(16, b"\x00"),
        0,
        len(text_bytes),
        text_off,
        2,
        reloc_off if nreloc else 0,
        nreloc,
        0x80000400,
        0,
        0,
        0,
    )
    sect2 = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__nami_kext_meta".ljust(16, b"\x00"),
        b"__DATA_CONST".ljust(16, b"\x00"),
        len(text_bytes),
        len(meta_blob),
        meta_off,
        3,
        0,
        0,
        0,
        0,
        0,
        0,
    )
    symtab_cmd = struct.pack("<IIIIII", nkl.LC_SYMTAB, symtab_cmd_size, symoff, len(syms), stroff, len(strtab))
    path.write_bytes(hdr + seg_cmd + sect1 + sect2 + symtab_cmd + text_bytes + meta_blob + relocs + symtab + strtab)
    return path


def _make_minimal_macho_kernel_with_symtab(path: Path, kpi_abi: int = 1, more: tuple[str, ...] = ()) -> Path:
    """Minimal ARM64 Mach-O kernel with __TEXT, LC_UNIXTHREAD, and LC_SYMTAB + ABI symbol."""
    page = 0x4000
    vmaddr = 0xFFFFFE0008000000
    entry_pc = vmaddr + 0x1000
    abi_va = vmaddr + 0x2000

    syms = [
        ("_nami_kext_kernel_kpi_abi_version", 0x0F, 1, 0, abi_va),
        ("_printf", 0x0F, 1, 0, vmaddr + 0x1100),
        ("_ml_io_map_unmappable", 0x0F, 1, 0, vmaddr + 0x1200),
        *((name, 0x0F, 1, 0, vmaddr + 0x1300) for name in more),
    ]
    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for name, n_type, n_sect, n_desc, n_value in syms:
        strx = len(strtab)
        strtab += name.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQ", strx, n_type, n_sect, n_desc, n_value)

    symoff = page
    stroff = symoff + len(symtab)

    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19,
        72,
        b"__TEXT".ljust(16, b"\x00"),
        vmaddr,
        2 * page,       # the symbols too, as a real kernel's __LINKEDIT has them
        0,
        2 * page,
        5,
        5,
        0,
        0,
    )
    regs = [0] * 34
    regs[32] = entry_pc
    thread_cmd = struct.pack("<IIII", 0x5, 16 + 34 * 8, 6, 68) + struct.pack("<34Q", *regs)
    symtab_cmd = struct.pack("<IIIIII", 0x02, 24, symoff, len(syms), stroff, len(strtab))
    cmds = seg_cmd + thread_cmd + symtab_cmd
    mach_hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 3, len(cmds), 0, 0)

    blob = bytearray(page)
    blob[: len(mach_hdr)] = mach_hdr
    blob[len(mach_hdr) : len(mach_hdr) + len(cmds)] = cmds
    struct.pack_into("<I", blob, abi_va - vmaddr, kpi_abi)
    path.write_bytes((bytes(blob) + bytes(symtab) + bytes(strtab)).ljust(2 * page, b"\0"))
    return path


def test_sys29_scanner_classifies_dropin_kexts(tmp_path: Path):
    inp = tmp_path / "inputs"
    inp.mkdir()
    _make_synthetic_kext(inp / "mock_panel.kext", name="mock_panel", version="1.0.0", kpi_abi=1)
    (inp / "corrupt.kext").write_bytes(b"NOT_A_MACHO")

    report = scan_inputs(input_dir=inp, pf27_dir=tmp_path / "no-pf27", work_dir=tmp_path)
    slots = {s["id"]: s for s in report["slots"]}
    assert slots["kexts"]["status"] == "ready"
    assert len(slots["kexts"]["artifacts"]) == 1
    art = slots["kexts"]["artifacts"][0]
    assert art["details"]["name"] == "mock_panel"
    assert art["details"]["kpi_abi_version"] == 1
    assert any(u["kind"] == "invalid_kext" for u in report["unrecognized"])


def test_sys29_build_boot_image_with_kext_and_abi_rejection(tmp_path: Path):
    kern = _make_minimal_macho_kernel_with_symtab(tmp_path / "kernel.development.nami", kpi_abi=1)
    shim = tmp_path / "shim-Image.lz4"
    shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)
    d421_adt = _make_minimal_d421ap_adt(tmp_path / "d421ap.adt")
    gpufw = tmp_path / "gpufw"
    gpufw.mkdir()
    for fn in GPU_BOOT_FW_FILES:
        (gpufw / fn).write_bytes(b"FW" + fn.encode() + b"\x00" * 64)

    good_kext = _make_synthetic_kext(tmp_path / "good.kext", name="good_drv", version="1.0.0", kpi_abi=1, undef_symbol="_printf")
    bad_abi_kext = _make_synthetic_kext(tmp_path / "bad_abi.kext", name="bad_abi", version="2.0.0", kpi_abi=99)
    priv_kext = _make_synthetic_kext(tmp_path / "priv.kext", name="priv_drv", version="1.0.0", kpi_abi=1, undef_symbol="_ml_io_map_unmappable")

    cmdline = build_cmdline("userdata", enable_touchid=False)

    # 1. Valid drop-in kext bundles cleanly into boot.img with /chosen/memory-map/NamiKexts
    boot_out = tmp_path / "boot-with-kext.img"
    binfo = build_boot_image(
        kernel_path=kern,
        shim_lz4_path=shim,
        d421ap_adt_path=d421_adt,
        gpufw_dir=gpufw,
        output_boot_img=boot_out,
        cmdline=cmdline,
        enable_touchid=False,
        kext_paths=[good_kext],
        repo_root=REPO_ROOT,
        log=lambda _: None,
    )
    assert boot_out.is_file()
    assert len(binfo["kexts"]) == 1
    assert binfo["kexts"][0]["name"] == "good_drv"

    # Unpack boot.img ramdisk payload and confirm NAMIKEXT manifest + ADT NamiKexts entry exist
    mkb_unpack = REPO_ROOT / "tools" / "agent" / "vendor" / "mkbootimg" / "unpack_bootimg.py"
    unpacked = tmp_path / "unpacked"
    subprocess.run(
        [sys.executable, str(mkb_unpack), "--boot_img", str(boot_out), "--out", str(unpacked)],
        check=True,
        capture_output=True,
    )
    pay = (unpacked / "ramdisk").read_bytes()
    assert pay[:8] == b"SWEETXNU"
    adt_off, adt_sz = struct.unpack_from("<2Q", pay, 0x20)
    assert b"NamiKexts" in pay[adt_off : adt_off + adt_sz]
    assert b"NAMIKEXT" in pay

    # 2. ABI-mismatched kext is rejected before mkpayload runs
    with pytest.raises(InstallerError, match="KPI ABI mismatch"):
        build_boot_image(
            kernel_path=kern,
            shim_lz4_path=shim,
            d421ap_adt_path=d421_adt,
            gpufw_dir=gpufw,
            output_boot_img=tmp_path / "boot-bad-abi.img",
            cmdline=cmdline,
            enable_touchid=False,
            kext_paths=[bad_abi_kext],
            repo_root=REPO_ROOT,
            log=lambda _: None,
        )

    # 3. Private XNU symbol kext is rejected before mkpayload runs
    with pytest.raises(InstallerError, match="disallowed private kernel symbol"):
        build_boot_image(
            kernel_path=kern,
            shim_lz4_path=shim,
            d421ap_adt_path=d421_adt,
            gpufw_dir=gpufw,
            output_boot_img=tmp_path / "boot-priv.img",
            cmdline=cmdline,
            enable_touchid=False,
            kext_paths=[priv_kext],
            repo_root=REPO_ROOT,
            log=lambda _: None,
        )


def _make_xnu_sdk(root: Path) -> Path:
    """The kernel headers a kernel build installs, as far as export_nami_kext_sdk() looks at them."""
    kfw = root / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A"
    for sub in ("PrivateHeaders", "Headers"):
        (kfw / sub / "sys").mkdir(parents=True)
        (kfw / sub / "sys" / "systm.h").write_text("/* asked for by someone@%s.com */\n" % "gmail")  # the audit refuses both of these
        (kfw / sub / "sys" / "fairplayd_notification_server.h").write_text("/* generated */\n")
    return root


def test_sys29_oss_pack_with_kexts_and_sdk_and_cli(tmp_path: Path, monkeypatch):
    monkeypatch.setenv("XNU_SDK_DIR", str(_make_xnu_sdk(tmp_path / "xnu-sdk")))
    from installer.oss_pack import find_staged_kext_sdk, find_staged_kexts, pack_oss_bundle

    # Synthetic local PF27 tree with minimal OSS builds
    pf = tmp_path / "pf27"
    (pf / "builds" / "xnu" / "generic").mkdir(parents=True)
    kern = _make_minimal_macho_kernel_with_symtab(pf / "builds" / "xnu" / "generic" / "kernel.development.nami")
    (pf / "builds" / "shim" / "s1").mkdir(parents=True)
    (pf / "builds" / "shim" / "s1" / "shim-Image.lz4").write_bytes(b"\x04\x22\x4d\x18" + b"\x00" * 64)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle").mkdir(parents=True)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle" / "NamiMetal").write_bytes(b"HM")
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver").mkdir(parents=True)
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver" / "RedwoodAudio").write_bytes(b"RA")

    kdir = tmp_path / "my-kexts"
    kdir.mkdir()
    _make_synthetic_kext(kdir / "sample_drv.kext", name="sample_drv", version="1.0.0", kpi_abi=1)

    out_tar = tmp_path / "namios-oss-kexts.tar.gz"
    res = pack_oss_bundle(
        output_path=out_tar,
        repo_root=REPO_ROOT,
        pf27_dir=pf,
        include_host_pacstrip=False,
        kernel_override=kern,
        kexts_dir=kdir,
        include_kext_sdk=True,
        log=lambda _: None,
    )
    assert out_tar.is_file()
    assert res["file_count"] > 5

    stage = resolve_oss_bundle(
        [{"kind": "oss_tar", "path": str(out_tar)}],
        work_dir=tmp_path / "stage",
        repo_root=REPO_ROOT,
        log=lambda _: None,
    )
    staged_kexts = find_staged_kexts(stage)
    assert [p.name for p in staged_kexts] == ["sample_drv.kext"]
    sdk = find_staged_kext_sdk(stage)
    assert sdk is not None
    assert (sdk / "kpi-exports.txt").is_file()
    assert (sdk / "include" / "nami" / "core" / "nami_kext.h").is_file()
    assert (sdk / "include" / "Kernel.framework" / "PrivateHeaders" / "sys" / "systm.h").is_file()

    # Verify CLI flags parse cleanly
    args = build_parser().parse_args(["build", "--kexts", str(kdir), "--kext", str(kdir / "sample_drv.kext")])
    assert args.kexts == str(kdir)
    assert args.kext == [str(kdir / "sample_drv.kext")]
    pargs = build_parser().parse_args(["pack-oss", "--generic-kernel", str(kern), "--kexts-dir", str(kdir), "--include-kext-sdk"])
    assert pargs.include_kext_sdk is True
    assert pargs.kexts_dir == str(kdir)


def test_release_licenses_missing_file_is_refused(tmp_path: Path):
    from installer.oss_pack import LICENSE_FILES, stage_licenses

    repo = tmp_path / "repo"
    for rel in LICENSE_FILES:
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        (repo / rel).write_text("text\n")
    stage_licenses(tmp_path / "ok", repo, "abc")
    for i, rel in enumerate(LICENSE_FILES):
        (repo / rel).unlink()
        with pytest.raises(InstallerError, match="licence file"):
            stage_licenses(tmp_path / f"bad{i}", repo, "abc")
        (repo / rel).write_text("text\n")


def test_sys31_release_pack_and_installer_end_to_end(tmp_path: Path, monkeypatch):
    """SYS-31: reproducible OSS release pack -> SHA256SUMS + manifest -> installer --kexts consumption."""
    monkeypatch.setenv("XNU_SDK_DIR", str(_make_xnu_sdk(tmp_path / "xnu-sdk")))
    import tarfile
    from installer.oss_pack import (
        find_staged_kernel,
        find_staged_kexts,
        pack_oss_release,
        sha256_file,
    )

    pf = tmp_path / "pf27"
    (pf / "builds" / "xnu" / "generic").mkdir(parents=True)
    kern = _make_minimal_macho_kernel_with_symtab(pf / "builds" / "xnu" / "generic" / "kernel.development.nami", kpi_abi=1)
    (pf / "builds" / "shim" / "s1").mkdir(parents=True)
    (pf / "builds" / "shim" / "s1" / "shim-Image.lz4").write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 512)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle").mkdir(parents=True)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle" / "NamiMetal").write_bytes(b"HM")
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver").mkdir(parents=True)
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver" / "RedwoodAudio").write_bytes(b"RA")

    kdir = tmp_path / "redfin-kexts"
    kdir.mkdir()
    _make_synthetic_kext(kdir / "qcom-sm7250.kext", name="qcom-sm7250", version="1.0.0", kpi_abi=1, undef_symbol="_printf")
    _make_synthetic_kext(kdir / "periph-redfin.kext", name="periph-redfin", version="1.0.0", kpi_abi=1)

    rel_dir = tmp_path / "release-v27.3"
    manifest = pack_oss_release(
        release_dir=rel_dir,
        tag="v27.3-test",
        device="redfin",
        repo_root=REPO_ROOT,
        pf27_dir=pf,
        generic_kernel=kern,
        kexts_dir=kdir,
        include_host_pacstrip=False,
        verify_driverless=True,
        log=lambda _: None,
    )
    assert manifest["proprietary_files_included"] is False
    assert manifest["secret_scan_clean"] is True
    assert manifest["generic_kernel_driverless"] is True
    assert [k["name"] for k in manifest["kexts"]] == ["periph-redfin", "qcom-sm7250"]

    expected_artifacts = {
        "namios-oss-v27.3-test.tar.gz",
        "nami-kext-sdk-v27.3-test.tar.gz",
        "namios-kexts-redfin-v27.3-test.tar.gz",
        "shim-Image.lz4",
        "kernel.development.nami.gz",
        "namios-licenses-v27.3-test.tar.gz",
    }
    assert set(manifest["artifacts"].keys()) == expected_artifacts
    assert (rel_dir / "release-manifest.json").is_file()
    assert (rel_dir / "SHA256SUMS").is_file()

    # Verify every line in SHA256SUMS matches actual file digest
    for line in (rel_dir / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        digest, fname = line.split("  ", 1)
        assert sha256_file(rel_dir / fname) == digest

    # Every archive carries all licence texts and credits, byte for byte
    from installer.oss_pack import LICENSE_FILES

    for name in expected_artifacts:
        if not name.endswith(".tar.gz"):
            continue
        root = name[: -len(".tar.gz")]
        prefix = {"namios-oss-v27.3-test": "namios-oss/licenses", "namios-licenses-v27.3-test": root}.get(root, f"{root}/licenses")
        with tarfile.open(rel_dir / name, "r:gz") as tf:
            for rel in LICENSE_FILES:
                assert tf.extractfile(f"{prefix}/{rel}").read() == (REPO_ROOT / rel).read_bytes(), (name, rel)
            assert b"NamiOS (packed from commit" in tf.extractfile(f"{prefix}/README.md").read()

    # Verify installer consumes the generated release pack + extracted kexts end-to-end
    oss_tar = rel_dir / "namios-oss-v27.3-test.tar.gz"
    stage = resolve_oss_bundle(
        [{"kind": "oss_tar", "path": str(oss_tar)}],
        work_dir=tmp_path / "inst-work",
        repo_root=REPO_ROOT,
        log=lambda _: None,
    )
    staged_kern = find_staged_kernel(stage)
    assert staged_kern is not None
    staged_kexts = find_staged_kexts(stage)
    assert len(staged_kexts) == 2

    # Unpack standalone kexts tarball and build boot.img with it
    kexts_unpacked = tmp_path / "kexts-unpacked"
    with tarfile.open(rel_dir / "namios-kexts-redfin-v27.3-test.tar.gz", "r:gz") as tf:
        tf.extractall(kexts_unpacked)
    ext_kexts = sorted((kexts_unpacked / "namios-kexts-redfin-v27.3-test" / "kexts").glob("*.kext"))
    assert len(ext_kexts) == 2

    d421_adt = _make_minimal_d421ap_adt(tmp_path / "d421ap.adt")
    gpufw = tmp_path / "gpufw"
    gpufw.mkdir()
    for fn in GPU_BOOT_FW_FILES:
        (gpufw / fn).write_bytes(b"FW" + fn.encode() + b"\x00" * 64)

    boot_img = tmp_path / "redfin-boot.img"
    binfo = build_boot_image(
        kernel_path=staged_kern,
        shim_lz4_path=stage / "shim" / "shim-Image.lz4",
        d421ap_adt_path=d421_adt,
        gpufw_dir=gpufw,
        output_boot_img=boot_img,
        cmdline=build_cmdline("userdata", enable_touchid=False),
        enable_touchid=False,
        kext_paths=ext_kexts,
        repo_root=REPO_ROOT,
        log=lambda _: None,
    )
    assert boot_img.is_file()
    assert len(binfo["kexts"]) == 2

    # ABI mismatch against staged generic kernel must still be rejected
    bad_abi = _make_synthetic_kext(tmp_path / "bad_abi.kext", name="bad_abi", version="9.0.0", kpi_abi=42)
    with pytest.raises(InstallerError, match="KPI ABI mismatch"):
        build_boot_image(
            kernel_path=staged_kern,
            shim_lz4_path=stage / "shim" / "shim-Image.lz4",
            d421ap_adt_path=d421_adt,
            gpufw_dir=gpufw,
            output_boot_img=tmp_path / "redfin-boot-bad.img",
            cmdline=build_cmdline("userdata", enable_touchid=False),
            enable_touchid=False,
            kext_paths=[bad_abi],
            repo_root=REPO_ROOT,
            log=lambda _: None,
        )

    # Verify CLI --release-pack flags parse cleanly
    rargs = build_parser().parse_args([
        "pack-oss", "--release-pack", "--tag", "v27.3-test", "--device", "redfin",
        "--generic-kernel", str(kern), "--kexts-dir", str(kdir), "--output", str(rel_dir),
    ])
    assert rargs.release_pack is True
    assert rargs.tag == "v27.3-test"
    assert rargs.device == "redfin"


def test_kext_pack_archive_drag_and_drop_and_tamper_rejection(tmp_path: Path, monkeypatch):
    """installer accepts namios-kexts-*.tar.gz directly via dropzone/inputs and --kexts, verifies SHA-256, and deduplicates overrides."""
    monkeypatch.setenv("XNU_SDK_DIR", str(_make_xnu_sdk(tmp_path / "xnu-sdk")))
    import shutil
    import tarfile
    from installer.builder import collect_dropin_kexts
    from installer.oss_pack import pack_oss_release

    pf = tmp_path / "pf27"
    (pf / "builds" / "xnu" / "generic").mkdir(parents=True)
    kern = _make_minimal_macho_kernel_with_symtab(pf / "builds" / "xnu" / "generic" / "kernel.development.nami", kpi_abi=1)
    (pf / "builds" / "shim" / "s1").mkdir(parents=True)
    (pf / "builds" / "shim" / "s1" / "shim-Image.lz4").write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 512)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle").mkdir(parents=True)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle" / "NamiMetal").write_bytes(b"HM")
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver").mkdir(parents=True)
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver" / "RedwoodAudio").write_bytes(b"RA")

    kdir = tmp_path / "redfin-kexts"
    kdir.mkdir()
    _make_synthetic_kext(kdir / "qcom-sm7250.kext", name="qcom-sm7250", version="1.0.0", kpi_abi=1, undef_symbol="_printf")
    _make_synthetic_kext(kdir / "periph-redfin.kext", name="periph-redfin", version="1.0.0", kpi_abi=1)

    rel_dir = tmp_path / "rel"
    pack_oss_release(
        release_dir=rel_dir,
        tag="v27.3-drop",
        device="redfin",
        repo_root=REPO_ROOT,
        pf27_dir=pf,
        generic_kernel=kern,
        kexts_dir=kdir,
        include_host_pacstrip=False,
        verify_driverless=True,
        log=lambda _: None,
    )
    kexts_tar = rel_dir / "namios-kexts-redfin-v27.3-drop.tar.gz"
    oss_tar = rel_dir / "namios-oss-v27.3-drop.tar.gz"

    # 1. Scanner classifies dropped namios-kexts-*.tar.gz into the kexts slot
    inputs = tmp_path / "inputs"
    inputs.mkdir()
    shutil.copy2(kexts_tar, inputs / kexts_tar.name)
    report = scan_inputs(input_dir=inputs, repo_root=REPO_ROOT, pf27_dir=pf, work_dir=tmp_path / "work")
    kexts_slot = next(s for s in report["slots"] if s["id"] == "kexts")
    assert kexts_slot["status"] == "ready"
    assert len(kexts_slot["artifacts"]) == 1
    assert kexts_slot["artifacts"][0]["kind"] == "kext_pack_tar"
    assert kexts_slot["artifacts"][0]["details"]["device"] == "redfin"
    assert set(kexts_slot["artifacts"][0]["details"]["kext_files"]) == {"periph-redfin.kext", "qcom-sm7250.kext"}

    # 2. collect_dropin_kexts unpacks tarball from both --kexts and slot_artifacts and deduplicates against oss_root
    oss_stage = resolve_oss_bundle(
        [{"kind": "oss_tar", "path": str(oss_tar)}],
        work_dir=tmp_path / "stage",
        repo_root=REPO_ROOT,
        log=lambda _: None,
    )
    collected_cli = collect_dropin_kexts(oss_root=oss_stage, kexts_dir=kexts_tar, work_dir=tmp_path / "work-cli")
    assert [p.name for p in collected_cli] == ["periph-redfin.kext", "qcom-sm7250.kext"]
    assert all("kexts-unpack" in str(p) for p in collected_cli)  # explicit archive overrides staged OSS copies

    collected_slot = collect_dropin_kexts(
        oss_root=oss_stage,
        slot_artifacts=kexts_slot["artifacts"],
        work_dir=tmp_path / "work-slot",
    )
    assert [p.name for p in collected_slot] == ["periph-redfin.kext", "qcom-sm7250.kext"]

    # 3. Tampered kext inside tarball fails SHA-256 manifest verification cleanly
    tamper_dir = tmp_path / "tamper"
    with tarfile.open(kexts_tar, "r:gz") as tf:
        tf.extractall(tamper_dir)
    target_k = next(tamper_dir.rglob("periph-redfin.kext"))
    target_k.write_bytes(target_k.read_bytes() + b"\x00")
    bad_tar = tmp_path / "namios-kexts-bad.tar.gz"
    with tarfile.open(bad_tar, "w:gz") as tf:
        for child in tamper_dir.iterdir():
            tf.add(child, arcname=child.name)
    with pytest.raises(InstallerError, match="SHA-256 mismatch"):
        collect_dropin_kexts(kexts_dir=bad_tar, work_dir=tmp_path / "work-bad")


# ---- 11. MUNCH-05 Task 1 (profile-driven cmdline, Touch ID gate, kext selection) ----


def test_build_cmdline_handles_namiroot0_and_keeps_redfin_shape():
    from installer.catalog import build_cmdline, load_device_profile
    munch = load_device_profile("munch")
    got = build_cmdline("ios27", device=munch)
    toks = got.split()
    assert "rd=namiroot0" in toks and "rd=ufsroot0" not in toks
    assert toks.index("ufsroot=ios27") == toks.index("rd=namiroot0") + 1
    assert "rd=namiroot0" in munch.minimal_cmdline  # not mutated
    red = build_cmdline("userdata", device=load_device_profile("redfin"))
    rt = red.split()
    assert rt.index("ufsroot=userdata") == rt.index("rd=ufsroot0") + 1


def test_munch_touchid_flag_and_kext_selection(tmp_path):
    from installer.catalog import load_device_profile
    from installer.kext_select import load_device_kext_names, select_device_kexts
    assert load_device_profile("munch").supports_touchid is False
    assert load_device_profile("redfin").supports_touchid is True
    names = load_device_kext_names("munch")
    assert names == ["NamiCoreCrypto","NamiAMFI","QcomSoC","QcomAdrenoA6xx","QcomDisplayMDSS","QcomAudioADSP","QcomModemIPA","QcomCameraVenus","NamiPMICQcom"]
    kdir = tmp_path / "kexts"; kdir.mkdir()
    paths = []
    for n in ["QcomWCN399x", *names]:
        p = kdir / f"{n}.kext"; p.mkdir(); paths.append(p)
    sel = select_device_kexts(paths, "munch", repo_root=REPO_ROOT)
    assert [p.name for p in sel] == [f"{n}.kext" for n in names]
    assert all("WCN399x" not in p.name for p in sel)
    # missing manifest kext fails loudly
    with pytest.raises(InstallerError, match="QcomDisplayMDSS"):
        select_device_kexts([p for p in paths if p.name != "QcomDisplayMDSS.kext"], "munch", repo_root=REPO_ROOT)


def test_kext_select_synthetic_manifest_order_and_legacy_none(tmp_path):
    from installer.kext_select import load_device_kext_names, select_device_kexts

    repo = tmp_path / "repo"
    probe_dir = repo / "devices" / "probe"
    probe_dir.mkdir(parents=True)
    (probe_dir / "kexts.toml").write_text(
        '[pack]\ndevice = "probe"\nkexts = ["B", "A"]\n',
        encoding="utf-8",
    )
    assert load_device_kext_names("probe", repo_root=repo) == ["B", "A"]
    assert load_device_kext_names("no-such-device", repo_root=repo) is None

    kdir = tmp_path / "ks"
    kdir.mkdir()
    paths = []
    for n in ("A", "B", "C"):
        p = kdir / f"{n}.kext"
        p.mkdir()
        paths.append(p)
    selected = select_device_kexts(paths, "probe", repo_root=repo)
    assert [p.name for p in selected] == ["B.kext", "A.kext"]

    # No manifest: legacy behaviour returns the input list unchanged.
    legacy = select_device_kexts(paths, "no-such-device", repo_root=repo)
    assert legacy == paths

    # Missing kext named by the manifest fails loudly.
    with pytest.raises(InstallerError, match="A"):
        select_device_kexts([p for p in paths if p.name != "A.kext"], "probe", repo_root=repo)


def test_kext_select_malformed_manifest_fails_clearly(tmp_path):
    from installer.kext_select import load_device_kext_names

    repo = tmp_path / "repo"
    manifest = repo / "devices" / "probe" / "kexts.toml"
    manifest.parent.mkdir(parents=True)

    manifest.write_text("[pack\nkexts = [\n", encoding="utf-8")
    with pytest.raises(InstallerError, match="Invalid device kext manifest"):
        load_device_kext_names("probe", repo_root=repo)

    manifest.write_text('kexts = ["A"]\n', encoding="utf-8")
    with pytest.raises(InstallerError, match=r"missing a \[pack\] table"):
        load_device_kext_names("probe", repo_root=repo)

    manifest.write_text('[pack]\nkexts = "A"\n', encoding="utf-8")
    with pytest.raises(InstallerError, match="list of non-empty strings"):
        load_device_kext_names("probe", repo_root=repo)

    manifest.write_text('[pack]\nkexts = [""]\n', encoding="utf-8")
    with pytest.raises(InstallerError, match="list of non-empty strings"):
        load_device_kext_names("probe", repo_root=repo)


def test_build_cmdline_missing_rd_token_appends_ufsroot():
    from dataclasses import replace
    from installer.catalog import build_cmdline, load_device_profile

    prof = replace(load_device_profile("redfin"), minimal_cmdline=("debug=12", "serial=1"))
    toks = build_cmdline(device=prof, minimal=True).split()
    assert toks[-1] == "ufsroot=userdata"


def test_sys41_multidevice_cmdline_and_input_slots():
    from installer.catalog import build_bringup_cmdline, build_input_slots, load_device_profile

    for codename in ("redfin", "bramble", "barbet", "sunfish", "flame"):
        prof = load_device_profile(codename)
        cl = build_cmdline(partition_name="ios27", device=prof)
        assert "ufsroot=ios27" in cl
        bcl = build_bringup_cmdline(partition_name="userdata", device=prof)
        assert "nami.nodefaults=1" in bcl and "sweetusb=2" in bcl and "ufsroot=userdata" in bcl

        full_slots = {s.id: s for s in build_input_slots(prof, bringup=False)}
        assert full_slots["ipsw_main"].required is True
        assert full_slots["pixel_factory"].required is True
        assert codename in full_slots["pixel_factory"].title
        assert f"twrp-*-{codename}.img" in full_slots["twrp_img"].accepted_formats

        bringup_slots = {s.id: s for s in build_input_slots(prof, bringup=True)}
        assert bringup_slots["oss_bundle"].required is True
        assert bringup_slots["ipsw_main"].required is False
        assert bringup_slots["pixel_factory"].required is False


def test_sys41_probe_and_flash_honor_expected_device(tmp_path: Path, monkeypatch):
    monkeypatch.setattr("installer.device.find_executable", lambda names: f"/mock/{names[0]}")

    def fake_runner(cmd, timeout=30):
        j = " ".join(cmd)
        if "adb" in cmd[0] and "devices" in j:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"List of devices attached\n", stderr=b"")
        if "fastboot" in cmd[0] and j.endswith("devices"):
            return subprocess.CompletedProcess(cmd, 0, stdout=b"FLAMESERIAL\tfastboot\n", stderr=b"")
        if "getvar product" in j:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"product: flame\n")
        if "getvar unlocked" in j:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"unlocked: yes\n")
        if "getvar current-slot" in j:
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"current-slot: a\n")
        return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"")

    st_flame = probe_device(runner=fake_runner, expected_device="flame")
    assert st_flame.connected and st_flame.product == "flame" and st_flame.matches_device and not st_flame.is_redfin

    st_redfin = probe_device(runner=fake_runner, expected_device="redfin")
    assert st_redfin.connected and not st_redfin.matches_device

    boot_img = tmp_path / "namios-flame-bringup-boot.img"
    boot_img.write_bytes(b"ANDROID!" + b"\0" * 64)
    res = flash_device(mode="ram-boot", boot_img=boot_img, runner=fake_runner, expected_device="flame", log=lambda _: None)
    assert res["device"] == "flame"
    with pytest.raises(InstallerError, match="mismatched device"):
        flash_device(mode="ram-boot", boot_img=boot_img, runner=fake_runner, expected_device="redfin", log=lambda _: None)


@pytest.mark.parametrize("codename,want_size", [("bramble", 100663296), ("flame", 67108864)])
def test_sys41_bringup_build_end_to_end_zero_proprietary_files(tmp_path: Path, codename: str, want_size: int):
    from installer.builder import BuildConfig, run_build
    from installer.catalog import load_device_profile
    from installer.cli import main as cli_main

    pf = tmp_path / "pf27"
    (pf / "builds" / "xnu" / "generic").mkdir(parents=True)
    _make_minimal_macho_kernel_with_symtab(pf / "builds" / "xnu" / "generic" / "kernel.development.nami")
    (pf / "builds" / "shim" / "s1").mkdir(parents=True)
    (pf / "builds" / "shim" / "s1" / "shim-Image.lz4").write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 512)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle").mkdir(parents=True)
    (pf / "builds" / "hmetal-mesa" / "m1" / "bench" / "NamiMetal.bundle" / "NamiMetal").write_bytes(b"HM")
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver").mkdir(parents=True)
    (pf / "builds" / "ios27-userland" / "u1" / "System" / "Library" / "Audio" / "Plug-Ins" / "HAL" / "RedwoodAudio.driver" / "RedwoodAudio").write_bytes(b"RA")

    empty_inputs = tmp_path / "empty-inputs"
    empty_inputs.mkdir()
    out_dir = tmp_path / f"out-{codename}"

    prof = load_device_profile(codename)
    rep_full = scan_inputs(input_dir=empty_inputs, repo_root=REPO_ROOT, pf27_dir=pf, device=prof, bringup=False)
    assert rep_full["can_build"] is False
    rep_bringup = scan_inputs(input_dir=empty_inputs, repo_root=REPO_ROOT, pf27_dir=pf, device=prof, bringup=True)
    assert rep_bringup["can_build"] is True and rep_bringup["device"] == codename and rep_bringup["bringup"] is True

    dtb_file: Path | None = None
    if prof.boot_header_version == "2":
        # Header v2 devices require --dtb and must fail with a clear message when omitted
        with pytest.raises(InstallerError, match="header v2.*--dtb"):
            run_build(
                BuildConfig(
                    input_dir=empty_inputs,
                    output_dir=out_dir,
                    work_dir=tmp_path / f"work-{codename}-nodtb",
                    device=codename,
                    bringup=True,
                    repo_root=REPO_ROOT,
                    pf27_dir=pf,
                ),
                log=lambda _: None,
            )
        dtb_file = tmp_path / f"{codename}.dtb"
        dtb_file.write_bytes(b"\xd0\x0d\xfe\xed" + b"\x00" * 60)

    summary = run_build(
        BuildConfig(
            input_dir=empty_inputs,
            output_dir=out_dir,
            work_dir=tmp_path / f"work-{codename}",
            device=codename,
            bringup=True,
            dtb_path=dtb_file,
            repo_root=REPO_ROOT,
            pf27_dir=pf,
        ),
        log=lambda _: None,
    )
    assert summary["device"] == codename and summary["bringup"] is True
    boot_path = Path(summary["outputs"]["boot_img"]["path"])
    assert boot_path.name == f"namios-{codename}-bringup-boot.img"
    assert boot_path.stat().st_size == want_size
    assert boot_path.read_bytes()[:8] == b"ANDROID!"
    assert (out_dir / f"namios-{codename}-bringup-boot.sha256").is_file()
    assert (out_dir / "build-summary.json").is_file()

    # Verify CLI --device + --bringup flags work cleanly
    assert cli_main(["--device", codename, "guide", "--bringup"]) == 0
    assert cli_main(["--device", codename, "check", "--bringup", "--inputs", str(empty_inputs), "--pf27", str(pf), "--json"]) == 0



