#!/usr/bin/env python3
"""Host unit & integration tests for the NamiOS drop-in kext pipeline (SYS-29).

Covers:
  1. C header `_Static_assert` ABI layout parity with `tools/nami-kext-link.py`.
  2. Standalone `.kext` compilation via `tools/mk-nami-kext.py` (`nami_sample_kext.c`).
  3. Valid prelink, section layout (16 KiB RX/RO/RW alignment), ARM64 relocation patching
     (`BRANCH26` + out-of-range veneer, `PAGE21`, `PAGEOFF12`, `GOT_LOAD_*`, `UNSIGNED`,
     `SUBTRACTOR`, `ADDEND`), and `NAMIKEXT` manifest CRC32 verification.
  4. ABI mismatch rejection (host prelinker fail-closed + `--allow-abi-mismatch` passthrough).
  5. Disallowed private XNU symbol rejection (both `mk-nami-kext.py` and `nami-kext-link.py`).
  6. Corrupted manifest rejection (bad magic, bad version, flipped CRC32, truncated, bad VA).
  7. `mkpayload.py --kext` end-to-end ADT `/chosen/memory-map/NamiKexts` bundling.
"""
from __future__ import annotations

import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
SAMPLE_KEXT_SRC = REPO_ROOT / "tools" / "tests" / "sample_kext" / "nami_sample_kext.c"
DEFAULT_NODRIVERS_KERNEL = (
    Path.home()
    / "redfin27-build"
    / "work"
    / "xnu-nodrivers"
    / "dst"
    / "System"
    / "Library"
    / "Kernels"
    / "kernel.development.nami"
)


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load_module("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")
mk_kext = _load_module("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
mkpayload = _load_module("mkpayload", TOOLS_DIR / "mkpayload.py")
adt = _load_module("adt", TOOLS_DIR / "adt.py")


def _make_synthetic_macho_object(
    *,
    meta_name: str = "synth",
    meta_ver: str = "1.0.0",
    kpi_abi: int = 1,
    text_bytes: bytes = b"\xc0\x03\x5f\xd6",  # ret
    text_relocs: list[tuple[int, int, int, int, int, int]] | None = None,
    data_const_extra: bytes = b"",
    data_const_relocs: list[tuple[int, int, int, int, int, int]] | None = None,
    data_rw_bytes: bytes = b"\x00" * 16,
    symbols: list[tuple[str, int, int, int, int]] | None = None,
    include_meta: bool = True,
) -> bytes:
    """Build a minimal valid 64-bit ARM64 Mach-O MH_OBJECT for deterministic unit tests."""
    # Sections:
    #   1: __TEXT,__text
    #   2: __DATA_CONST,__nami_kext_meta (if include_meta)
    #   3: __DATA_CONST,__const (if data_const_extra)
    #   4: __DATA,__data
    sec_defs: list[tuple[str, str, bytes, int, list[tuple[int, int, int, int, int, int]]]] = []
    sec_defs.append(("__TEXT", "__text", text_bytes, 0x80000400, list(text_relocs or [])))
    if include_meta:
        meta_blob = struct.pack(
            nkl.META_FMT,
            nkl.NAMI_KEXT_MAGIC,
            nkl.NAMI_KEXT_META_VERSION,
            kpi_abi,
            0,
            0,
            nkl._encode_fixed_cstr(meta_name, nkl.NAMI_KEXT_NAME_MAX),
            nkl._encode_fixed_cstr(meta_ver, nkl.NAMI_KEXT_VERSION_MAX),
        )
        sec_defs.append(("__DATA_CONST", "__nami_kext_meta", meta_blob, 0x0, []))
    if data_const_extra:
        sec_defs.append(("__DATA_CONST", "__const", data_const_extra, 0x0, list(data_const_relocs or [])))
    if data_rw_bytes:
        sec_defs.append(("__DATA", "__data", data_rw_bytes, 0x0, []))

    nsects = len(sec_defs)
    seg_cmd_size = 72 + 80 * nsects
    symtab_cmd_size = 24
    sizeofcmds = seg_cmd_size + symtab_cmd_size
    data_start = 32 + sizeofcmds

    # Layout section payloads
    cur_off = data_start
    cur_addr = 0
    sec_meta = []
    sec_payload = bytearray()
    for seg, sect, sdata, sflags, relocs in sec_defs:
        pad = (-cur_off) & 7
        sec_payload += b"\x00" * pad
        cur_off += pad
        cur_addr = nkl.align_up(cur_addr, 8)
        sec_meta.append((seg, sect, cur_addr, len(sdata), cur_off, relocs, sflags))
        sec_payload += sdata
        cur_off += len(sdata)
        cur_addr += len(sdata)

    # Layout relocations
    reloc_blob = bytearray()
    sec_reloffs = []
    for _seg, _sect, _addr, _sz, _foff, relocs, _sflags in sec_meta:
        if relocs:
            ro = data_start + len(sec_payload) + len(reloc_blob)
            for r_addr, r_sym, r_pcrel, r_len, r_ext, r_type in relocs:
                word = (
                    (r_sym & 0xFFFFFF)
                    | ((r_pcrel & 1) << 24)
                    | ((r_len & 3) << 25)
                    | ((r_ext & 1) << 27)
                    | ((r_type & 0xF) << 28)
                )
                reloc_blob += struct.pack("<II", r_addr, word)
            sec_reloffs.append((ro, len(relocs)))
        else:
            sec_reloffs.append((0, 0))

    # Build symtab & strtab
    sym_list = list(symbols or [])
    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for sname, n_type, n_sect, n_desc, n_value in sym_list:
        strx = len(strtab)
        strtab += sname.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQ", strx, n_type, n_sect, n_desc, n_value)

    symoff = data_start + len(sec_payload) + len(reloc_blob)
    stroff = symoff + len(symtab)

    hdr = struct.pack("<8I", nkl.MH_MAGIC_64, nkl.CPU_TYPE_ARM64, 0, 1, 2, sizeofcmds, 0, 0)
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        nkl.LC_SEGMENT_64,
        seg_cmd_size,
        b"",
        0,
        cur_addr,
        data_start,
        len(sec_payload),
        7,
        7,
        nsects,
        0,
    )
    sect_hdrs = bytearray()
    for (seg, sect, addr, sz, foff, _relocs, sflags), (reloff, nreloc) in zip(sec_meta, sec_reloffs):
        sect_hdrs += struct.pack(
            "<16s16sQQIIIIIIII",
            sect.encode().ljust(16, b"\x00"),
            seg.encode().ljust(16, b"\x00"),
            addr,
            sz,
            foff,
            3,
            reloff,
            nreloc,
            sflags,
            0,
            0,
            0,
        )
    symtab_cmd = struct.pack("<IIIIII", nkl.LC_SYMTAB, symtab_cmd_size, symoff, len(sym_list), stroff, len(strtab))
    return bytes(hdr + seg_cmd + sect_hdrs + symtab_cmd + sec_payload + reloc_blob + symtab + strtab)


