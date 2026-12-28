#!/usr/bin/env python3
"""Host unit tests for shim/bootimg_cfg.py (MUNCH-02).

Verifies the munch device pack produces Android boot header v1 mkbootimg
arguments with the expected addresses, that v1 never receives --dtb, and that
the v2 path keeps its DTB and compression handling.
"""
import importlib.util
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SPEC = REPO / "shim" / "bootimg_cfg.py"


def load_mod():
    spec = importlib.util.spec_from_file_location("bootimg_cfg", SPEC)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class MunchBootImgTests(unittest.TestCase):
    def test_munch_header_v1_args(self):
        mod = load_mod()
        cfg = mod.boot_packaging(str(REPO / "devices/munch/device.toml"))
        self.assertEqual(cfg["header_version"], "1")
        self.assertEqual(cfg["base"], "0x10000000")
        self.assertEqual(cfg["pagesize"], "2048")
        self.assertEqual(cfg["kernel_offset"], "0x00008000")
        self.assertEqual(cfg["ramdisk_offset"], "0x01000000")
        self.assertEqual(cfg["tags_offset"], "0x00000100")
        self.assertEqual(cfg["kernel_compression"], "gzip")
        self.assertFalse(cfg["avb_footer"])
        self.assertIn("dtb", cfg)
        args = mod.mkboot_args(cfg, "Image.gz", "ramdisk.bin", "boot.img")
        self.assertIn("--header_version", args)
        self.assertEqual(args[args.index("--header_version") + 1], "1")
        self.assertIn("--base", args)
        self.assertEqual(args[args.index("--base") + 1], "0x10000000")
        self.assertIn("--pagesize", args)
        self.assertEqual(args[args.index("--pagesize") + 1], "2048")
        self.assertIn("--kernel_offset", args)
        self.assertEqual(args[args.index("--kernel_offset") + 1], "0x00008000")
        self.assertIn("--ramdisk_offset", args)
        self.assertEqual(args[args.index("--ramdisk_offset") + 1], "0x01000000")
        self.assertIn("--tags_offset", args)
        self.assertEqual(args[args.index("--tags_offset") + 1], "0x00000100")
        self.assertIn("--kernel", args)
        self.assertEqual(args[args.index("--kernel") + 1], "Image.gz")
        self.assertIn("--ramdisk", args)
        self.assertEqual(args[args.index("--ramdisk") + 1], "ramdisk.bin")
        self.assertIn("-o", args)
        self.assertEqual(args[args.index("-o") + 1], "boot.img")
        self.assertIn("--os_version", args)
        self.assertIn("--os_patch_level", args)
        self.assertIn("--cmdline", args)
        self.assertNotIn("--dtb", args)  # v1 has no dtb_size/dtb_addr fields

    def test_v1_ignores_dtb_argument(self):
        mod = load_mod()
        cfg = mod.boot_packaging(str(REPO / "devices/munch/device.toml"))
        args = mod.mkboot_args(cfg, "Image.gz", "ramdisk.bin", "boot.img", dtb="/tmp/x.dtb")
        self.assertNotIn("--dtb", args)

    def test_v2_keeps_dtb_and_lz4(self):
        mod = load_mod()
        cfg = {"header_version": "2", "base": "0x10000000", "pagesize": "2048",
               "kernel_offset": "0x00008000", "ramdisk_offset": "0x01000000",
               "tags_offset": "0x00000100", "kernel_compression": "lz4",
               "avb_footer": True}
        args = mod.mkboot_args(cfg, "Image.lz4", "ramdisk.bin", "boot.img", dtb="/tmp/x.dtb")
        self.assertEqual(args[args.index("--header_version") + 1], "2")
        self.assertIn("--dtb", args)
        self.assertEqual(args[args.index("--dtb") + 1], "/tmp/x.dtb")

    def test_redfin_defaults(self):
        mod = load_mod()
        cfg = mod.boot_packaging(str(REPO / "devices/redfin/device.toml"))
        self.assertEqual(cfg["header_version"], "3")
        self.assertEqual(cfg["kernel_compression"], "lz4")
        self.assertTrue(cfg["avb_footer"])
        args = mod.mkboot_args(cfg, "Image.lz4", "ramdisk.bin", "boot.img")
        self.assertEqual(args[args.index("--header_version") + 1], "3")
        self.assertEqual(args[args.index("--base") + 1], "0x10000000")
        self.assertEqual(args[args.index("--pagesize") + 1], "2048")
        self.assertNotIn("--dtb", args)

    def test_missing_toml_uses_redfin_defaults(self):
        mod = load_mod()
        cfg = mod.boot_packaging(str(REPO / "devices" / "no-such-device" / "device.toml"))
        self.assertEqual(cfg["header_version"], "3")
        self.assertEqual(cfg["kernel_compression"], "lz4")
        self.assertTrue(cfg["avb_footer"])
        self.assertEqual(cfg["base"], "0x10000000")
        self.assertEqual(cfg["pagesize"], "2048")

    def test_numeric_toml_values_normalized(self):
        mod = load_mod()
        # boot_packaging must normalize ints (e.g. TOML hex literals) to the
        # same string form mkbootimg expects.
        import tempfile
        with tempfile.TemporaryDirectory(prefix="bootimg-cfg-") as td:
            p = Path(td) / "device.toml"
            p.write_text(
                "[boot]\n"
                "header_version = 1\n"
                'base = "0x10000000"\n'
                "pagesize = 2048\n"
                'kernel_offset = "0x00008000"\n'
                'ramdisk_offset = "0x01000000"\n'
                'tags_offset = "0x00000100"\n'
                'kernel_compression = "gzip"\n'
                "avb_footer = false\n"
            )
            cfg = mod.boot_packaging(str(p))
            self.assertEqual(cfg["header_version"], "1")
            self.assertEqual(cfg["pagesize"], "2048")
            self.assertFalse(cfg["avb_footer"])


if __name__ == "__main__":
    unittest.main()
