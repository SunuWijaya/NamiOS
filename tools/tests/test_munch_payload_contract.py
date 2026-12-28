"""Host-only contract tests for the MUNCH-04 mkadt CLI /chosen/nami-board and mkpayload device contract."""

from __future__ import annotations

import io
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
sys.path.insert(0, str(TOOLS))

import adt  # noqa: E402
import mkadt  # noqa: E402
import mkpayload  # noqa: E402


def _run_mkadt(out_path: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(TOOLS / "mkadt.py"), str(out_path), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def _chosen_board(blob: bytes) -> adt.Node | None:
    root, _ = adt.parse(blob)
    chosen = next((c for c in root.children if c.name == "chosen"), None)
    if chosen is None:
        return None
    return next((c for c in chosen.children if c.name == "nami-board"), None)


def _chosen_props(blob: bytes) -> dict[str, bytes]:
    root, _ = adt.parse(blob)
    chosen = next(c for c in root.children if c.name == "chosen")
    return {k: v for k, _f, v in chosen.props}


def _payload_chosen_props(payload: bytes) -> dict[str, bytes]:
    adt_off, adt_size = struct.unpack_from("<2Q", payload, 0x20)
    return _chosen_props(payload[adt_off : adt_off + adt_size])


def _write_minimal_macho(path: Path) -> Path:
    """Synthetic 64-bit ARM64 Mach-O (single __TEXT segment + LC_UNIXTHREAD) for mkpayload.build."""
    seg_va = 0xFFFFFFF007004000
    seg_size = 0x4000
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19,
        72,
        b"__TEXT\x00" + b"\x00" * 9,
        seg_va,
        seg_size,
        0,
        seg_size,
        5,
        5,
        0,
        0,
    )
    regs_tail = struct.pack("<Q", seg_va + 0x100) + b"\x00" * 8
    thread_cmd = struct.pack("<IIII", 0x5, 16 + 272, 6, 68) + b"\x00" * (32 * 8) + regs_tail
    cmds = seg_cmd + thread_cmd
    hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(cmds), 0, 0)
    blob = bytearray(seg_size)
    blob[: len(hdr)] = hdr
    blob[len(hdr) : len(hdr) + len(cmds)] = cmds
    path.write_bytes(bytes(blob))
    return path


def _write_firmware(fw_dir: Path, names: tuple[str, ...], prefix: bytes) -> dict[str, bytes]:
    out: dict[str, bytes] = {}
    for i, name in enumerate(names):
        data = prefix + str(i).encode()
        (fw_dir / name).write_bytes(data)
        out[name] = data
    return out


