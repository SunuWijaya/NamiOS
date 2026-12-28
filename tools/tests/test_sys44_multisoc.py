#!/usr/bin/env python3
"""Host unit tests for SYS-44: Multi-SoC boot & platform readiness.

Covers:
  1. Synthetic non-Qualcomm device.toml fixtures (Tensor 3-cluster/9-core/v4/24.576MHz,
     Exynos 4-cluster/10-core/GICv4/26MHz with gicd < 0x01000000 and 64-bit MPIDRs,
     MediaTek 3-cluster/8-core/v4-vendor_boot/13MHz) through mkadt.build(),
     apply_nami_board(), and validate_nami_board_node().
  2. Android boot.img v4 packing & unpacking (combined boot, split boot + init_boot,
     split boot + vendor_boot) via installer.builder.build_boot_image() and
     tools/agent/mkimage.py repack_boot_image_args().
  3. Host-compiled C tests for:
     - shim/mmu.c TGran16 probe & dynamic IPS (>64 GiB PA)
     - core/nami_cpu_topo.{h,c} ID_AA64ISAR2_EL1 QARMA3 PAC decode & 4-cluster/10-core FDT
     - GICv4 VLPIS=1 (0x40000) redistributor walk & Aff3:Aff2:Aff1:Aff0 matching
     - Dynamic CNTFRQ_EL0 <-> 24 MHz overflow-free scaling across 13/19.2/24.576/25.6/26 MHz.
"""
from __future__ import annotations

import os
import shlex
import struct
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
sys.path.insert(0, str(REPO))
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(TOOLS / "agent"))

import adt  # noqa: E402
import mkadt  # noqa: E402
import mkimage  # noqa: E402
from installer.builder import build_boot_image  # noqa: E402
from installer.catalog import load_device_profile  # noqa: E402


def _make_minimal_macho_kernel(path: Path) -> Path:
    """Create a tiny valid arm64 Mach-O with one __TEXT segment for mkpayload.py."""
    page = 0x4000
    vmaddr = 0xFFFFFFF007004000
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19,  # LC_SEGMENT_64
        72,
        b"__TEXT\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00",
        vmaddr,
        page,
        0,
        page,
        5,
        5,
        0,
        0,
    )
    unixthread = struct.pack("<IIII", 0x5, 16 + 272, 6, 68) + (b"\x00" * (32 * 8)) + struct.pack("<Q", vmaddr + 0x100) + (b"\x00" * 8)
    cmds = seg_cmd + unixthread
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(cmds), 0, 0)
    blob = hdr + cmds
    blob = blob.ljust(page, b"\x00")
    path.write_bytes(blob)
    return path


def _find_child(node_obj, name: str):
    return next((c for c in node_obj.children if c.name == name), None)


def _tensor_device_data() -> dict:
    """Google Tensor G3-like 3-cluster, 9-core, v4 init_boot, 24.576 MHz fixture (zero QCOM keys)."""
    return {
        "device": {
            "codename": "shiba_sim",
            "model": "Synthetic Tensor G3",
            "vendor": "Google",
            "soc": "gs301",
            "soc_marketing": "Google Tensor G3",
            "cpu_name": "ARM Cortex-X3/A715/A510",
            "gpu": "Mali-G715",
            "gpu_chip_id": 0x11850000,
            "cpus": 9,
            "amp": True,
            "cpu_clusters": ["E", "E", "E", "E", "M", "M", "M", "M", "P"],
            "cpu_mpidrs": [0x000, 0x100, 0x200, 0x300, 0x10000, 0x10100, 0x10200, 0x10300, 0x20000],
            "vtimer_intid": 27,
            "ipi_sgi": 1,
            "timebase_hz": 24576000,
            "gic_version": 3,
            "cpu_compatible": ["arm,cortex-a510", "arm,armv9"],
            "wlan_compatible": "brcm,bcm4389-pcie",
            "ufs_compatible": "samsung,exynos-ufs",
            "compatible": ["google,gs301", "google,shiba"],
        },
        "display": {
            "early_fb_pa": 0xF8000000,
            "early_fb_size": 0x02000000,
            "width": 1080,
            "height": 2400,
            "stride": 4320,
            "refresh_hz": 120,
            "max_nits": 1400,
            "gamut": "P3",
        },
        "ios": {
            "profile": "d421ap",
            "version": "27.3",
            "build": "24C69",
            "product_main": "iPhone12,3",
            "device_class_main": "d421ap",
        },
        "boot": {
            "partition_size": 67108864,
            "init_boot_partition_size": 8388608,
            "header_version": "4",
            "ramdisk_partition": "init_boot",
            "os_version": "14.0.0",
            "os_patch_level": "2024-03",
            "header_cmdline": "console=null",
            "avb_salt": "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff",
            "minimal_cmdline": ["debug=12", "serial=1", "cpus=9", "rd=ufsroot0"],
            "defaults": {"tb24": "1", "ufsrw": "1"},
        },
        "soc": {
            "addrs": {
                "gicd": 0x10400000,
                "gicr": 0x10440000,
                "mct": 0x101C0000,
                "aoc": 0x19000000,
                "ufs": 0x14700000,
            },
            "irqs": {
                "mct": 480,
                "ufs": 352,
            },
            "streams": {
                "dpu": [0x200, 0x3FF],
            },
        },
    }


