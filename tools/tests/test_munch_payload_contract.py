"""Host-only contract tests for the MUNCH-04 mkadt CLI /chosen/nami-board installation."""

from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
sys.path.insert(0, str(TOOLS))

import adt  # noqa: E402
import mkadt  # noqa: E402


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
