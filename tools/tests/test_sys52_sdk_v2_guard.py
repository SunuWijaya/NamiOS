#!/usr/bin/env python3
"""SYS-52 CI & local guard:
  1. tools/layer-audit.allow has 0 remaining entries.
  2. All device packs emit expected /chosen/nami-board/ab-backend ("qcom_gpt" vs "none").
  3. Zero deprecated v1 KPI symbol uses across all 18 in-tree redfin kexts & 20 registry kexts.
  4. Standalone !in_tree peripheral kext (nami_bus + nami_kpi + nami_profile) compiles cleanly
     against an exported nami-kext-sdk with -DNAMI_KPI_ABI_V1_COMPAT=0 and zero QcomSoC
     dependency, while deprecated v1 calls fail closed under -DNAMI_KPI_ABI_V1_COMPAT=0.
  5. When the local XNU cross-toolchain + xnu-sdk + NAMI_NO_DRIVERS=1 kernel are present,
     also cross-compiles & prelinks the standalone !in_tree peripheral kext from the exported
     SDK and compiles all 18 redfin kexts with -DNAMI_KPI_ABI_V1_COMPAT=0 (0 deprecated imports).
"""
from __future__ import annotations

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
SAMPLE_PERIPH_SRC = TOOLS_DIR / "tests" / "sample_kext" / "nami_sample_periph_kext.c"
SAMPLE_PROFILE_SRC = TOOLS_DIR / "tests" / "sample_kext" / "nami_sample_profile_kext.c"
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


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_mod("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")
bdk = _load_mod("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
layer_audit = _load_mod("layer_audit", TOOLS_DIR / "layer-audit.py")
mkadt = _load_mod("mkadt", TOOLS_DIR / "mkadt.py")


def _extract_deprecated_c_identifiers() -> set[str]:
    """Convert deprecated Mach-O symbol names from layer-audit into C/C++ source identifiers."""
    out: set[str] = set()
    for sym in layer_audit.deprecated_v1_symbols(str(REPO_ROOT)):
        if sym.startswith("__ZN"):
            # C++ member symbol like __ZN11NamiSurface13kernelAddressEv -> skip generic method name
            continue
        if sym.startswith("__Z"):
            # Itanium C++ free function __Z<len><name>...
            m = re.match(r"^__Z(\d+)(.+)$", sym)
            if m:
                n = int(m.group(1))
                out.add(m.group(2)[:n])
            continue
        if sym.startswith("_"):
            out.add(sym[1:])
        else:
            out.add(sym)
    return out


def _write_minimal_xnu_header_stubs(xnu_sdk: Path) -> None:
    """Create minimal synthetic Kernel.framework headers so host cc can compile !in_tree SDK kexts."""
    kfw = xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A"
    for sub in ("Headers", "PrivateHeaders"):
        for d in ("mach", "kern", "sys", "libkern"):
            (kfw / sub / d).mkdir(parents=True, exist_ok=True)

    hdrs = kfw / "Headers"
    (hdrs / "mach" / "boolean.h").write_text(
        "#pragma once\ntypedef int boolean_t;\n", encoding="utf-8"
    )
    (hdrs / "mach" / "kern_return.h").write_text(
        "#pragma once\ntypedef int kern_return_t;\n#define KERN_SUCCESS 0\n", encoding="utf-8"
    )
    (hdrs / "mach" / "mach_types.h").write_text(
        "#pragma once\ntypedef struct task *task_t;\n", encoding="utf-8"
    )
    (hdrs / "mach" / "vm_types.h").write_text(
        "#pragma once\n#include <stdint.h>\ntypedef uintptr_t vm_offset_t;\ntypedef size_t vm_size_t;\n"
        "typedef uint64_t addr64_t;\ntypedef int integer_t;\n",
        encoding="utf-8",
    )
    (hdrs / "kern" / "thread.h").write_text(
        "#pragma once\n#include <mach/vm_types.h>\ntypedef struct thread *thread_t;\n"
        "typedef int wait_result_t;\ntypedef void (*thread_continue_t)(void *, wait_result_t);\n",
        encoding="utf-8",
    )
    (hdrs / "kern" / "waitq.h").write_text("#pragma once\n", encoding="utf-8")
    (hdrs / "sys" / "systm.h").write_text(
        "#pragma once\nint printf(const char *fmt, ...);\n", encoding="utf-8"
    )
    (hdrs / "libkern" / "libkern.h").write_text(
        "#pragma once\n#include <stddef.h>\nint strcmp(const char *, const char *);\n",
        encoding="utf-8",
    )
    (hdrs / "libkern" / "section_keywords.h").write_text(
        "#pragma once\n"
        "#define SECURITY_READ_ONLY_LATE(type) type\n"
        "#define __PLACE_IN_SECTION(s) __attribute__((used))\n",
        encoding="utf-8",
    )
    (kfw / "PrivateHeaders" / "sys" / "stub.h").write_text("#pragma once\n", encoding="utf-8")


class TestSys52PortabilityGuards(unittest.TestCase):
    def test_layer_audit_allow_has_zero_entries(self):
        """SYS-52: tools/layer-audit.allow must remain empty (0 exceptions)."""
        allow = layer_audit.read_allow()
        self.assertEqual(allow, {}, f"layer-audit.allow still has entries: {sorted(allow)}")

    def test_ab_backend_device_packs_and_mkadt(self):
        """SYS-52: Qualcomm Pixel packs emit ab-backend=qcom_gpt; unknown & QEMU emit none."""
        for dev in ("redfin", "bramble", "barbet", "sunfish", "flame"):
            root = mkadt.build(highmem=True, device=dev)
            mkadt.apply_nami_board(root, codename=dev)
            chosen = next(c for c in root.children if c.name == "chosen")
            board = next(c for c in chosen.children if c.name == "nami-board")
            self.assertEqual(board.prop("ab-backend"), b"qcom_gpt\0", dev)

        synth = {"device": {"codename": "unknown-phone", "model": "Unknown", "soc": "generic"}}
        nb = mkadt.build_nami_board_node(synth, 1)
        self.assertEqual(nb.prop("ab-backend"), b"none\0")

        qroot = mkadt.build(qemu=True)
        qchosen = next(c for c in qroot.children if c.name == "chosen")
        qboard = next(c for c in qchosen.children if c.name == "nami-board")
        self.assertEqual(qboard.prop("ab-backend"), b"none\0")

    def test_zero_deprecated_v1_uses_across_all_18_redfin_and_registry_kexts(self):
        """SYS-52: zero deprecated v1 KPI calls in any in-tree redfin or registry kext source."""
        dep_ids = _extract_deprecated_c_identifiers()
        self.assertGreaterEqual(len(dep_ids), 30, "expected deprecated v1 symbol list to be populated")
        rx = re.compile(r"\b(" + "|".join(re.escape(s) for s in sorted(dep_ids)) + r")\b")

        _, redfin_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT)
        self.assertEqual(len(redfin_kexts), 18)

        registry = bdk.load_kext_registry(REPO_ROOT)
        hits: list[str] = []
        seen_paths: set[Path] = set()
        for kd in list(redfin_kexts) + list(registry.values()):
            for src in kd["_resolved_sources"]:
                if src in seen_paths:
                    continue
                seen_paths.add(src)
                text = layer_audit.strip_comments(src.read_text(encoding="utf-8", errors="replace"))
                text = re.sub(r'"(?:\\.|[^"\\])*"', '""', text)
                for m in rx.finditer(text):
                    hits.append(f"{kd['name']}:{src.name}:{m.group(1)}")
        self.assertEqual(hits, [], f"deprecated v1 KPI usage found in kexts: {hits}")

        # Verify generic bus-brokered peripheral kexts and pure-data profile kexts have zero QcomSoC dep
        zero_qcom_dep = (
            "NamiPanelS6E3HC2",
            "NamiTouchSecTS",
            "NamiAmpCS35L41",
            "NamiHapticDRV2624",
            "NamiNFCST54J",
            "NamiRT5514",
            "QcomSM7250Profile",
            "QcomSM7150Profile",
            "QcomSM8150Profile",
        )
        for name in zero_qcom_dep:
            self.assertIn(name, registry, f"missing expected registry kext {name}")
            self.assertEqual(registry[name]["depends"], [], f"{name} must have zero kext dependencies")

    def test_standalone_sdk_host_compile_with_v1_compat_0(self):
        """SYS-52: exported SDK compiles !in_tree peripheral + profile kexts with -DNAMI_KPI_ABI_V1_COMPAT=0."""
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")

        with tempfile.TemporaryDirectory(prefix="nami-sdk-ci-") as td:
            tmp = Path(td)
            stub_xnu = tmp / "xnu-sdk"
            _write_minimal_xnu_header_stubs(stub_xnu)
            sdk = tmp / "nami-kext-sdk"
            manifest = mk_kext.export_nami_kext_sdk(sdk, repo_root=REPO_ROOT, xnu_sdk=stub_xnu)
            self.assertEqual(manifest["kpi_abi_version"], 1)

            inc_flags = [
                "-I", str(sdk / "include" / "nami" / "core"),
                "-I", str(sdk / "include" / "pexpert"),
                "-I", str(sdk / "include" / "Kernel.framework" / "Headers"),
            ]
            # Host Linux ELF rejects Mach-O "__SEG,__sect" names in GAS; -fsyntax-only checks all headers/types/macros.
            common_flags = [
                cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-comment",
                "-DKERNEL=1", "-DARM64_BOARD_CONFIG_NAMI=1",
                "-DNAMI_KPI_ABI_V1_COMPAT=0",
                "-fsyntax-only",
                *inc_flags,
            ]

            for src in (SAMPLE_PERIPH_SRC, SAMPLE_PROFILE_SRC):
                r = subprocess.run(
                    [*common_flags, str(src)],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(r.returncode, 0, f"{src.name} failed with V1_COMPAT=0:\n{r.stderr}")

            # Negative check: calling a deprecated v1 shim MUST fail when NAMI_KPI_ABI_V1_COMPAT=0
            bad = tmp / "bad_v1.c"
            bad.write_text(
                '#include "nami_kpi.h"\n'
                'vm_offset_t probe_old(void) { return nami_kpi_io_map_wcomb(0x1000, 0x1000); }\n',
                encoding="utf-8",
            )
            r_bad = subprocess.run(
                [*common_flags, "-Werror=implicit-function-declaration", str(bad)],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(r_bad.returncode, 0, "deprecated v1 call unexpectedly compiled with V1_COMPAT=0")

    def test_real_exported_sdk_cross_compile_and_prelink_with_v1_compat_0(self):
        """Local/full CI: export real SDK, cross-compile !in_tree periph kext with V1_COMPAT=0, zero QcomSoC dep."""
        try:
            clang, ld = mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-sdk-real-") as td:
            tmp = Path(td)
            sdk = tmp / "nami-kext-sdk"
            mk_kext.export_nami_kext_sdk(sdk, repo_root=REPO_ROOT)

            env = {
                "PATH": os.environ["PATH"],
                "HOME": str(tmp),
                "XNU_CLANG": str(clang),
                "XNU_LD": str(ld),
            }
            out_kext = tmp / "NamiSamplePeriph.kext"
            r = subprocess.run(
                [
                    sys.executable,
                    str(sdk / "tools" / "mk-nami-kext.py"),
                    "-D", "NAMI_KPI_ABI_V1_COMPAT=0",
                    "-o", str(out_kext),
                    str(SAMPLE_PERIPH_SRC),
                ],
                capture_output=True, text=True, env=env, cwd=tmp, check=False,
            )
            self.assertEqual(r.returncode, 0, r.stderr or r.stdout)

            meta = nkl.read_kext_meta(out_kext)
            self.assertEqual(meta["name"], "NamiSamplePeriph")
            self.assertEqual(meta["kpi_abi_version"], 1)
            dep_syms = layer_audit.deprecated_v1_symbols(str(REPO_ROOT))
            self.assertEqual(set(meta["undef_symbols"]) & dep_syms, set())

            # Negative check with real cross-compiler: deprecated v1 call must fail under V1_COMPAT=0
            bad = tmp / "bad_v1_cross.c"
            bad.write_text(
                '#include "nami_kext.h"\n#include "nami_kpi.h"\n'
                'NAMI_KEXT_META("bad_v1", "1.0.0");\n'
                'vm_offset_t probe_old(void) { return nami_kpi_io_map_wcomb(0x1000, 0x1000); }\n',
                encoding="utf-8",
            )
            r_bad = subprocess.run(
                [
                    sys.executable,
                    str(sdk / "tools" / "mk-nami-kext.py"),
                    "-D", "NAMI_KPI_ABI_V1_COMPAT=0",
                    "--extra-cflag=-Werror=implicit-function-declaration",
                    "-o", str(tmp / "bad.kext"),
                    str(bad),
                ],
                capture_output=True, text=True, env=env, cwd=tmp, check=False,
            )
            self.assertNotEqual(r_bad.returncode, 0, "deprecated v1 call compiled with V1_COMPAT=0")

            # Standalone prelink against NAMI_NO_DRIVERS=1 kernel with ZERO --dep-kext (proves zero QcomSoC dep)
            if DEFAULT_NODRIVERS_KERNEL.is_file():
                ksyms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
                if "_nami_i2c_open_by_fdt_pa" in ksyms and "_nami_profile_find" in ksyms:
                    _, info = nkl.prelink_kexts(
                        DEFAULT_NODRIVERS_KERNEL,
                        [out_kext],
                        base_va=0xFFFFFE0008000000,
                        exports_dir=sdk / "kpi-exports.txt",
                    )
                    self.assertEqual(info["count"], 1)

    def test_all_18_redfin_kexts_compile_clean_with_v1_compat_0(self):
        """Local/full CI: compile all 18 redfin kexts with -DNAMI_KPI_ABI_V1_COMPAT=0 and verify 0 deprecated imports."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not DEFAULT_NODRIVERS_KERNEL.is_file():
            self.skipTest("NAMI_NO_DRIVERS=1 base kernel not built locally")
        xnu_build = DEFAULT_NODRIVERS_KERNEL.parents[4]
        if not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            self.skipTest("NAMI_NO_DRIVERS=1 EXPORT_HDRS not present")
        ksyms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
        if "_nami_profile_register" not in ksyms:
            self.skipTest("local NAMI_NO_DRIVERS=1 kernel predates SYS-53 core/nami_profile")

        with tempfile.TemporaryDirectory(prefix="nami-v1compat0-18-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                "redfin",
                out_dir,
                kernel_path=DEFAULT_NODRIVERS_KERNEL,
                xnu_build_dir=xnu_build,
                repo_root=REPO_ROOT,
                extra_defines=["NAMI_KPI_ABI_V1_COMPAT=0"],
                verify_sync=True,
            )
            self.assertEqual(len(summary["kexts"]), 18)
            self.assertIsNotNone(summary["prelink_check"])
            self.assertEqual(summary["prelink_check"]["count"], 18)

            audit = layer_audit.audit_kexts_dir(
                str(out_dir),
                kernel_path=str(DEFAULT_NODRIVERS_KERNEL),
                repo_root=str(REPO_ROOT),
            )
            self.assertEqual(audit["call"], set(), f"unexpected qcom->periph calls: {audit['call']}")
            self.assertEqual(audit["kpi"], set(), f"unexpected private KPI imports: {audit['kpi']}")
            self.assertEqual(audit["deprecated"], set(), f"unexpected deprecated v1 imports: {audit['deprecated']}")
            self.assertIsNone(audit["prelink_error"], audit["prelink_error"])


if __name__ == "__main__":
    unittest.main()