def _exynos_device_data() -> dict:
    """Samsung Exynos 2400-like 4-cluster, 10-core, GICv4 (0x40000), 26 MHz, gicd < 0x01000000 fixture."""
    return {
        "device": {
            "codename": "e2400_sim",
            "model": "Synthetic Exynos 2400",
            "vendor": "Samsung",
            "soc": "exynos2400",
            "cpu_name": "ARM Cortex-X4/A720/A520",
            "gpu": "Xclipse 940",
            "cpus": 10,
            "amp": True,
            "cpu_clusters": ["E", "E", "E", "E", "M1", "M1", "M1", "M2", "M2", "P"],
            # Include >32-bit Aff3 MPIDR on prime core to exercise 64-bit reg encoding
            "cpu_mpidrs": [
                0x000, 0x100, 0x200, 0x300,
                0x10000, 0x10100, 0x10200,
                0x20000, 0x20100,
                0x100030000,
            ],
            "vtimer_intid": 27,
            "ipi_sgi": 1,
            "timebase_hz": 26000000,
            "gic_version": 4,
            "gicr_stride": 0x40000,
        },
        "display": {
            "early_fb_pa": 0xE0000000,
            "width": 1440,
            "height": 3120,
            "stride": 5760,
            "refresh_hz": 120,
        },
        "ios": {"profile": "d421ap"},
        "boot": {"header_version": "4", "defaults": {"tb24": "1"}},
        "soc": {
            "addrs": {
                "gicd": 0x00800000,  # intentionally < legacy 0x01000000 SOC_BASE!
                "gicr": 0x00840000,
                "s3c_wdt": 0x10060000,
                "acpm": 0x15900000,
                "xclipse": 0x18500000,
            },
            "irqs": {
                "s3c_wdt": 4096,  # GICv3.1 Extended SPI!
                "mct_g0": 512,
            },
            "streams": {
                "xclipse": [0x0, 0x1FF],
            },
        },
    }


