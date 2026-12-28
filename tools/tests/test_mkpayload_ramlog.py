#!/usr/bin/env python3
"""Host unit tests for pure-Python Mach-O LC_SYMTAB ramlog symbol resolution in tools/mkpayload.py."""

from __future__ import annotations

import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))

import adt  # noqa: E402
import mkpayload  # noqa: E402


def _make_minimal_adt(phys_base: int = 0x100000000, mem_size: int = 0x10000000) -> bytes:
    root = adt.Node()
    root.props = [("name", 0, b"device-tree\0")]
    chosen = adt.Node()
    chosen.props = [
        ("name", 0, b"chosen\0"),
        ("dram-base", 0, struct.pack("<Q", phys_base)),
        ("dram-size", 0, struct.pack("<Q", mem_size)),
    ]
    mmap = adt.Node()
    mmap.props = [("name", 0, b"memory-map\0")]
    chosen.children = [mmap]
    root.children = [chosen]
    return adt.serialize(root)


def _make_synthetic_kernel_macho(
    symbols: list[tuple[str, int, int]],
    *,
    virt_base: int = 0xFFFFFE0006000000,
    entry: int = 0xFFFFFE0006004000,
) -> bytes:
    """Build a minimal 64-bit ARM64 Mach-O with __TEXT, LC_UNIXTHREAD, and LC_SYMTAB."""
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        mkpayload.LC_SEGMENT_64,
        72,
        b"__TEXT",
        virt_base,
        0x4000,
        0,
        0x4000,
        5,
        5,
        0,
        0,
    )
    # arm_thread_state64: 34 u64 fields (x0..x28, fp, lr, sp, pc, cpsr)
    regs = [0] * 34
    regs[32] = entry
    thread_cmd = struct.pack("<IIII", mkpayload.LC_UNIXTHREAD, 16 + 34 * 8, 6, 34 * 2) + struct.pack("<34Q", *regs)

    strtab = bytearray(b"\0")
    nlists = bytearray()
    for name, n_type, value in symbols:
        strx = len(strtab)
        strtab.extend(name.encode("utf-8") + b"\0")
        nlists.extend(struct.pack("<IBBHQ", strx, n_type, 1 if (n_type & 0x0E) == 0x0E else 0, 0, value))

    symoff = 0x4000
    stroff = symoff + len(nlists)
    symtab_cmd = struct.pack("<6I", mkpayload.LC_SYMTAB, 24, symoff, len(symbols), stroff, len(strtab))

    cmds = seg_cmd + thread_cmd + symtab_cmd
    hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 3, len(cmds), 0, 0)
    buf = bytearray(hdr + cmds)
    assert len(buf) <= 0x4000
    buf.extend(b"\0" * (0x4000 - len(buf)))
    buf.extend(nlists)
    buf.extend(strtab)
    return bytes(buf)


class TestMkpayloadRamlog(unittest.TestCase):
    def test_kernel_symbols_parses_lc_symtab_and_ignores_stabs_and_undef(self):
        ring_va = 0xFFFFFE0007EFEE98
        total_va = 0xFFFFFE0007EFEE90
        macho = _make_synthetic_kernel_macho([
            ("_sweet_log_ring", 0x20, 0xDEADBEEF),    # N_STAB debug entry -> must be ignored
            ("_sweet_log_total", 0x01, 0xCAFEBABE),   # N_UNDF|N_EXT undefined -> must be ignored
            ("_other_symbol", 0x0F, 0xFFFFFE0006001000),
            ("_sweet_log_ring", 0x0F, ring_va),
            ("_sweet_log_total", 0x0F, total_va),
        ])
        got = mkpayload.kernel_symbols_from_buf(macho, "_sweet_log_ring", "_sweet_log_total", "_missing")
        self.assertEqual(got, [ring_va, total_va, 0])

    def test_build_embeds_ramlog_vas_without_external_nm(self):
        ring_va = 0xFFFFFE0007EFEE98
        total_va = 0xFFFFFE0007EFEE90
        macho = _make_synthetic_kernel_macho([
            ("_sweet_log_ring", 0x0F, ring_va),
            ("_sweet_log_total", 0x0F, total_va),
        ])
        with tempfile.TemporaryDirectory(prefix="mkpay-ramlog-") as td:
            kpath = Path(td) / "kernel.development.nami"
            apath = Path(td) / "test.adt"
            kpath.write_bytes(macho)
            apath.write_bytes(_make_minimal_adt())

            payload, info = mkpayload.build(str(kpath), str(apath), "debug=12 serial=1")
            got_ring, got_total = struct.unpack_from("<2Q", payload, mkpayload.RAMLOG)
            self.assertEqual((got_ring, got_total), (ring_va, total_va))
            self.assertEqual(info["ramlog"], (hex(ring_va), hex(total_va)))

    def test_build_falls_back_to_nami_log_symbol_names(self):
        ring_va = 0xFFFFFE0007001000
        total_va = 0xFFFFFE0007000FF8
        macho = _make_synthetic_kernel_macho([
            ("_nami_log_ring", 0x0F, ring_va),
            ("_nami_log_total", 0x0F, total_va),
        ])
        with tempfile.TemporaryDirectory(prefix="mkpay-nami-") as td:
            kpath = Path(td) / "kernel.development.nami"
            apath = Path(td) / "test.adt"
            kpath.write_bytes(macho)
            apath.write_bytes(_make_minimal_adt())

            payload, _ = mkpayload.build(str(kpath), str(apath), "debug=12")
            self.assertEqual(struct.unpack_from("<2Q", payload, mkpayload.RAMLOG), (ring_va, total_va))

    def test_missing_symbols_yield_zero(self):
        macho = _make_synthetic_kernel_macho([("_unrelated", 0x0F, 0xFFFFFE0006001234)])
        self.assertEqual(mkpayload.kernel_symbols_from_buf(macho, "_sweet_log_ring", "_sweet_log_total"), [0, 0])


if __name__ == "__main__":
    unittest.main()
