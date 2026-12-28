#!/usr/bin/env python3
"""Host unit tests for shim/bootimg_cfg.py (MUNCH-02).

Verifies the munch device pack produces Android boot header v1 mkbootimg
arguments with the expected addresses, that v1 never receives --dtb, and that
the v2 path keeps its DTB and compression handling.
"""
import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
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
                "base = 0x10000000\n"
                "pagesize = 2048\n"
                "kernel_offset = 0x8000\n"
                "ramdisk_offset = 0x1000000\n"
                "tags_offset = 0x100\n"
                'kernel_compression = "gzip"\n'
                "avb_footer = false\n"
            )
            cfg = mod.boot_packaging(str(p))
            self.assertEqual(cfg["header_version"], "1")
            self.assertEqual(cfg["base"], "0x10000000")
            self.assertEqual(cfg["pagesize"], "2048")
            self.assertEqual(cfg["kernel_offset"], "0x00008000")
            self.assertEqual(cfg["ramdisk_offset"], "0x01000000")
            self.assertEqual(cfg["tags_offset"], "0x00000100")
            self.assertFalse(cfg["avb_footer"])


def _shim_toolchain_available() -> bool:
    if not shutil.which("bash") or not shutil.which("lz4") or not shutil.which("gzip"):
        return False
    cc = shutil.which("clang")
    if not cc:
        return False
    lld = shutil.which("ld.lld")
    if not lld:
        return False
    bindir = Path(cc).parent
    return all((bindir / t).is_file() or shutil.which(t) for t in ("llvm-objdump", "llvm-objcopy", "llvm-nm"))


def _synthetic_dtb(total_size: int = 64, marker: bytes = b"NAMIOS-TEST-DTB-MARKER") -> bytes:
    header = struct.pack(
        ">IIIIIIIIII",
        0xD00DFEED,
        total_size,
        40,
        total_size,
        40,
        17,
        16,
        0,
        0,
        max(0, total_size - 40),
    )
    pad = marker + b"\x00" * total_size
    return header + pad[: total_size - 40]


@unittest.skipUnless(_shim_toolchain_available(), "shim build toolchain not available on this host")
class BuildShV1DtbTests(unittest.TestCase):
    def _run_build(self, tmpdir: Path, dtb_path: Path, out_img: Path):
        tmp_env = tmpdir / "tmp"
        tmp_env.mkdir(exist_ok=True)
        env = os.environ.copy()
        env.update({"NAMI_DEVICE": "munch", "SHIM_DTB": str(dtb_path), "TMPDIR": str(tmp_env)})
        res = subprocess.run(
            ["bash", "shim/build.sh", "", str(out_img)],
            cwd=REPO,
            env=env,
            capture_output=True,
            text=True,
            timeout=180,
        )
        return res, tmp_env

    def test_v1_packages_appended_dtb_in_temp_dir_only(self):
        dtb = _synthetic_dtb()
        with tempfile.TemporaryDirectory(prefix="shim-build-v1-") as td:
            tmpdir = Path(td)
            dtb_path = tmpdir / "synthetic.dtb"
            dtb_path.write_bytes(dtb)
            out_img = tmpdir / "munch-v1-boot.img"
            res, tmp_env = self._run_build(tmpdir, dtb_path, out_img)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertTrue(out_img.is_file())

            data = out_img.read_bytes()
            self.assertEqual(data[:8], b"ANDROID!")
            kernel_size = struct.unpack_from("<I", data, 8)[0]
            page_size = struct.unpack_from("<I", data, 36)[0]
            self.assertEqual(page_size, 2048)
            kernel = data[page_size : page_size + kernel_size]
            self.assertTrue(kernel.startswith(b"\x1f\x8b"))  # gzip-compressed shim
            self.assertTrue(kernel.endswith(dtb))
            self.assertIn(b"NAMIOS-TEST-DTB-MARKER", kernel[-len(dtb) :])

            meta = Path(str(out_img) + ".dtb-meta").read_text(encoding="utf-8")
            self.assertIn("host/debug", meta)
            values = dict(
                line.split("=", 1)
                for line in meta.splitlines()
                if line and not line.startswith("#") and "=" in line
            )
            self.assertEqual(int(values["dtb_offset"]), kernel_size - len(dtb))
            self.assertEqual(int(values["dtb_size"]), len(dtb))

            # The raw DTB must never be left under shim/out or in the temp dir.
            out_dir = REPO / "shim" / "out"
            for path in out_dir.iterdir():
                self.assertNotIn("dtb", path.name.lower(), path)
                if path.is_file():
                    self.assertNotIn(b"NAMIOS-TEST-DTB-MARKER", path.read_bytes(), path)
            self.assertEqual(list(tmp_env.iterdir()), [])

    def test_v1_rejects_invalid_dtb_magic(self):
        bad = bytearray(_synthetic_dtb())
        bad[0:4] = b"\xde\x0d\xfe\xed"
        with tempfile.TemporaryDirectory(prefix="shim-build-v1-badmagic-") as td:
            tmpdir = Path(td)
            dtb_path = tmpdir / "bad-magic.dtb"
            dtb_path.write_bytes(bytes(bad))
            out_img = tmpdir / "boot.img"
            res, _ = self._run_build(tmpdir, dtb_path, out_img)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("SHIM_DTB", res.stderr)
            self.assertIn("magic", res.stderr.lower())
            self.assertFalse(out_img.exists())

    def test_v1_rejects_invalid_dtb_totalsize(self):
        bad = bytearray(_synthetic_dtb())
        struct.pack_into(">I", bad, 4, len(bad) + 4096)
        with tempfile.TemporaryDirectory(prefix="shim-build-v1-badsize-") as td:
            tmpdir = Path(td)
            dtb_path = tmpdir / "bad-size.dtb"
            dtb_path.write_bytes(bytes(bad))
            out_img = tmpdir / "boot.img"
            res, _ = self._run_build(tmpdir, dtb_path, out_img)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("SHIM_DTB", res.stderr)
            self.assertIn("totalsize", res.stderr.lower())
            self.assertFalse(out_img.exists())


if __name__ == "__main__":
    unittest.main()