def _mediatek_device_data() -> dict:
    """MediaTek Dimensity 9300-like 3-cluster, 8-core, 13 MHz, v4 vendor_boot fixture."""
    return {
        "device": {
            "codename": "mt6989_sim",
            "model": "Synthetic Dimensity 9300",
            "vendor": "MediaTek",
            "soc": "mt6989",
            "cpu_name": "ARM Cortex-X4/A720",
            "gpu": "Immortalis-G720",
            "cpus": 8,
            "amp": True,
            "cpu_clusters": ["E", "E", "E", "E", "M", "M", "M", "P"],
            "cpu_mpidrs": [0x000, 0x100, 0x200, 0x300, 0x10000, 0x10100, 0x10200, 0x20000],
            "vtimer_intid": 27,
            "ipi_sgi": 1,
            "timebase_hz": 13000000,
            "gic_version": 4,
            "ufs_compatible": "mediatek,mt8183-ufshci",
        },
        "display": {
            "early_fb_pa": 0x7E000000,
            "width": 1260,
            "height": 2800,
            "stride": 5040,
            "refresh_hz": 120,
        },
        "ios": {
            "profile": "d421ap",
            "version": "27.3",
            "build": "24C69",
            "product_main": "iPhone12,3",
            "device_class_main": "d421ap",
        },
        "boot": {
            "partition_size": 67108864,
            "vendor_boot_partition_size": 67108864,
            "header_version": "4",
            "ramdisk_partition": "vendor_boot",
            "os_version": "14.0.0",
            "os_patch_level": "2024-05",
            "header_cmdline": "console=null",
            "avb_salt": "aabbccddeeff00112233445566778899aabbccddeeff00112233445566778899",
            "minimal_cmdline": ["debug=12", "serial=1", "cpus=8", "rd=ufsroot0"],
            "defaults": {"tb24": "1"},
        },
        "soc": {
            "addrs": {
                "gicd": 0x0C000000,
                "gicr": 0x0C040000,
                "systimer": 0x1C011000,
                "ccci": 0x10003000,
                "ufs": 0x112B0000,
            },
            "irqs": {
                "systimer": 288,
            },
            "streams": {
                "m4u": [0x10, 0xFF],
            },
        },
    }


class TestSys44NonQualcommAdt(unittest.TestCase):
    def test_is_qualcomm_soc_classification(self) -> None:
        for q in ("sm7250", "SM8150", "sdm845", "qcom-lito", "msm8998", "sc8280xp"):
            self.assertTrue(mkadt.is_qualcomm_soc(q), f"expected Qualcomm for {q}")
        for non_q in ("gs101", "gs301", "exynos2400", "mt6989", "dimensity9300", "qemu-virt", ""):
            self.assertFalse(mkadt.is_qualcomm_soc(non_q), f"expected non-Qualcomm for {non_q}")

    def test_synthetic_tensor_exynos_mediatek_adt_build_and_validate(self) -> None:
        req = mkadt.load_required_board_keys(repo_dir=REPO)
        for name, data in (
            ("tensor", _tensor_device_data()),
            ("exynos", _exynos_device_data()),
            ("mediatek", _mediatek_device_data()),
        ):
            with self.subTest(soc=name):
                root = mkadt.build(seed=b"\x55" * 256, highmem=True, device_data=data)
                mkadt.apply_nami_board(root, device_data=data)
                blob = adt.serialize(root)
                parsed, _ = adt.parse(blob)

                # Must validate cleanly with ZERO Qualcomm keys!
                mkadt.validate_nami_board_node(parsed, req, device_data=data)

                chosen = _find_child(parsed, "chosen")
                board = _find_child(chosen, "nami-board")
                self.assertIsNotNone(board)
                self.assertEqual(board.prop("soc"), data["device"]["soc"].encode() + b"\0")
                self.assertEqual(board.prop("cpu-name"), data["device"]["cpu_name"].encode() + b"\0")

                # Verify custom non-Qualcomm keys packed with exact wire sizes
                for k, v in data["soc"]["addrs"].items():
                    self.assertEqual(struct.unpack("<Q", board.prop(k))[0], v)
                for k, v in data["soc"]["irqs"].items():
                    self.assertEqual(struct.unpack("<I", board.prop(f"irq-{k}"))[0], v)
                for k, v in data["soc"]["streams"].items():
                    self.assertEqual(struct.unpack("<2I", board.prop(f"stream-{k}")), tuple(v))

                # Verify /arm-io ranges never underflows and GICR size scales with ncpus * stride
                arm_io = _find_child(parsed, "arm-io")
                ranges = struct.unpack("<3Q", arm_io.prop("ranges"))
                soc_base = ranges[1]
                self.assertGreater(soc_base, 0)
                gic = _find_child(arm_io, "gic")
                gic_reg = struct.unpack("<4Q", gic.prop("reg"))
                self.assertEqual(soc_base + gic_reg[0], data["soc"]["addrs"]["gicd"])
                self.assertEqual(soc_base + gic_reg[2], data["soc"]["addrs"]["gicr"])
                stride = 0x40000 if data["device"].get("gic_version", 3) >= 4 else 0x20000
                self.assertGreaterEqual(gic_reg[3], data["device"]["cpus"] * stride)

                # Verify non-Qualcomm root & CPU compatible (no qcom,kryo470 / xiaomi,sweet)
                root_compat = parsed.prop("compatible")
                self.assertIn(b"nami,board\0", root_compat)
                self.assertNotIn(b"xiaomi,sweet\0", root_compat)
                self.assertNotIn(b"qcom,sm8150\0", root_compat)

                cpus = _find_child(parsed, "cpus")
                self.assertEqual(len(cpus.children), data["device"]["cpus"])
                cpu0_compat = cpus.children[0].prop("compatible")
                self.assertIn(b"ARM,v8\0", cpu0_compat)
                self.assertNotIn(b"qcom,kryo470\0", cpu0_compat)

                if name == "exynos":
                    # Exynos fixture: GICv4 redistributor-stride=0x40000, gicr_size=10*0x40000, 64-bit CPU reg
                    self.assertEqual(struct.unpack("<Q", gic.prop("redistributor-stride"))[0], 0x40000)
                    self.assertEqual(gic_reg[3], 10 * 0x40000)
                    self.assertEqual(struct.unpack("<I", cpus.prop("#address-cells"))[0], 2)
                    self.assertEqual(len(cpus.children[9].prop("reg")), 8)
                    self.assertEqual(struct.unpack("<Q", cpus.children[9].prop("reg"))[0], 0x100030000)
                    # No ufs addr in Exynos fixture -> /nami-ufs omitted
                    self.assertIsNone(_find_child(parsed, "nami-ufs"))
                if name == "mediatek":
                    ufs = _find_child(parsed, "nami-ufs")
                    self.assertIsNotNone(ufs)
                    self.assertEqual(ufs.prop("compatible"), b"mediatek,mt8183-ufshci\0")