class TestMunchPayloadContract(unittest.TestCase):
    def test_mkadt_device_munch_emits_valid_board_node(self) -> None:
        with tempfile.TemporaryDirectory(prefix="munch-board-") as td:
            out = Path(td) / "munch.adt"
            res = _run_mkadt(out, "--device", "munch", "--highmem")
            self.assertEqual(res.returncode, 0, res.stderr)
            blob = out.read_bytes()

            board = _chosen_board(blob)
            self.assertIsNotNone(board, "mkadt --device munch must install /chosen/nami-board")
            props = {k: v for k, _f, v in board.props}

            self.assertEqual(props["codename"].rstrip(b"\0"), b"munch")
            self.assertEqual(props["soc"].rstrip(b"\0"), b"sm8250")
            self.assertTrue(props["model"].rstrip(b"\0"), "model must be non-empty")

            boot_args = props["default-boot-args"].rstrip(b"\0").decode("utf-8", "replace")
            args = dict(tok.split("=", 1) if "=" in tok else (tok, "") for tok in boot_args.split())
            self.assertIn("ufsrw=1", boot_args.split())
            self.assertEqual(args.get("ufsrw"), "1")
            self.assertNotEqual(args.get("cpus"), "1")
            self.assertNotIn("cpus=1", boot_args.split())

            for key, want in (("mdss_carve", 0x9D400000), ("dsi_pkt_mem", 0x9E200000)):
                self.assertIn(key, props, f"missing board-only address {key}")
                self.assertEqual(len(props[key]), 8, f"{key} must be a u64")
                val = struct.unpack("<Q", props[key])[0]
                self.assertNotEqual(val, 0)
                self.assertEqual(val, want)
                self.assertGreaterEqual(val, 0x9C000000)
                self.assertLess(val, 0x9E300000)

            root, _ = adt.parse(blob)
            mkadt.validate_nami_board_node(
                root,
                mkadt.load_required_board_keys(),
                fdt_only=True,
                board_only_addrs=("mdss_carve", "dsi_pkt_mem"),
            )

    def test_gpu_fw_files_munch_and_fallback(self) -> None:
        self.assertEqual(
            mkpayload.gpu_fw_files("munch"),
            ("a650_gmu.bin", "a650_sqe.fw", "a650_zap.mdt", "a650_zap.b02"),
        )
        self.assertEqual(
            mkpayload.gpu_fw_files(),
            ("a650_gmu.bin", "a650_sqe.fw", "a620_zap.mdt", "a620_zap.b02"),
        )
        self.assertEqual(mkpayload.gpu_fw_files(), mkpayload.GPU_FW)
        with self.assertRaises(ValueError):
            mkpayload.gpu_fw_files("definitely-not-a-device")

    def test_add_gpufw_to_adt_uses_device_names(self) -> None:
        with tempfile.TemporaryDirectory(prefix="munch-gpufw-") as td:
            t = Path(td)
            adt_path = t / "munch.adt"
            res = _run_mkadt(adt_path, "--device", "munch", "--highmem")
            self.assertEqual(res.returncode, 0, res.stderr)

            fw_dir = t / "fw"
            fw_dir.mkdir()
            expected = _write_firmware(fw_dir, mkpayload.gpu_fw_files("munch"), b"munch-fw-")
            # Decoys must be ignored when explicit names are passed.
            (fw_dir / "a620_zap.mdt").write_bytes(b"decoy-a620-mdt")
            (fw_dir / "a620_zap.b02").write_bytes(b"decoy-a620-b02")

            out = mkpayload.add_gpufw_to_adt(
                adt_path.read_bytes(),
                str(fw_dir),
                names=mkpayload.gpu_fw_files("munch"),
            )
            props = _chosen_props(out)
            for name, data in expected.items():
                self.assertEqual(props.get("gpufw," + name), data, f"missing {name}")
            self.assertIn("gpufw,a650_zap.mdt", props)
            self.assertIn("gpufw,a650_zap.b02", props)
            self.assertFalse(
                [k for k in props if k.startswith("gpufw,a620_")],
                "munch payload must not embed redfin a620_* firmware",
            )
            self.assertIsNotNone(_chosen_board(out))

    def test_add_gpufw_to_adt_default_keeps_redfin_names(self) -> None:
        with tempfile.TemporaryDirectory(prefix="munch-gpufw-default-") as td:
            t = Path(td)
            adt_path = t / "legacy.adt"
            res = _run_mkadt(adt_path, "--highmem")
            self.assertEqual(res.returncode, 0, res.stderr)

            fw_dir = t / "fw"
            fw_dir.mkdir()
            expected = _write_firmware(fw_dir, mkpayload.GPU_FW, b"redfin-fw-")
            out = mkpayload.add_gpufw_to_adt(adt_path.read_bytes(), str(fw_dir))
            props = _chosen_props(out)
            for name, data in expected.items():
                self.assertEqual(props.get("gpufw," + name), data, f"missing {name}")
            self.assertFalse([k for k in props if k.startswith("gpufw,a650_zap.")])

    def test_build_with_device_uses_munch_firmware_names(self) -> None:
        with tempfile.TemporaryDirectory(prefix="munch-payload-") as td:
            t = Path(td)
            adt_path = t / "munch.adt"
            res = _run_mkadt(adt_path, "--device", "munch", "--highmem")
            self.assertEqual(res.returncode, 0, res.stderr)

            fw_dir = t / "fw"
            fw_dir.mkdir()
            expected = _write_firmware(fw_dir, mkpayload.gpu_fw_files("munch"), b"munch-fw-")
            (fw_dir / "a620_zap.mdt").write_bytes(b"decoy-a620-mdt")
            (fw_dir / "a620_zap.b02").write_bytes(b"decoy-a620-b02")

            kernel = _write_minimal_macho(t / "kernel")
            with mock.patch.object(mkpayload, "kernel_symbols", return_value=(0, 0)):
                payload, _info = mkpayload.build(
                    str(kernel),
                    str(adt_path),
                    mkpayload.payload_cmdline("munch"),
                    gpufw_dir=str(fw_dir),
                    device="munch",
                )
            props = _payload_chosen_props(payload)
            for name, data in expected.items():
                self.assertEqual(props.get("gpufw," + name), data, f"missing {name}")
            self.assertFalse([k for k in props if k.startswith("gpufw,a620_")])

    def test_payload_cmdline_from_munch_pack(self) -> None:
        with (REPO / "devices" / "munch" / "device.toml").open("rb") as f:
            pack = tomllib.load(f)
        minimal = pack["boot"]["minimal_cmdline"]
        self.assertIn("cpus=8", minimal)
        self.assertIn("rd=namiroot0", minimal)

        helper = mkpayload.payload_cmdline("munch")
        self.assertEqual(helper, " ".join(minimal))
        tokens = helper.split()
        for tok in ("debug=12", "serial=1", "cpus=8", "keepsyms=1", "rd=namiroot0"):
            self.assertIn(tok, tokens)
        self.assertNotIn("cpus=1", tokens)
        self.assertEqual(mkpayload.payload_cmdline(), "debug=0xc serial=3 cpus=1 keepsyms=1")

    def test_cli_passes_device_and_uses_device_cmdline(self) -> None:
        help_res = subprocess.run(
            [sys.executable, str(TOOLS / "mkpayload.py"), "--help"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(help_res.returncode, 0, help_res.stderr)
        self.assertIn("--device", help_res.stdout)

        calls: list[tuple[tuple[object, ...], dict[str, object]]] = []

        def fake_build(*args: object, **kwargs: object) -> tuple[bytes, dict[str, object]]:
            calls.append((args, kwargs))
            return b"PAYLOAD", {"size": 7, "segs": []}

        with tempfile.TemporaryDirectory(prefix="munch-cli-") as td:
            t = Path(td)
            with mock.patch.object(mkpayload, "build", side_effect=fake_build), redirect_stdout(io.StringIO()):
                for i, extra in enumerate(
                    (
                        ["--device", "munch"],
                        ["--device", "munch", "--cmdline", "custom=1"],
                        [],
                    )
                ):
                    out = t / f"out{i}.bin"
                    rc = mkpayload.main([str(t / "k"), str(t / "a"), str(out), *extra])
                    self.assertEqual(rc, 0)
                    self.assertEqual(out.read_bytes(), b"PAYLOAD")

        self.assertEqual(len(calls), 3)
        args, kwargs = calls[0]
        self.assertEqual(kwargs.get("device"), "munch")
        self.assertEqual(args[2], mkpayload.payload_cmdline("munch"))
        args, kwargs = calls[1]
        self.assertEqual(kwargs.get("device"), "munch")
        self.assertEqual(args[2], "custom=1")
        args, kwargs = calls[2]
        self.assertIsNone(kwargs.get("device"))
        self.assertEqual(args[2], "debug=0xc serial=3 cpus=1 keepsyms=1")

    def test_legacy_mkadt_cli_without_device_is_unchanged(self) -> None:
        with tempfile.TemporaryDirectory(prefix="munch-legacy-") as td:
            t = Path(td)

            qemu_out = t / "qemu.adt"
            res = _run_mkadt(qemu_out, "--qemu", "--cpus", "2")
            self.assertEqual(res.returncode, 0, res.stderr)
            qemu_board = _chosen_board(qemu_out.read_bytes())
            # Current legacy --qemu behavior keeps its generic qemu-virt board node.
            self.assertIsNotNone(qemu_board)
            qemu_props = {k: v for k, _f, v in qemu_board.props}
            self.assertEqual(qemu_props["codename"].rstrip(b"\0"), b"qemu-virt")
            self.assertEqual(qemu_props["model"].rstrip(b"\0"), b"QEMU ARM Virtual Machine")
            self.assertEqual(qemu_props["soc"].rstrip(b"\0"), b"qemu-virt")
            self.assertEqual(qemu_props["default-boot-args"].rstrip(b"\0"), b"")
            self.assertNotIn("mdss_carve", qemu_props)
            self.assertNotIn("dsi_pkt_mem", qemu_props)

            legacy_out = t / "legacy.adt"
            res2 = _run_mkadt(legacy_out, "--highmem")
            self.assertEqual(res2.returncode, 0, res2.stderr)
            self.assertIsNone(
                _chosen_board(legacy_out.read_bytes()),
                "mkadt CLI without --device must not add a device /chosen/nami-board node",
            )


if __name__ == "__main__":
    unittest.main()