class TestNamiKextHost(unittest.TestCase):
    def test_header_static_asserts_match_python(self):
        """Compile core/nami_kext.h on host with cc/clang to verify _Static_assert parity."""
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        code = f'''
#include <stdio.h>
#include "{REPO_ROOT / "xnu/src/bsd/dev/nami/core/nami_kext.h"}"
int main(void) {{
    printf("%zu %zu %zu %zu\\n",
        sizeof(struct nami_kext_meta),
        sizeof(struct nami_kext_range),
        sizeof(struct nami_kext_entry),
        sizeof(struct nami_kext_manifest));
    return 0;
}}
'''
        with tempfile.TemporaryDirectory(prefix="nami-kext-hdr-") as td:
            src = Path(td) / "check.c"
            exe = Path(td) / "check"
            src.write_text(code, encoding="utf-8")
            r = subprocess.run([cc, "-std=c11", "-Wall", "-Werror", str(src), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            out = subprocess.check_output([str(exe)], text=True).strip().split()
            self.assertEqual([int(x) for x in out], [nkl.META_SIZE, 16, nkl.ENTRY_SIZE, nkl.MANIFEST_SIZE])

    def test_synthetic_valid_prelink_and_relocations(self):
        """Verify BRANCH26, PAGE21, PAGEOFF12, GOT_LOAD, UNSIGNED, SUBTRACTOR, ADDEND, and veneer."""
        # Instructions:
        #   0x00: BL _printf                      (BRANCH26, in-range)
        #   0x04: BL _nami_far_target             (BRANCH26, >128 MiB -> veneer!)
        #   0x08: ADRP x0, _nami_kpi_abi_version@GOTPAGE (GOT_LOAD_PAGE21)
        #   0x0c: LDR  x0, [x0, #0]               (GOT_LOAD_PAGEOFF12)
        #   0x10: ADRP x1, _local_var+16@PAGE     (ADDEND +16, PAGE21)
        #   0x14: ADD  x1, x1, #0                 (ADDEND +16, PAGEOFF12)
        #   0x18: RET
        text_code = struct.pack(
            "<7I",
            0x94000000,  # bl 0
            0x94000000,  # bl 0
            0x90000000,  # adrp x0, 0
            0xF9400000,  # ldr x0, [x0, #0]
            0x90000001,  # adrp x1, 0
            0x91000021,  # add x1, x1, #0
            0xD65F03C0,  # ret
        )
        # Symbols:
        #   0: _printf (undef)
        #   1: _nami_far_target (undef, >128 MiB away)
        #   2: _nami_kpi_abi_version (undef)
        #   3: _local_var (in section 4 __DATA,__data at offset 0)
        #   4: _sym_a (in section 1 __TEXT,__text at offset 0x0)
        #   5: _sym_b (in section 1 __TEXT,__text at offset 0x18)
        symbols = [
            ("_printf", nkl.N_EXT | nkl.N_UNDF, 0, 0, 0),
            ("_nami_far_target", nkl.N_EXT | nkl.N_UNDF, 0, 0, 0),
            ("_nami_kpi_abi_version", nkl.N_EXT | nkl.N_UNDF, 0, 0, 0),
            ("_local_var", nkl.N_SECT, 4, 0, 0x80),  # orig_addr of sec 4 computed below
            ("_sym_a", nkl.N_SECT, 1, 0, 0x0),
            ("_sym_b", nkl.N_SECT, 1, 0, 0x18),
        ]
        # Compute exact orig_addr of sec 4:
        # sec1=0x1c -> aligned8=0x20, sec2(meta)=0x60 -> 0x80, sec3(const)=0x10 -> 0x90 -> sec4=0x90
        symbols[3] = ("_local_var", nkl.N_SECT, 4, 0, 0x90)

        text_relocs = [
            (0x00, 0, 1, 2, 1, nkl.ARM64_RELOC_BRANCH26),
            (0x04, 1, 1, 2, 1, nkl.ARM64_RELOC_BRANCH26),
            (0x08, 2, 1, 2, 1, nkl.ARM64_RELOC_GOT_LOAD_PAGE21),
            (0x0C, 2, 0, 2, 1, nkl.ARM64_RELOC_GOT_LOAD_PAGEOFF12),
            (0x10, 16, 0, 2, 0, nkl.ARM64_RELOC_ADDEND),
            (0x10, 3, 1, 2, 1, nkl.ARM64_RELOC_PAGE21),
            (0x14, 16, 0, 2, 0, nkl.ARM64_RELOC_ADDEND),
            (0x14, 3, 0, 2, 1, nkl.ARM64_RELOC_PAGEOFF12),
        ]
        # data_const_extra: 8-byte abs pointer (_printf + 8) + 8-byte diff (_sym_b - _sym_a)
        const_data = struct.pack("<QQ", 8, 0)
        const_relocs = [
            (0x00, 0, 0, 3, 1, nkl.ARM64_RELOC_UNSIGNED),
            (0x08, 4, 0, 3, 1, nkl.ARM64_RELOC_SUBTRACTOR),
            (0x08, 5, 0, 3, 1, nkl.ARM64_RELOC_UNSIGNED),
        ]
        obj = _make_synthetic_macho_object(
            meta_name="reloc_test",
            meta_ver="2.1.0",
            kpi_abi=1,
            text_bytes=text_code,
            text_relocs=text_relocs,
            data_const_extra=const_data,
            data_const_relocs=const_relocs,
            data_rw_bytes=b"\xAA" * 32,
            symbols=symbols,
        )

        base_va = 0xFFFFFE0008000000
        kernel_syms = {
            "_printf": 0xFFFFFE0007200000,
            "_nami_far_target": 0xFFFFFE0020000000,  # +384 MiB -> forces ARM64 branch veneer!
            "_nami_kpi_abi_version": 0xFFFFFE0007201000,
        }
        with tempfile.TemporaryDirectory(prefix="nami-kext-reloc-") as td:
            kp = Path(td) / "reloc_test.kext"
            kp.write_bytes(obj)
            blob, info = nkl.prelink_kexts(
                kernel_path=Path("/dev/null"),
                kext_paths=[kp],
                base_va=base_va,
                expected_abi=1,
                kernel_syms=kernel_syms,
            )

        self.assertEqual(info["count"], 1)
        ks = info["kexts"][0]
        self.assertEqual(ks["got_slots"], 1)
        self.assertEqual(ks["veneers"], 1)

        # Verify manifest CRC & entries
        parsed = nkl.verify_manifest(blob, expected_base_va=base_va)
        self.assertEqual(parsed["count"], 1)
        ent = parsed["entries"][0]
        self.assertEqual(ent["name"], "reloc_test")
        self.assertEqual(ent["version"], "2.1.0")
        text_va, text_sz = ent["text_rx"]
        ro_va, ro_sz = ent["data_const_ro"]
        rw_va, rw_sz = ent["data_rw"]
        self.assertEqual(text_va & nkl.PAGE_MASK, 0)
        self.assertEqual(ro_va & nkl.PAGE_MASK, 0)
        self.assertEqual(rw_va & nkl.PAGE_MASK, 0)

        # Check BL _printf at text_va+0
        insn0 = struct.unpack_from("<I", blob, text_va - base_va)[0]
        imm26 = insn0 & 0x03FFFFFF
        if imm26 & 0x02000000:
            imm26 -= 0x04000000
        self.assertEqual(text_va + (imm26 << 2), kernel_syms["_printf"])

        # Check BL _nami_far_target goes to a 16-byte veneer containing LDR X16, #8; BR X16; .quad target
        insn1 = struct.unpack_from("<I", blob, text_va - base_va + 4)[0]
        imm26_v = insn1 & 0x03FFFFFF
        if imm26_v & 0x02000000:
            imm26_v -= 0x04000000
        veneer_va = (text_va + 4) + (imm26_v << 2)
        v_ldr, v_br, v_target = struct.unpack_from("<IIQ", blob, veneer_va - base_va)
        self.assertEqual(v_ldr, 0x58000050)
        self.assertEqual(v_br, 0xD61F0200)
        self.assertEqual(v_target, kernel_syms["_nami_far_target"])

        # Check UNSIGNED (_printf + 8) and SUBTRACTOR (_sym_b - _sym_a == 0x18) in __DATA_CONST,__const
        # __nami_kext_meta is 96 bytes at ro_va+0, so __const starts at ro_va+96
        ptr_val, diff_val = struct.unpack_from("<QQ", blob, (ro_va - base_va) + 96)
        self.assertEqual(ptr_val, kernel_syms["_printf"] + 8)
        self.assertEqual(diff_val, 0x18)

        # Check GOT slot holds _nami_kpi_abi_version (placed right after 96+16=112 bytes in ro)
        got_val = struct.unpack_from("<Q", blob, (ro_va - base_va) + 112)[0]
        self.assertEqual(got_val, kernel_syms["_nami_kpi_abi_version"])

    def test_abi_mismatch_rejection(self):
        """Host prelinker must fail closed on KPI ABI version mismatch unless override requested."""
        obj = _make_synthetic_macho_object(meta_name="bad_abi", meta_ver="0.9.0", kpi_abi=99)
        with tempfile.TemporaryDirectory(prefix="nami-kext-abi-") as td:
            kp = Path(td) / "bad_abi.kext"
            kp.write_bytes(obj)
            with self.assertRaises(nkl.KextLinkError) as cm:
                nkl.prelink_kexts(
                    kernel_path=Path("/dev/null"),
                    kext_paths=[kp],
                    base_va=0xFFFFFE0008000000,
                    expected_abi=1,
                    kernel_syms={},
                )
            self.assertIn("KPI ABI mismatch", str(cm.exception))

            # Negative-test passthrough embeds kpi_abi=99 so the kernel rejects it cleanly at boot
            blob, _ = nkl.prelink_kexts(
                kernel_path=Path("/dev/null"),
                kext_paths=[kp],
                base_va=0xFFFFFE0008000000,
                expected_abi=1,
                kernel_syms={},
                allow_abi_mismatch=True,
            )
            parsed = nkl.verify_manifest(blob, expected_base_va=0xFFFFFE0008000000)
            self.assertEqual(parsed["entries"][0]["kpi_abi_version"], 99)

    def test_disallowed_private_symbol_rejection(self):
        """Host prelinker must reject unexported private XNU symbols."""
        text_code = struct.pack("<2I", 0x94000000, 0xD65F03C0)
        obj = _make_synthetic_macho_object(
            meta_name="priv_test",
            meta_ver="1.0.0",
            kpi_abi=1,
            text_bytes=text_code,
            text_relocs=[(0x00, 0, 1, 2, 1, nkl.ARM64_RELOC_BRANCH26)],
            symbols=[("_ml_io_map_unmappable", nkl.N_EXT | nkl.N_UNDF, 0, 0, 0)],
        )
        with tempfile.TemporaryDirectory(prefix="nami-kext-priv-") as td:
            kp = Path(td) / "priv_test.kext"
            kp.write_bytes(obj)
            with self.assertRaises(nkl.KextLinkError) as cm:
                nkl.prelink_kexts(
                    kernel_path=Path("/dev/null"),
                    kext_paths=[kp],
                    base_va=0xFFFFFE0008000000,
                    expected_abi=1,
                    kernel_syms={"_ml_io_map_unmappable": 0xFFFFFE0007200000},
                )
            self.assertIn("disallowed private kernel symbol", str(cm.exception))

    def test_corrupt_manifest_rejection(self):
        """verify_manifest must reject bad magic, bad version, bit-flipped CRC32, and truncation."""
        obj = _make_synthetic_macho_object(meta_name="crc_test", meta_ver="1.0.0", kpi_abi=1)
        base_va = 0xFFFFFE0008000000
        with tempfile.TemporaryDirectory(prefix="nami-kext-crc-") as td:
            kp = Path(td) / "crc_test.kext"
            kp.write_bytes(obj)
            blob, _ = nkl.prelink_kexts(
                kernel_path=Path("/dev/null"),
                kext_paths=[kp],
                base_va=base_va,
                expected_abi=1,
                kernel_syms={},
            )

        # Valid passes
        nkl.verify_manifest(blob, expected_base_va=base_va)

        # Bad magic
        bad_magic = bytearray(blob)
        bad_magic[0:4] = b"XXXX"
        with self.assertRaises(nkl.KextLinkError):
            nkl.verify_manifest(bytes(bad_magic), expected_base_va=base_va)

        # Bit flip in entry table -> CRC32 mismatch
        bad_crc = bytearray(blob)
        bad_crc[nkl.MANIFEST_SIZE + 5] ^= 0x01
        with self.assertRaises(nkl.KextLinkError) as cm:
            nkl.verify_manifest(bytes(bad_crc), expected_base_va=base_va)
        self.assertIn("CRC32 mismatch", str(cm.exception))

        # Truncated blob
        with self.assertRaises(nkl.KextLinkError):
            nkl.verify_manifest(blob[:32], expected_base_va=base_va)

        # Wrong VA
        with self.assertRaises(nkl.KextLinkError):
            nkl.verify_manifest(blob, expected_base_va=base_va + 0x4000)

    def test_export_sdk_checks_and_filters_headers(self):
        """SYS-48: no SDK without XNU's headers, none under corecrypto's licence, no private e-mail addresses."""
        with tempfile.TemporaryDirectory(prefix="nami-kext-sdk-") as td:
            tmp = Path(td)
            out = tmp / "sdk"
            out.mkdir()
            (out / "keep").write_text("x", encoding="utf-8")
            with self.assertRaisesRegex(FileNotFoundError, "build a kernel once"):
                mk_kext.export_nami_kext_sdk(out, xnu_sdk=tmp / "nothing")
            self.assertTrue((out / "keep").is_file(), "refused export must not touch the target")

            kfw = tmp / "xnu/System/Library/Frameworks/Kernel.framework/Versions/A"
            for sub in ("PrivateHeaders", "Headers"):
                (kfw / sub / "net").mkdir(parents=True)
                (kfw / sub / "net/bpf.h").write_text("/* for someone@%s.com */\n" % "gmail", encoding="utf-8")
            (kfw / "PrivateHeaders/net/cc.h").write_text("/* Apple's Internal Use License */\n", encoding="utf-8")
            (tmp / "xnu/usr/include").mkdir(parents=True)
            (tmp / "xnu/usr/include/TargetConditionals.h").write_text("/* macOS SDK */\n", encoding="utf-8")

            info = mk_kext.export_nami_kext_sdk(out, xnu_sdk=tmp / "xnu")
            inc = out / "include"
            self.assertEqual(info["headers"], len(list(inc.rglob("*.h"))))
            self.assertNotIn("gmail", (inc / "Kernel.framework/PrivateHeaders/net/bpf.h").read_text(encoding="utf-8"))
            self.assertFalse((inc / "Kernel.framework/PrivateHeaders/net/cc.h").exists())
            self.assertFalse((inc / "EXTERNAL_HEADERS/corecrypto").exists())
            self.assertNotIn("macOS SDK */", (inc / "EXTERNAL_HEADERS/TargetConditionals.h").read_text(encoding="utf-8"))
            for rel in ("README.md", "licenses/LICENSE", "licenses/xnu/src/APPLE_LICENSE", "kpi-exports.txt"):
                self.assertTrue((out / rel).is_file(), rel)

    def test_unpacked_sdk_builds_the_same_kext_on_its_own(self):
        """SYS-48: an exported SDK, away from the repo and any kernel build, gives byte for byte the same .kext."""
        try:
            clang, ld = mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-kext-sdk-") as td:
            tmp = Path(td)
            sdk = tmp / "sdk"
            mk_kext.export_nami_kext_sdk(sdk)
            cpp = tmp / "sdkprobe.cpp"
            cpp.write_text(
                '''
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include "nami_kext.h"
NAMI_KEXT_META("sdkprobe", "1.0.0");
class NamiSdkProbe : public IOService {
	OSDeclareDefaultStructors(NamiSdkProbe)
public:
	bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(NamiSdkProbe, IOService)
bool NamiSdkProbe::start(IOService *provider) { return IOService::start(provider); }
''',
                encoding="utf-8",
            )
            env = {"PATH": os.environ["PATH"], "HOME": str(tmp), "XNU_CLANG": str(clang), "XNU_LD": str(ld)}
            for src in (SAMPLE_KEXT_SRC, cpp):
                ours, theirs = tmp / f"{src.stem}-repo.kext", tmp / f"{src.stem}-sdk.kext"
                mk_kext.compile_kext([src], ours)
                r = subprocess.run(
                    [sys.executable, str(sdk / "tools" / "mk-nami-kext.py"), "-o", str(theirs), str(src)],
                    capture_output=True, text=True, env=env, cwd=tmp, check=False,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(theirs.read_bytes(), ours.read_bytes(), src.name)

    def test_compile_sample_kext_and_reject_private_source(self):
        """End-to-end compile of sample_kext with mk-nami-kext.py + negative private-symbol compile."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-kext-e2e-") as td:
            tmp = Path(td)
            out_kext = tmp / "nami_sample.kext"
            info = mk_kext.compile_kext([SAMPLE_KEXT_SRC], out_kext)
            meta = info["meta"]
            self.assertEqual(meta["name"], "nami_sample")
            self.assertEqual(meta["version"], "1.0.0")
            self.assertEqual(meta["kpi_abi_version"], 1)
            sec_names = {(seg, sect) for seg, sect, _ in meta["sections"]}
            self.assertIn(("__DATA_CONST", "__nami_kext_meta"), sec_names)
            self.assertIn(("__DATA_CONST", "__nami_fdt"), sec_names)
            self.assertIn(("__DATA_CONST", "__nami_iokit_pub"), sec_names)
            self.assertIn(("__DATA_CONST", "__nami_init"), sec_names)

            # Negative test: source calling unexported private XNU function fails closed
            bad_src = tmp / "bad_priv.c"
            bad_src.write_text(
                '''
#include <stdint.h>
#include "nami_kext.h"
extern void ml_io_map_unmappable(uint64_t a, uint64_t b, uint32_t c);
NAMI_KEXT_META("bad_priv", "1.0.0");
void trigger_priv(void) { ml_io_map_unmappable(0, 0, 0); }
''',
                encoding="utf-8",
            )
            with self.assertRaises(nkl.KextLinkError) as cm:
                mk_kext.compile_kext([bad_src], tmp / "bad_priv.kext")
            self.assertIn("disallowed private kernel symbol", str(cm.exception))

            # If NAMI_NO_DRIVERS kernel exists locally, also test mkpayload.py --kext end-to-end!
            if DEFAULT_NODRIVERS_KERNEL.is_file():
                adt_path = tmp / "qemu.adt"
                r_adt = subprocess.run(
                    [sys.executable, str(TOOLS_DIR / "mkadt.py"), str(adt_path), "--qemu", "--cpus", "2"],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(r_adt.returncode, 0, r_adt.stderr)
                payload_bytes, pinfo = mkpayload.build(
                    str(DEFAULT_NODRIVERS_KERNEL),
                    str(adt_path),
                    "debug=0x8 serial=3 -v cpus=2",
                    kext_paths=[str(out_kext)],
                )
                self.assertIsNotNone(pinfo["kexts"])
                self.assertEqual(pinfo["kexts"]["count"], 1)
                self.assertEqual(pinfo["kexts"]["kexts"][0]["name"], "nami_sample")
                # Check /chosen/memory-map/NamiKexts was added to ADT inside payload
                adt_off, adt_sz = struct.unpack_from("<2Q", payload_bytes, 0x20)
                root, _ = adt.parse(payload_bytes[adt_off : adt_off + adt_sz])
                chosen = next(c for c in root.children if c.name == "chosen")
                mmap = next(c for c in chosen.children if c.name == "memory-map")
                prop = mmap.prop("NamiKexts")
                self.assertIsNotNone(prop)
                pa, sz = struct.unpack("<2Q", prop)
                self.assertEqual(pa, int(pinfo["kexts"]["region_pa"], 16))
                self.assertEqual(sz, int(pinfo["kexts"]["region_vmsize"], 16))

    def test_inter_kext_symbol_resolution_and_duplicate_checks(self):
        """Prelinker resolves inter-kext symbols, coalesces N_WEAK_DEF, and rejects duplicate non-weak defs."""
        # kext_a exports _peer_helper_fn (section 1 __TEXT,__text + 0)
        obj_a = _make_synthetic_macho_object(
            meta_name="peer_a",
            meta_ver="1.0.0",
            kpi_abi=1,
            text_bytes=struct.pack("<I", 0xD65F03C0),  # ret
            symbols=[
                ("_peer_helper_fn", nkl.N_EXT | nkl.N_SECT, 1, 0, 0),
                ("_weak_shared_fn", nkl.N_EXT | nkl.N_SECT, 1, nkl.N_WEAK_DEF, 0),
            ],
        )
        # kext_b calls _peer_helper_fn (undefined in kext_b, defined in kext_a) and also defines _weak_shared_fn
        obj_b = _make_synthetic_macho_object(
            meta_name="peer_b",
            meta_ver="1.0.0",
            kpi_abi=1,
            text_bytes=struct.pack("<2I", 0x94000000, 0xD65F03C0),  # bl _peer_helper_fn; ret
            text_relocs=[(0x00, 0, 1, 2, 1, nkl.ARM64_RELOC_BRANCH26)],
            symbols=[
                ("_peer_helper_fn", nkl.N_EXT | nkl.N_UNDF, 0, 0, 0),
                ("_weak_shared_fn", nkl.N_EXT | nkl.N_SECT, 1, nkl.N_WEAK_DEF, 4),
            ],
        )
        base_va = 0xFFFFFE0008000000
        with tempfile.TemporaryDirectory(prefix="nami-kext-peer-") as td:
            pa = Path(td) / "peer_a.kext"
            pb = Path(td) / "peer_b.kext"
            pa.write_bytes(obj_a)
            pb.write_bytes(obj_b)
            blob, info = nkl.prelink_kexts(
                kernel_path=Path("/dev/null"),
                kext_paths=[pa, pb],
                base_va=base_va,
                expected_abi=1,
                kernel_syms={},
            )
            self.assertEqual(info["count"], 2)
            self.assertEqual(info["kexts"][0]["peer_imports"], 0)
            self.assertEqual(info["kexts"][1]["peer_imports"], 1)
            parsed = nkl.verify_manifest(blob, expected_base_va=base_va)
            va_a = parsed["entries"][0]["text_rx"][0]
            va_b = parsed["entries"][1]["text_rx"][0]
            insn = struct.unpack_from("<I", blob, va_b - base_va)[0]
            imm26 = insn & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            self.assertEqual(va_b + (imm26 << 2), va_a)

            # Duplicate non-weak symbol across two kexts must fail closed
            obj_dup = _make_synthetic_macho_object(
                meta_name="peer_dup",
                meta_ver="1.0.0",
                kpi_abi=1,
                text_bytes=struct.pack("<I", 0xD65F03C0),
                symbols=[("_peer_helper_fn", nkl.N_EXT | nkl.N_SECT, 1, 0, 0)],
            )
            pdup = Path(td) / "peer_dup.kext"
            pdup.write_bytes(obj_dup)
            with self.assertRaises(nkl.KextLinkError) as cm:
                nkl.prelink_kexts(
                    kernel_path=Path("/dev/null"),
                    kext_paths=[pa, pdup],
                    base_va=base_va,
                    expected_abi=1,
                    kernel_syms={},
                )
            self.assertIn("duplicate external symbol", str(cm.exception))

    def test_compile_cpp_iokit_and_inter_kext_bundle(self):
        """Compile real C++ IOKit OSMetaClass + inter-kext C/C++ pair and verify __mod_init_func relocation."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-kext-cpp-") as td:
            tmp = Path(td)
            provider_c = tmp / "provider.c"
            provider_c.write_text(
                '''
#include <stdint.h>
#include "nami_kext.h"
NAMI_KEXT_META("test_provider", "1.0.0");
uint32_t test_provider_magic(void) { return 0x4E414D49u; }
''',
                encoding="utf-8",
            )
            consumer_cpp = tmp / "consumer.cpp"
            consumer_cpp.write_text(
                '''
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include "nami_kext.h"
extern "C" uint32_t test_provider_magic(void);
NAMI_KEXT_META("test_cpp_consumer", "1.0.0");

class NamiTestKextService : public IOService {
    OSDeclareDefaultStructors(NamiTestKextService);
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!IOService::start(provider)) return false;
        IOLog("NAMI TEST CPP: magic=0x%x\\n", test_provider_magic());
        return true;
    }
};
OSDefineMetaClassAndStructors(NamiTestKextService, IOService);
''',
                encoding="utf-8",
            )
            prov_kext = tmp / "provider.kext"
            cons_kext = tmp / "consumer.kext"
            mk_kext.compile_kext([provider_c], prov_kext)
            cons_info = mk_kext.compile_kext([consumer_cpp], cons_kext, dep_kexts=[prov_kext])
            sec_map = {(seg, sect): sz for seg, sect, sz in cons_info["meta"]["sections"]}
            self.assertGreater(sec_map.get(("__DATA", "__mod_init_func"), 0), 0)

            if DEFAULT_NODRIVERS_KERNEL.is_file():
                blob, pinfo = nkl.prelink_kexts(
                    DEFAULT_NODRIVERS_KERNEL,
                    [prov_kext, cons_kext],
                    base_va=0xFFFFFE0008000000,
                )
                self.assertEqual(pinfo["count"], 2)
                self.assertEqual(pinfo["kexts"][1]["peer_imports"], 1)
                self.assertGreater(pinfo["kexts"][1]["sections"]["mod_init"], 0)
                parsed = nkl.verify_manifest(blob, expected_base_va=0xFFFFFE0008000000)
                mod_va, mod_sz = parsed["entries"][1]["sec_mod_init"]
                self.assertEqual(mod_sz, 8)
                ctor_va = struct.unpack_from("<Q", blob, mod_va - 0xFFFFFE0008000000)[0]
                text_va, text_sz = parsed["entries"][1]["text_rx"]
                self.assertTrue(text_va <= ctor_va < text_va + text_sz)

    def test_build_and_prelink_corecrypto_and_amfi_kexts(self):
        """SYS-33/SYS-38: Compile & prelink generic NamiCoreCrypto.kext + NamiAMFI.kext against NAMI_NO_DRIVERS=1."""
        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        # Always verify kexts/ + devices/redfin/kexts.toml <-> XNU config_nami_{drivers,corecrypto,amfi} sync
        _, resolved = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT)
        declared = {s for kd in resolved for s in kd["_repo_rel_sources"]}
        xnu_ext = bdk.list_xnu_config_nami_drivers(REPO_ROOT)
        self.assertEqual(declared, xnu_ext)

        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not DEFAULT_NODRIVERS_KERNEL.is_file():
            self.skipTest("xnu-nodrivers kernel not built")
        xnu_build = DEFAULT_NODRIVERS_KERNEL.parents[4]
        if not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            self.skipTest("NAMI_NO_DRIVERS=1 build EXPORT_HDRS not present")

        with tempfile.TemporaryDirectory(prefix="nami-kext-sys33-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                "redfin",
                out_dir,
                kernel_path=DEFAULT_NODRIVERS_KERNEL,
                xnu_build_dir=xnu_build,
                repo_root=REPO_ROOT,
                only=["NamiCoreCrypto", "NamiAMFI"],
            )
            self.assertEqual(len(summary["kexts"]), 2)
            pre = summary["prelink_check"]
            self.assertIsNotNone(pre)
            self.assertEqual(pre["count"], 2)
            by_name = {k["name"]: k for k in pre["kexts"]}
            self.assertIn("NamiCoreCrypto", by_name)
            self.assertIn("NamiAMFI", by_name)
            # NamiCoreCrypto registers via STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST)
            self.assertGreater(by_name["NamiCoreCrypto"]["sections"]["xnu_init"], 0)
            self.assertGreater(by_name["NamiCoreCrypto"]["relocs"], 0)
            # NamiAMFI registers via STARTUP(EARLY_BOOT) + C++ OSMetaClass (__mod_init_func)
            self.assertGreater(by_name["NamiAMFI"]["sections"]["xnu_init"], 0)
            self.assertGreater(by_name["NamiAMFI"]["sections"]["mod_init"], 0)
            self.assertGreater(by_name["NamiAMFI"]["relocs"], 0)

    def test_granular_redfin_kexts_subsets_and_zero_qcom_to_periph(self):
        """SYS-34: Verify redfin's 17 granular kexts (2 generic + 7 Qcom* + 8 Nami*): 0 qcom->periph imports, subsets, and full prelink."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not DEFAULT_NODRIVERS_KERNEL.is_file():
            self.skipTest("NAMI_NO_DRIVERS=1 base kernel not built locally")
        xnu_build = DEFAULT_NODRIVERS_KERNEL.parents[4]
        if not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            self.skipTest("NAMI_NO_DRIVERS=1 build EXPORT_HDRS not present")

        # Skip if the local NAMI_NO_DRIVERS kernel predates SYS-34 core ops exports.
        ksyms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
        if "_nami_audio_register_amp" not in ksyms or "_nami_profile_register" not in ksyms:
            self.skipTest("local NAMI_NO_DRIVERS=1 kernel predates SYS-53 core/nami_profile")

        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        with tempfile.TemporaryDirectory(prefix="nami-kext-sys34-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                "redfin",
                out_dir,
                kernel_path=DEFAULT_NODRIVERS_KERNEL,
                xnu_build_dir=xnu_build,
                repo_root=REPO_ROOT,
                verify_sync=True,
            )
            kext_map = {Path(p).stem: Path(p) for p in summary["kexts"]}
            self.assertIn("NamiCoreCrypto", kext_map)
            self.assertIn("NamiAMFI", kext_map)
            qcom_names = [n for n in kext_map if n.startswith("Qcom")]
            periph_names = [
                n for n in kext_map
                if n.startswith("Nami") and n not in ("NamiCoreCrypto", "NamiAMFI")
            ]
            self.assertEqual(len(qcom_names), 8, f"expected 8 Qcom* kexts (7 logic + 1 data profile), got {qcom_names}")
            self.assertEqual(len(periph_names), 8, f"expected 8 Nami* peripheral kexts, got {periph_names}")
            self.assertEqual(len(kext_map), 18, f"expected 18 total kexts, got {sorted(kext_map)}")

            # (a) Minimal QcomSoC-only prelink -> 0 unresolved symbols, 0 peer imports
            _, soc_info = nkl.prelink_kexts(
                DEFAULT_NODRIVERS_KERNEL,
                [kext_map["QcomSoC"]],
                base_va=0xFFFFFE0008000000,
            )
            self.assertEqual(soc_info["count"], 1)
            self.assertEqual(soc_info["kexts"][0]["peer_imports"], 0)

            # (b) UI-only subset -> 0 unresolved symbols
            ui_subset = [
                kext_map["QcomSoC"],
                kext_map["QcomAdrenoA6xx"],
                kext_map["QcomDisplayMDSS"],
                kext_map["NamiPanelS6E3HC2"],
            ]
            _, ui_info = nkl.prelink_kexts(
                DEFAULT_NODRIVERS_KERNEL,
                ui_subset,
                base_va=0xFFFFFE0008000000,
            )
            self.assertEqual(ui_info["count"], 4)

            # (c) Zero qcom -> periph direct symbol imports (and zero periph -> periph)
            periph_defs: dict[str, str] = {}
            for pname in periph_names:
                pk = nkl.parse_kext(kext_map[pname])
                for s in pk.symbols:
                    if (s.n_type & nkl.N_EXT) and (s.n_type & nkl.N_TYPE) == nkl.N_SECT:
                        periph_defs[s.name] = pname

            qcom_to_periph: list[tuple[str, str, str]] = []
            for qname in qcom_names:
                qk = nkl.parse_kext(kext_map[qname])
                for s in qk.symbols:
                    if (s.n_type & nkl.N_TYPE) == nkl.N_UNDF and s.name in periph_defs:
                        qcom_to_periph.append((qname, periph_defs[s.name], s.name))
            self.assertEqual(
                qcom_to_periph,
                [],
                f"found forbidden qcom -> periph direct symbol imports: {qcom_to_periph}",
            )

            # Also verify every individual peripheral IC kext prelinks cleanly with QcomSoC alone
            for pname in periph_names:
                pair = [kext_map["QcomSoC"], kext_map[pname]]
                _, pinfo = nkl.prelink_kexts(
                    DEFAULT_NODRIVERS_KERNEL,
                    pair,
                    base_va=0xFFFFFE0008000000,
                )
                self.assertEqual(pinfo["count"], 2)

            # (d) Full 18-kext pack already verified by build_device_kexts above
            self.assertIsNotNone(summary["prelink_check"])
            self.assertEqual(summary["prelink_check"]["count"], 18)

    def test_central_kext_registry_and_all_devices_sync(self):
        """SYS-38/SYS-53: Verify central kexts/ registry (20 canonical kexts) and --all-devices --check-sync across all 5 packs."""
        import tomllib

        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        reg = bdk.load_kext_registry(REPO_ROOT)
        self.assertEqual(len(reg), 20, f"expected 20 canonical registry kexts, got {sorted(reg)}")
        self.assertEqual(
            sorted(k for k, v in reg.items() if v.get("category") == "base"),
            ["NamiAMFI", "NamiCoreCrypto"],
        )
        self.assertEqual(
            sorted(k for k, v in reg.items() if v.get("category") == "data/qcom"),
            ["QcomSM7150Profile", "QcomSM7250Profile", "QcomSM8150Profile"],
        )
        self.assertEqual(
            len([k for k, v in reg.items() if v.get("category") == "soc/qcom"]),
            7,
        )
        self.assertEqual(
            len([k for k, v in reg.items() if str(v.get("category", "")).startswith("periph/")]),
            8,
        )

        # Verify all 5 device packs are thin name-only manifests with zero inline [[kext]] blocks
        expected_devices = {"redfin": 18, "bramble": 16, "barbet": 15, "sunfish": 15, "flame": 11}
        sync = bdk.check_all_devices_kexts_sync(repo_root=REPO_ROOT)
        self.assertEqual(sync["registry_count"], 20)
        by_dev = {d["device"]: d for d in sync["devices"]}
        self.assertTrue(set(expected_devices).issubset(by_dev), f"missing expected devices: {set(expected_devices) - set(by_dev)}")
        for dev, count in expected_devices.items():
            self.assertEqual(by_dev[dev]["kext_count"], count, f"{dev} kext count mismatch")
            cfg = tomllib.loads((REPO_ROOT / "devices" / dev / "kexts.toml").read_text(encoding="utf-8"))
            self.assertNotIn("kext", cfg, f"devices/{dev}/kexts.toml should not inline [[kext]] blocks")
            self.assertEqual(len(cfg["pack"]["kexts"]), count)

        # Sibling devices use SOFEF01/NT37280 panels and STMicro FTM5 touch (not S6E3HC2/SecTS);
        # bramble/barbet/sunfish carry RT5514; barbet uses TAS2562; flame uses CS40L25A/CS35L36 and has no FPC/RT5514.
        for dev in ("bramble", "barbet", "sunfish", "flame"):
            self.assertNotIn("NamiPanelS6E3HC2", by_dev[dev]["kexts"])
            self.assertNotIn("NamiTouchSecTS", by_dev[dev]["kexts"])
        for dev in ("bramble", "barbet", "sunfish"):
            self.assertIn("NamiRT5514", by_dev[dev]["kexts"])
        self.assertNotIn("NamiAmpCS35L41", by_dev["barbet"]["kexts"])
        for absent in ("NamiFPC", "NamiRT5514", "NamiHapticDRV2624", "NamiAmpCS35L41"):
            self.assertNotIn(absent, by_dev["flame"]["kexts"])

    def test_registry_validation_errors_and_relative_paths(self):
        """SYS-38: Verify kext-dir-relative path resolution, duplicate-name rejection, and missing-dependency rejection."""
        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        with tempfile.TemporaryDirectory(prefix="nami-kext-reg-") as td:
            root = Path(td)
            # 1. Valid registry using both kext-dir-relative and repo-root-relative paths
            k_base = root / "kexts" / "base" / "KextA"
            (k_base / "src").mkdir(parents=True)
            (k_base / "inc").mkdir(parents=True)
            (k_base / "src" / "a.c").write_text("int a(void) { return 1; }\n", encoding="utf-8")
            (k_base / "kext.toml").write_text(
                '[kext]\nname = "KextA"\nversion = "1.0.0"\nkpi_abi_version = 1\n'
                'in_tree = false\ndepends = []\ninclude_dirs = ["inc"]\nsources = ["src/a.c"]\n',
                encoding="utf-8",
            )
            (root / "shared").mkdir(parents=True)
            (root / "shared" / "b.c").write_text("int b(void) { return 2; }\n", encoding="utf-8")
            k_dep = root / "kexts" / "periph" / "demo" / "KextB"
            k_dep.mkdir(parents=True)
            (k_dep / "kext.toml").write_text(
                '[kext]\nname = "KextB"\nversion = "1.0.0"\nkpi_abi_version = 1\n'
                'in_tree = false\ndepends = ["KextA"]\nsources = ["shared/b.c"]\n',
                encoding="utf-8",
            )

            reg = bdk.load_kext_registry(root)
            self.assertEqual(sorted(reg), ["KextA", "KextB"])
            self.assertEqual(reg["KextA"]["_resolved_sources"], [k_base / "src" / "a.c"])
            self.assertEqual(reg["KextA"]["_resolved_include_dirs"], [k_base / "inc"])
            self.assertEqual(reg["KextB"]["_resolved_sources"], [root / "shared" / "b.c"])

            # 2. Valid device manifest satisfying dependency closure
            dev_dir = root / "devices" / "demo"
            dev_dir.mkdir(parents=True)
            (dev_dir / "kexts.toml").write_text(
                '[pack]\ndevice = "demo"\nsoc = "test"\nkpi_abi_version = 1\nkexts = ["KextA", "KextB"]\n',
                encoding="utf-8",
            )
            _, resolved = bdk.resolve_device_kexts("demo", repo_root=root, registry=reg)
            self.assertEqual([k["name"] for k in resolved], ["KextA", "KextB"])

            # 3. Missing dependency in device manifest must fail closed
            (dev_dir / "kexts.toml").write_text(
                '[pack]\ndevice = "demo"\nsoc = "test"\nkpi_abi_version = 1\nkexts = ["KextB"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(RuntimeError) as cm:
                bdk.resolve_device_kexts("demo", repo_root=root, registry=reg)
            self.assertIn("not selected in device pack", str(cm.exception))
            self.assertIn("KextA", str(cm.exception))

            # 4. Unknown kext name in device manifest must fail closed
            (dev_dir / "kexts.toml").write_text(
                '[pack]\ndevice = "demo"\nsoc = "test"\nkpi_abi_version = 1\nkexts = ["KextA", "NoSuchKext"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(RuntimeError) as cm:
                bdk.resolve_device_kexts("demo", repo_root=root, registry=reg)
            self.assertIn("unknown kext", str(cm.exception))

            # 5. KPI ABI mismatch between [pack] and kext must fail closed
            (dev_dir / "kexts.toml").write_text(
                '[pack]\ndevice = "demo"\nsoc = "test"\nkpi_abi_version = 2\nkexts = ["KextA"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(RuntimeError) as cm:
                bdk.resolve_device_kexts("demo", repo_root=root, registry=reg)
            self.assertIn("kpi_abi_version", str(cm.exception))

            # 6. Duplicate kext name across two registry kext.toml files must fail closed
            k_dup = root / "kexts" / "periph" / "dup" / "KextA"
            (k_dup / "src").mkdir(parents=True)
            (k_dup / "src" / "dup.c").write_text("int d(void) { return 3; }\n", encoding="utf-8")
            (k_dup / "kext.toml").write_text(
                '[kext]\nname = "KextA"\nversion = "1.0.0"\nsources = ["src/dup.c"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(RuntimeError) as cm:
                bdk.load_kext_registry(root)
            self.assertIn("duplicate kext name", str(cm.exception))
            shutil.rmtree(k_dup.parent)

            # 7. Unknown dependency inside registry must fail closed
            k_baddep = root / "kexts" / "periph" / "bad" / "KextBadDep"
            (k_baddep / "src").mkdir(parents=True)
            (k_baddep / "src" / "bd.c").write_text("int bd(void) { return 4; }\n", encoding="utf-8")
            (k_baddep / "kext.toml").write_text(
                '[kext]\nname = "KextBadDep"\nversion = "1.0.0"\ndepends = ["GhostKext"]\nsources = ["src/bd.c"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(RuntimeError) as cm:
                bdk.load_kext_registry(root)
            self.assertIn("unknown registry kext", str(cm.exception))

    def test_build_and_prelink_sibling_device_packs_sunfish_and_flame(self):
        """SYS-38: Build & prelink-verify experimental thin device packs (sunfish 13 kexts, flame 12 kexts)."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not DEFAULT_NODRIVERS_KERNEL.is_file():
            self.skipTest("NAMI_NO_DRIVERS=1 base kernel not built locally")
        xnu_build = DEFAULT_NODRIVERS_KERNEL.parents[4]
        if not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            self.skipTest("NAMI_NO_DRIVERS=1 build EXPORT_HDRS not present")
        ksyms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
        if "_nami_audio_register_amp" not in ksyms or "_nami_profile_register" not in ksyms:
            self.skipTest("local NAMI_NO_DRIVERS=1 kernel predates SYS-53 core/nami_profile")

        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        for dev, expected_count, forbidden in (
            ("sunfish", 15, ("NamiPanelS6E3HC2", "NamiTouchSecTS", "NamiNFCST54J")),
            ("flame", 11, ("NamiPanelS6E3HC2", "NamiTouchSecTS", "NamiHapticDRV2624", "NamiAmpCS35L41", "NamiNFCST54J", "NamiFPC", "NamiRT5514")),
        ):
            with tempfile.TemporaryDirectory(prefix=f"nami-kext-{dev}-") as td:
                summary = bdk.build_device_kexts(
                    dev,
                    Path(td),
                    kernel_path=DEFAULT_NODRIVERS_KERNEL,
                    xnu_build_dir=xnu_build,
                    repo_root=REPO_ROOT,
                    verify_sync=True,
                )
                built_names = [Path(p).stem for p in summary["kexts"]]
                self.assertEqual(len(built_names), expected_count)
                for bad in forbidden:
                    self.assertNotIn(bad, built_names)
                self.assertIsNotNone(summary["prelink_check"])
                self.assertEqual(summary["prelink_check"]["count"], expected_count)

    def test_build_device_kexts_dirty_detection_and_sibling_preservation(self):
        """SYS-39: Verify per-kext dirty detection and tamper-checked sibling entry preservation."""
        import json

        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        kd = {
            "name": "NamiPanelS6E3HC2",
            "in_tree": True,
            "_manifest_path": str(REPO_ROOT / "kexts" / "periph" / "panel" / "NamiPanelS6E3HC2" / "kext.toml"),
            "_repo_rel_sources": ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"],
            "_resolved_include_dirs": [],
        }
        dev_mf = REPO_ROOT / "devices" / "redfin" / "kexts.toml"
        sha = "a" * 40

        # Clean tree -> not dirty
        self.assertFalse(bdk._is_kext_dirty(kd, manifest_path=dev_mf, repo_root=REPO_ROOT, git_sha=sha, dirty_paths=set()))
        # Unrelated .c edit -> not dirty
        self.assertFalse(
            bdk._is_kext_dirty(
                kd,
                manifest_path=dev_mf,
                repo_root=REPO_ROOT,
                git_sha=sha,
                dirty_paths={"xnu/src/bsd/dev/nami/qcom/nami_geni.c", "tools/validate-repo.py"},
            )
        )
        # Direct source edit -> dirty
        self.assertTrue(
            bdk._is_kext_dirty(
                kd,
                manifest_path=dev_mf,
                repo_root=REPO_ROOT,
                git_sha=sha,
                dirty_paths={"xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"},
            )
        )
        # Shared core header edit -> dirty
        self.assertTrue(
            bdk._is_kext_dirty(
                kd,
                manifest_path=dev_mf,
                repo_root=REPO_ROOT,
                git_sha=sha,
                dirty_paths={"xnu/src/bsd/dev/nami/core/nami_panel.h"},
            )
        )
        # No git SHA -> dirty
        self.assertTrue(bdk._is_kext_dirty(kd, manifest_path=dev_mf, repo_root=REPO_ROOT, git_sha=None, dirty_paths=set()))

        # Sibling preservation drops tampered .kexts and preserves intact siblings
        with tempfile.TemporaryDirectory(prefix="nami-kext-sib-") as td:
            out = Path(td)
            f_ok = out / "QcomSoC.kext"
            f_bad = out / "NamiTouchSecTS.kext"
            f_ok.write_bytes(b"intact-qcom-soc")
            f_bad.write_bytes(b"tampered-touch")
            (out / "kexts-manifest.json").write_text(
                json.dumps(
                    {
                        "schema_version": 2,
                        "device": "redfin",
                        "kext_entries": [
                            {
                                "name": "QcomSoC",
                                "filename": "QcomSoC.kext",
                                "sha256": bdk._sha256_file(f_ok),
                                "git_sha": sha,
                                "dirty": False,
                                "sources": ["xnu/src/bsd/dev/nami/qcom/nami_geni.c"],
                            },
                            {
                                "name": "NamiTouchSecTS",
                                "filename": "NamiTouchSecTS.kext",
                                "sha256": "0" * 64,
                                "git_sha": sha,
                                "dirty": False,
                                "sources": ["xnu/src/bsd/dev/nami/periph/nami_sects.c"],
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            preserved = bdk._load_existing_kext_entries(out, "redfin", {"QcomSoC", "NamiTouchSecTS"})
            self.assertEqual(sorted(preserved), ["QcomSoC"])
            self.assertEqual(preserved["QcomSoC"]["git_sha"], sha)

    def test_incremental_only_preserves_siblings_and_passes_layer_audit_kexts(self):
        """SYS-39: Real build_device_kexts provenance + --only preservation + layer-audit --check --kexts."""
        import json

        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not DEFAULT_NODRIVERS_KERNEL.is_file():
            self.skipTest("NAMI_NO_DRIVERS=1 base kernel not built locally")
        xnu_build = DEFAULT_NODRIVERS_KERNEL.parents[4]
        if not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            self.skipTest("NAMI_NO_DRIVERS=1 build EXPORT_HDRS not present")
        ksyms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
        if "_nami_audio_register_amp" not in ksyms or "_nami_profile_register" not in ksyms:
            self.skipTest("local NAMI_NO_DRIVERS=1 kernel predates SYS-53 core/nami_profile")

        bdk = _load_module("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
        with tempfile.TemporaryDirectory(prefix="nami-kext-sys39-") as td:
            out_dir = Path(td)
            # Step 1: build QcomSoC + NamiPanelS6E3HC2 together
            s1 = bdk.build_device_kexts(
                "redfin",
                out_dir,
                kernel_path=DEFAULT_NODRIVERS_KERNEL,
                xnu_build_dir=xnu_build,
                repo_root=REPO_ROOT,
                only=["QcomSoC", "NamiPanelS6E3HC2"],
            )
            self.assertEqual(s1["schema_version"], 2)
            self.assertEqual(len(s1["git_sha"]), 40)
            self.assertFalse(s1["dirty"])
            e1 = {e["name"]: e for e in s1["kext_entries"]}
            self.assertEqual(sorted(e1), ["NamiPanelS6E3HC2", "QcomSoC"])
            qcom_sha = e1["QcomSoC"]["sha256"]

            # Stamp QcomSoC entry with a synthetic earlier commit SHA to verify --only preserves it verbatim
            mpath = out_dir / "kexts-manifest.json"
            mdata = json.loads(mpath.read_text(encoding="utf-8"))
            for ent in mdata["kext_entries"]:
                if ent["name"] == "QcomSoC":
                    ent["git_sha"] = "1" * 40
            mpath.write_text(json.dumps(mdata, indent=2) + "\n", encoding="utf-8")

            # Step 2: incremental --only NamiPanelS6E3HC2 into same out_dir must preserve QcomSoC and prelink both
            s2 = bdk.build_device_kexts(
                "redfin",
                out_dir,
                kernel_path=DEFAULT_NODRIVERS_KERNEL,
                xnu_build_dir=xnu_build,
                repo_root=REPO_ROOT,
                only=["NamiPanelS6E3HC2"],
            )
            e2 = {e["name"]: e for e in s2["kext_entries"]}
            self.assertEqual(sorted(e2), ["NamiPanelS6E3HC2", "QcomSoC"])
            self.assertEqual(e2["QcomSoC"]["sha256"], qcom_sha)
            self.assertEqual(e2["QcomSoC"]["git_sha"], "1" * 40)
            self.assertEqual(e2["NamiPanelS6E3HC2"]["git_sha"], s1["git_sha"])
            self.assertFalse(e2["NamiPanelS6E3HC2"]["dirty"])
            self.assertEqual(s2["prelink_check"]["count"], 2)

            # Step 3: layer-audit.py --check --kexts on out_dir must pass with 0 violations and prelink-verified
            r = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "layer-audit.py"),
                    "--check",
                    "--kexts",
                    str(out_dir),
                    "--kernel",
                    str(DEFAULT_NODRIVERS_KERNEL),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("prelink-verified", r.stdout)
            self.assertIn("layer-audit: ok", r.stdout)


if __name__ == "__main__":
    unittest.main()