class TestSys44BootV4Images(unittest.TestCase):
    def _write_toml_repo(self, base: Path, codename: str, toml_text: str) -> Path:
        fake_repo = base / "repo"
        (fake_repo / "devices" / codename).mkdir(parents=True)
        (fake_repo / "devices" / codename / "device.toml").write_text(toml_text, encoding="utf-8")
        (fake_repo / "xnu" / "src" / "pexpert" / "pexpert" / "arm64").mkdir(parents=True)
        (fake_repo / "xnu" / "src" / "pexpert" / "pexpert" / "arm64" / "nami_board_gen.h").write_bytes(
            (REPO / "xnu" / "src" / "pexpert" / "pexpert" / "arm64" / "nami_board_gen.h").read_bytes()
        )
        (fake_repo / "tools").mkdir(parents=True)
        for fn in ("adt.py", "mkadt.py", "mkpayload.py", "ios_profile.py"):
            (fake_repo / "tools" / fn).write_bytes((TOOLS / fn).read_bytes())
        os.symlink(TOOLS / "agent", fake_repo / "tools" / "agent")
        os.symlink(REPO / "ios", fake_repo / "ios")
        return fake_repo

    def test_mkimage_repack_args_v2_v3_v4_and_split_init_boot(self) -> None:
        base_v3 = [
            "--header_version", "3",
            "--os_version", "14.0.0",
            "--os_patch_level", "2024-01",
            "--kernel", "/tmp/k",
            "--ramdisk", "/tmp/r",
            "--cmdline", "console=null",
        ]
        b4, ib4 = mkimage.repack_boot_image_args(base_v3, "/tmp/pay", target_header_version="4", split_init_boot=False)
        self.assertIsNone(ib4)
        self.assertEqual(b4[b4.index("--header_version") + 1], "4")
        self.assertEqual(b4[b4.index("--ramdisk") + 1], "/tmp/pay")

        b4s, ib4s = mkimage.repack_boot_image_args(base_v3, "/tmp/pay", target_header_version="4", split_init_boot=True)
        self.assertNotIn("--ramdisk", b4s)
        self.assertEqual(b4s[b4s.index("--header_version") + 1], "4")
        self.assertIsNotNone(ib4s)
        self.assertEqual(ib4s[ib4s.index("--header_version") + 1], "4")
        self.assertEqual(ib4s[ib4s.index("--ramdisk") + 1], "/tmp/pay")
        self.assertNotIn("--kernel", ib4s)

        with self.assertRaises(ValueError):
            mkimage.repack_boot_image_args(base_v3, "/tmp/pay", target_header_version="3", split_init_boot=True)

    def test_builder_boot_v4_init_boot_and_vendor_boot_roundtrip(self) -> None:
        unpack_py = TOOLS / "agent" / "vendor" / "mkbootimg" / "unpack_bootimg.py"
        avb_py = TOOLS / "agent" / "vendor" / "avb" / "avbtool.py"

        with tempfile.TemporaryDirectory(prefix="sys44-bootv4-") as td:
            t = Path(td)
            kern = _make_minimal_macho_kernel(t / "kernel.development.nami")
            shim = t / "shim-Image.lz4"
            shim.write_bytes(b"\x04\x22\x4d\x18" + b"\x40\x40\xc0\x00" + b"\x00" * 1024)

            tensor_toml = textwrap.dedent("""\
                [device]
                codename = "shiba_sim"
                model = "Synthetic Tensor G3"
                vendor = "Google"
                soc = "gs301"
                gpu = "Mali-G715"
                cpus = 9
                amp = true
                cpu_clusters = ["E", "E", "E", "E", "M", "M", "M", "M", "P"]
                vtimer_intid = 27
                ipi_sgi = 1
                timebase_hz = 24576000

                [display]
                early_fb_pa = 0xf8000000
                width = 1080
                height = 2400
                stride = 4320
                refresh_hz = 120

                [ios]
                profile = "d421ap"
                version = "27.3"
                build = "24C69"
                product_main = "iPhone12,3"
                device_class_main = "d421ap"

                [boot]
                partition_size = 67108864
                init_boot_partition_size = 8388608
                header_version = "4"
                ramdisk_partition = "init_boot"
                os_version = "14.0.0"
                os_patch_level = "2024-03"
                header_cmdline = "console=null"
                avb_salt = "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff"
                minimal_cmdline = ["debug=12", "serial=1", "cpus=9", "rd=ufsroot0"]

                [boot.defaults]
                tb24 = "1"

                [soc.addrs]
                gicd = 0x10400000
                gicr = 0x10440000
                mct = 0x101c0000

                [soc.irqs]
                mct = 480

                [soc.streams]
                dpu = [0x200, 0x3ff]
            """)
            fake_repo = self._write_toml_repo(t, "shiba_sim", tensor_toml)
            prof = load_device_profile("shiba_sim", devices_dir=fake_repo / "devices")
            out_boot = t / "out" / "boot.img"
            res = build_boot_image(
                kernel_path=kern,
                shim_lz4_path=shim,
                d421ap_adt_path=None,
                gpufw_dir=None,
                output_boot_img=out_boot,
                cmdline="debug=12 serial=1 cpus=9 rd=ufsroot0",
                repo_root=fake_repo,
                log=lambda _: None,
                device=prof,
            )
            self.assertEqual(res["header_version"], "4")
            self.assertEqual(res["ramdisk_partition"], "init_boot")
            init_boot = Path(res["init_boot_path"])
            self.assertTrue(out_boot.is_file())
            self.assertTrue(init_boot.is_file())

            # Unpack boot.img -> header v4, kernel present, ramdisk empty!
            u_boot = t / "u_boot"
            b_args = shlex.split(
                subprocess.check_output(
                    [sys.executable, str(unpack_py), "--boot_img", str(out_boot), "--out", str(u_boot), "--format=mkbootimg"],
                    text=True,
                )
            )
            self.assertEqual(b_args[b_args.index("--header_version") + 1], "4")
            self.assertTrue((u_boot / "kernel").is_file())
            self.assertEqual((u_boot / "kernel").read_bytes(), shim.read_bytes())
            self.assertFalse((u_boot / "ramdisk").exists() and (u_boot / "ramdisk").stat().st_size > 0)

            # Unpack init_boot.img -> header v4, kernel empty, ramdisk has SWEETXNU/NAMIXNU payload!
            u_ib = t / "u_ib"
            ib_args = shlex.split(
                subprocess.check_output(
                    [sys.executable, str(unpack_py), "--boot_img", str(init_boot), "--out", str(u_ib), "--format=mkbootimg"],
                    text=True,
                )
            )
            self.assertEqual(ib_args[ib_args.index("--header_version") + 1], "4")
            ib_rd = (u_ib / "ramdisk").read_bytes()
            self.assertIn(ib_rd[:8], (b"SWEETXNU", b"NAMIXNU\0"))

            # Verify AVB footers on both boot.img and init_boot.img
            avb_boot = subprocess.check_output([sys.executable, str(avb_py), "info_image", "--image", str(out_boot)], text=True)
            avb_ib = subprocess.check_output([sys.executable, str(avb_py), "info_image", "--image", str(init_boot)], text=True)
            self.assertIn("Partition Name:        boot", avb_boot)
            self.assertIn("Partition Name:        init_boot", avb_ib)

            # Also verify v4 vendor_boot placement roundtrip
            out_boot_vb = t / "out_vb" / "boot.img"
            res_vb = build_boot_image(
                kernel_path=kern,
                shim_lz4_path=shim,
                d421ap_adt_path=None,
                gpufw_dir=None,
                output_boot_img=out_boot_vb,
                cmdline="debug=12 serial=1 cpus=9 rd=ufsroot0",
                repo_root=fake_repo,
                log=lambda _: None,
                device=prof,
                ramdisk_placement="vendor_boot",
            )
            vb_img = Path(res_vb["vendor_boot_path"])
            self.assertTrue(vb_img.is_file())
            avb_vb = subprocess.check_output([sys.executable, str(avb_py), "info_image", "--image", str(vb_img)], text=True)
            self.assertIn("Partition Name:        vendor_boot", avb_vb)
            u_vb = t / "u_vb"
            subprocess.check_call(
                [sys.executable, str(unpack_py), "--boot_img", str(vb_img), "--out", str(u_vb), "--format=mkbootimg"],
                stdout=subprocess.DEVNULL,
            )
            frags = list(u_vb.glob("vendor_ramdisk*"))
            self.assertTrue(any(f.read_bytes()[:8] in (b"SWEETXNU", b"NAMIXNU\0") for f in frags))


class TestSys44HostCLogic(unittest.TestCase):
    def test_c_mmu_gicv4_pac_isar2_and_timer_scaling(self) -> None:
        c_src = textwrap.dedent("""\
            #include <assert.h>
            #include <stdbool.h>
            #include <stdint.h>
            #include <stdio.h>
            #include <string.h>

            #include "shim/mmu.h"
            #include "xnu/src/bsd/dev/nami/core/nami_cpu_topo.h"

            /* --- Mirror of pe_fiq.c GICv3/v4 redistributor walk & Aff3:Aff2:Aff1:Aff0 match --- */
            #define GICR_PE_SIZE      0x20000ULL
            #define GICR_PE_SIZE_V4   0x40000ULL
            #define GICR_TYPER_VLPIS  0x02ULL
            #define GICR_TYPER_LAST   0x10ULL

            struct fake_gicr {
                uint64_t offset;
                uint64_t typer;
            };

            static uint32_t mpidr_to_gicr_aff(uint64_t mpidr) {
                return (uint32_t)((mpidr & 0xFFFFFFULL) | (((mpidr >> 32) & 0xFFULL) << 24));
            }

            static uint64_t sim_find_gicr(const struct fake_gicr *tbl, size_t n, uint64_t gicr_size,
                                          uint64_t override_stride, uint64_t mpidr) {
                uint32_t want = mpidr_to_gicr_aff(mpidr);
                for (uint64_t off = 0; off < gicr_size; ) {
                    uint64_t typer = 0;
                    int found = 0;
                    for (size_t i = 0; i < n; i++) {
                        if (tbl[i].offset == off) {
                            typer = tbl[i].typer;
                            found = 1;
                            break;
                        }
                    }
                    assert(found);
                    uint32_t aff = (uint32_t)(typer >> 32);
                    if (aff == want) return off;
                    if (typer & GICR_TYPER_LAST) break;
                    uint64_t step = override_stride ? override_stride
                        : ((typer & GICR_TYPER_VLPIS) ? GICR_PE_SIZE_V4 : GICR_PE_SIZE);
                    off += step;
                }
                return ~0ULL;
            }

            /* --- Mirror of nami_power.c dynamic CNTFRQ_EL0 <-> timebase_hz scaling --- */
            static uint64_t gcd64(uint64_t a, uint64_t b) {
                while (b != 0) { uint64_t t = a % b; a = b; b = t; }
                return a ? a : 1ULL;
            }
            static void compute_ratio(uint64_t hw_hz, uint64_t abs_hz, uint64_t *num, uint64_t *den) {
                if (!hw_hz || !abs_hz || hw_hz == abs_hz) { *num = 1; *den = 1; return; }
                uint64_t g = gcd64(hw_hz, abs_hz);
                uint64_t n = hw_hz / g, d = abs_hz / g;
                while (d > (1ULL << 30) || n > (1ULL << 30)) { n = (n + 1) >> 1; d = (d + 1) >> 1; }
                *num = n ? n : 1; *den = d ? d : 1;
            }
            static uint64_t scale_ceil(uint64_t d_abs, uint64_t num, uint64_t den) {
                if (den == 0 || num == den) return d_abs;
                uint64_t q = d_abs / den;
                uint64_t r = d_abs % den;
                return q * num + (r * num + den - 1ULL) / den;
            }

            int main(void) {
                /* 1. shim/mmu.c TGran16 & dynamic IPS (>64 GiB PA) */
                assert(mmu_tgran16_supported(0x0ULL << 20) == 0);
                assert(mmu_tgran16_supported(0xfULL << 20) == 0);
                assert(mmu_tgran16_supported(0x1ULL << 20) == 1);
                assert(mmu_tgran16_supported(0x2ULL << 20) == 1);

                uint32_t t0sz = 0, ips = 0, bits = 0;
                /* 36-bit PARange (1) with 8 GiB max_pa -> T0SZ=28, IPS=1 */
                assert(mmu_select_tcr_params((1ULL << 20) | 1ULL, 8ULL << 30, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 28 && ips == 1 && bits == 36);
                /* 36-bit PARange cannot map 128 GiB */
                assert(mmu_select_tcr_params((1ULL << 20) | 1ULL, 128ULL << 30, &t0sz, &ips, &bits) == -3);
                /* 40-bit PARange (2) with 128 GiB -> T0SZ=24 (L1 walk), IPS=2 */
                assert(mmu_select_tcr_params((1ULL << 20) | 2ULL, 128ULL << 30, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 24 && ips == 2 && bits == 40);
                /* 44-bit PARange (4) with 2 TiB -> T0SZ=20 (L1 walk), IPS=4 */
                assert(mmu_select_tcr_params((1ULL << 20) | 4ULL, 2ULL << 40, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 20 && ips == 4 && bits == 44);
                /* 48-bit PARange (5) with 32 TiB -> T0SZ=16 (L1 walk), IPS=5 */
                assert(mmu_select_tcr_params((1ULL << 20) | 5ULL, 32ULL << 40, &t0sz, &ips, &bits) == 0);
                assert(t0sz == 16 && ips == 5 && bits == 48);

                /* 2. ARMv8.6/v9 QARMA3 PAC decode via ID_AA64ISAR2_EL1.{APA3,GPA3} */
                assert(nami_pac_has_pac(0, 0) == false);
                assert(nami_pac_has_pac(1ULL << 4, 0) == true);   /* ISAR1.APA */
                assert(nami_pac_has_pac(0, 1ULL << 12) == true);  /* ISAR2.APA3 (Cortex-X3/X4/A715/A720/A520) */
                assert(nami_pac_has_pac(0, 1ULL << 8) == true);   /* ISAR2.GPA3 */
                assert(nami_pac_isar2_has_pac(0x00000000000000ffULL) == false);
                assert(nami_pac_compute_nopac_compat(nami_pac_has_pac(0, 1ULL << 12), false) == false);
                assert(nami_pac_compute_nopac_compat(nami_pac_has_pac(0, 1ULL << 12), true) == true);

                /* 3. GICv4 VLPIS=1 (0x40000) stride + Aff3:Aff2:Aff1:Aff0 matching */
                struct fake_gicr gicv4[4] = {
                    { 0x00000ULL, ((uint64_t)0x00000000ULL << 32) | GICR_TYPER_VLPIS },
                    { 0x40000ULL, ((uint64_t)0x00010000ULL << 32) | GICR_TYPER_VLPIS },
                    { 0x80000ULL, ((uint64_t)0x00020100ULL << 32) | GICR_TYPER_VLPIS },
                    { 0xC0000ULL, ((uint64_t)0x01030000ULL << 32) | GICR_TYPER_VLPIS | GICR_TYPER_LAST },
                };
                assert(sim_find_gicr(gicv4, 4, 0x100000ULL, 0, 0x000000000ULL) == 0x00000ULL);
                assert(sim_find_gicr(gicv4, 4, 0x100000ULL, 0, 0x000010000ULL) == 0x40000ULL);
                assert(sim_find_gicr(gicv4, 4, 0x100000ULL, 0, 0x000020100ULL) == 0x80000ULL);
                assert(sim_find_gicr(gicv4, 4, 0x100000ULL, 0, 0x100030000ULL) == 0xC0000ULL);
                assert(sim_find_gicr(gicv4, 4, 0x100000ULL, 0, 0x000040000ULL) == ~0ULL);

                /* 4. Dynamic CNTFRQ_EL0 <-> 24 MHz scaling across 13 / 19.2 / 24.576 / 25.6 / 26 MHz */
                const struct { uint64_t hz; uint64_t want_n; uint64_t want_d; } freqs[] = {
                    { 13000000ULL, 13, 24 },   /* MediaTek */
                    { 19200000ULL,  4,  5 },   /* Qualcomm */
                    { 24000000ULL,  1,  1 },   /* Native 24 MHz */
                    { 24576000ULL, 128, 125 }, /* Tensor */
                    { 25600000ULL, 16, 15 },   /* Exynos 25.6 MHz */
                    { 26000000ULL, 13, 12 },   /* Exynos 26 MHz */
                };
                for (size_t i = 0; i < sizeof(freqs)/sizeof(freqs[0]); i++) {
                    uint64_t num = 0, den = 0;
                    compute_ratio(freqs[i].hz, 24000000ULL, &num, &den);
                    assert(num == freqs[i].want_n && den == freqs[i].want_d);
                    /* 1 second at 24 MHz must scale to exact hardware ticks for 1 second */
                    assert(scale_ceil(24000000ULL, num, den) == freqs[i].hz);
                    /* 1000 seconds without overflow */
                    assert(scale_ceil(24000000000ULL, num, den) == freqs[i].hz * 1000ULL);
                }

                printf("SYS44_HOST_C_OK\\n");
                return 0;
            }
        """)
        with tempfile.TemporaryDirectory(prefix="sys44-c-") as td:
            t = Path(td)
            src = t / "test_sys44.c"
            exe = t / "test_sys44"
            src.write_text(c_src, encoding="utf-8")
            subprocess.check_call([
                "cc", "-Wall", "-Wextra", "-Werror", "-DHOST_TEST",
                f"-I{REPO}",
                str(src),
                str(REPO / "shim" / "mmu.c"),
                "-o", str(exe),
            ])
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("SYS44_HOST_C_OK", out)


if __name__ == "__main__":
    unittest.main()
