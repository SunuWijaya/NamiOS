#!/usr/bin/env python3
"""Host unit & SDK integration tests for SYS-53: Generic core/nami_profile
data-kext registry and first data-profile kexts (Adreno A6xx, Qualcomm PMIC).

Covers:
  1. Direct host C compilation and execution of `core/nami_profile.c` +
     `QcomSM7250Profile`, `QcomSM7150Profile`, and `QcomSM8150Profile`:
       - Registration & idempotency
       - Descriptor NAMI_ABI_HEADER version & struct_size mismatch refusal
       - Invalid field rejection (NULL/empty domain/key, NULL data, size 0,
         abi 0, non-zero reserved, bad flags)
       - Payload data_abi_version and min_size mismatch refusal
       - Missing-profile graceful NULL (never panics)
       - Specificity & priority ordering (exact > longest prefix wildcard > "*",
         higher priority wins, latest registration breaks ties)
       - Multi-domain isolation (gpu.a6xx, pmic.qcom, cam.sensor, panel.dsi)
       - Registry full (NAMI_PROFILE_MAX_ENTRIES -> ENOSPC)
       - Enumeration (`nami_profile_list`) & sysctl formatting (`nami_profile_format_summary`)
       - Real SM7250 (A620 + PM8150/PM7250B/PM8150L), SM7150 (A618 + PM6150),
         and SM8150 (A640 + PM8150/PM8150B) data-profile lookups
  2. Standalone `!in_tree` SDK data-profile kext build (`nami_sample_profile_kext.c`)
     against exported `nami-kext-sdk` with `-DNAMI_KPI_ABI_V1_COMPAT=0`:
       - Zero QcomSoC / vendor symbol imports
       - Valid NAMI_KEXT_META (KPI ABI v1) and `__DATA_CONST,__nami_init`
       - Clean prelink check against `NAMI_NO_DRIVERS=1` kernel when present
  3. Standalone `!in_tree` compilation of `QcomSM7150Profile` and `QcomSM8150Profile`
     with `-DNAMI_KPI_ABI_V1_COMPAT=0` and zero QcomSoC dependency.
"""
from __future__ import annotations

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"
SAMPLE_PROFILE_SRC = REPO_ROOT / "tools" / "tests" / "sample_kext" / "nami_sample_profile_kext.c"
SM7250_SRC = QCOM_DIR / "nami_qcom_sm7250_profile.c"
SM7150_SRC = REPO_ROOT / "kexts" / "data" / "qcom" / "QcomSM7150Profile" / "src" / "nami_qcom_sm7150_profile.c"
SM8150_SRC = REPO_ROOT / "kexts" / "data" / "qcom" / "QcomSM8150Profile" / "src" / "nami_qcom_sm8150_profile.c"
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


mk_kext = _load_mod("mk_nami_kext_sys53", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys53", TOOLS_DIR / "nami-kext-link.py")


PROFILE_UNIT_HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"

extern void nami_qcom_sm7250_profile_init(void);
extern void nami_qcom_sm7150_profile_init(void);
extern void nami_qcom_sm8150_profile_init(void);

struct dummy_payload_v1 {
    uint32_t tag;
    uint32_t value;
};

struct dummy_payload_v2 {
    uint32_t tag;
    uint32_t value;
    uint64_t extra;
};

static void test_abi_and_validation(void) {
    nami_profile_reset_for_test();
    static const struct dummy_payload_v1 p = { .tag = 1u, .value = 42u };

    /* NULL descriptor refused */
    assert(nami_profile_register(NULL) == EINVAL);

    /* Descriptor ABI version mismatch refused */
    struct nami_profile_desc bad_ver = {
        NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION + 1u, struct nami_profile_desc),
        .domain = "cam.sensor",
        .key = "imx363",
        .owner = "TestKext",
        .priority = NAMI_PROFILE_PRIO_SOC,
        .flags = 0u,
        .data_abi_version = 1u,
        .reserved = 0u,
        .data = &p,
        .data_size = sizeof(p),
    };
    assert(nami_profile_register(&bad_ver) == EINVAL);

    /* Descriptor struct_size mismatch refused */
    struct nami_profile_desc bad_sz = {
        .abi_version = NAMI_PROFILE_DESC_ABI_VERSION,
        .struct_size = (uint32_t)(sizeof(struct nami_profile_desc) - 8u),
        .domain = "cam.sensor",
        .key = "imx363",
        .owner = "TestKext",
        .priority = NAMI_PROFILE_PRIO_SOC,
        .flags = 0u,
        .data_abi_version = 1u,
        .reserved = 0u,
        .data = &p,
        .data_size = sizeof(p),
    };
    assert(nami_profile_register(&bad_sz) == EINVAL);

    /* Invalid payload / key / domain / reserved / flags refused */
    struct nami_profile_desc base = {
        NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
        .domain = "cam.sensor",
        .key = "imx363",
        .owner = "TestKext",
        .priority = NAMI_PROFILE_PRIO_SOC,
        .flags = 0u,
        .data_abi_version = 1u,
        .reserved = 0u,
        .data = &p,
        .data_size = sizeof(p),
    };
    struct nami_profile_desc d;

    d = base; d.domain = NULL; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.domain = ""; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.key = NULL; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.key = ""; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.data = NULL; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.data_size = 0; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.data_abi_version = 0; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.reserved = 1u; assert(nami_profile_register(&d) == EINVAL);
    d = base; d.flags = 0x80u; assert(nami_profile_register(&d) == EINVAL);

    /* Nothing should have been registered */
    assert(nami_profile_list(NULL, NULL, 0) == 0);
    assert(nami_profile_find("cam.sensor", "imx363", 1u, sizeof(p)) == NULL);

    /* Valid registration succeeds and is idempotent */
    assert(nami_profile_register(&base) == 0);
    assert(nami_profile_register(&base) == 0);
    assert(nami_profile_list(NULL, NULL, 0) == 1);

    /* Payload ABI and min_size mismatch cleanly return NULL */
    assert(nami_profile_find("cam.sensor", "imx363", 2u, sizeof(p)) == NULL);
    assert(nami_profile_find("cam.sensor", "imx363", 0u, sizeof(p)) == NULL);
    assert(nami_profile_find("cam.sensor", "imx363", 1u, sizeof(p) + 1u) == NULL);
    assert(nami_profile_find("other.domain", "imx363", 1u, sizeof(p)) == NULL);
    assert(nami_profile_find("cam.sensor", "imx999", 1u, sizeof(p)) == NULL);

    /* Matching lookup returns exact pointer and metadata */
    struct nami_profile_info info;
    const struct dummy_payload_v1 *got = (const struct dummy_payload_v1 *)
        nami_profile_find_ex("cam.sensor", "imx363", 1u, sizeof(p), &info);
    assert(got == &p && got->value == 42u);
    assert(strcmp(info.domain, "cam.sensor") == 0);
    assert(strcmp(info.key, "imx363") == 0);
    assert(strcmp(info.owner, "TestKext") == 0);
    assert(info.data_abi_version == 1u && info.data_size == sizeof(p));
}

static void test_priority_wildcards_and_multidomain(void) {
    nami_profile_reset_for_test();
    static const struct dummy_payload_v1 p_wild   = { .tag = 1u, .value = 10u };
    static const struct dummy_payload_v1 p_pfx4   = { .tag = 2u, .value = 20u };
    static const struct dummy_payload_v1 p_pfx6   = { .tag = 3u, .value = 30u };
    static const struct dummy_payload_v1 p_soc    = { .tag = 4u, .value = 40u };
    static const struct dummy_payload_v1 p_board  = { .tag = 5u, .value = 50u };
    static const struct dummy_payload_v1 p_tie    = { .tag = 6u, .value = 60u };
    static const struct dummy_payload_v2 p_panel  = { .tag = 7u, .value = 90u, .extra = 0x1234ull };

    struct nami_profile_desc descs[] = {
        { NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
          "gpu.test", "*", "CatchAll", NAMI_PROFILE_PRIO_FALLBACK, NAMI_PROFILE_FLAG_WILDCARD, 1u, 0u, &p_wild, sizeof(p_wild) },
        { NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
          "gpu.test", "0x06*", "ShortPfx", NAMI_PROFILE_PRIO_SOC, NAMI_PROFILE_FLAG_WILDCARD, 1u, 0u, &p_pfx4, sizeof(p_pfx4) },
        { NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
          "gpu.test", "0x0602*", "LongPfx", NAMI_PROFILE_PRIO_SOC, NAMI_PROFILE_FLAG_WILDCARD, 1u, 0u, &p_pfx6, sizeof(p_pfx6) },
        { NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
          "gpu.test", "0x06020000", "SocExact", NAMI_PROFILE_PRIO_SOC, 0u, 1u, 0u, &p_soc, sizeof(p_soc) },
        { NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
          "panel.dsi", "0x06020000", "PanelKext", NAMI_PROFILE_PRIO_BOARD, 0u, 2u, 0u, &p_panel, sizeof(p_panel) },
    };
    for (size_t i = 0; i < sizeof(descs) / sizeof(descs[0]); i++) {
        assert(nami_profile_register(&descs[i]) == 0);
    }

    /* Exact match beats prefix & catch-all */
    assert(nami_profile_find("gpu.test", "0x06020000", 1u, sizeof(p_soc)) == &p_soc);
    /* Longest prefix wildcard beats shorter prefix */
    assert(nami_profile_find("gpu.test", "0x06020001", 1u, sizeof(p_pfx6)) == &p_pfx6);
    /* Shorter prefix beats catch-all */
    assert(nami_profile_find("gpu.test", "0x06090000", 1u, sizeof(p_pfx4)) == &p_pfx4);
    /* Unmatched key and NULL key fall back to catch-all "*" */
    assert(nami_profile_find("gpu.test", "other", 1u, sizeof(p_wild)) == &p_wild);
    assert(nami_profile_find("gpu.test", NULL, 1u, sizeof(p_wild)) == &p_wild);

    /* Board-priority override beats SoC priority on exact match */
    struct nami_profile_desc ov = {
        NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
        "gpu.test", "0x06020000", "BoardOverride", NAMI_PROFILE_PRIO_BOARD, 0u, 1u, 0u, &p_board, sizeof(p_board)
    };
    assert(nami_profile_register(&ov) == 0);
    assert(nami_profile_find("gpu.test", "0x06020000", 1u, sizeof(p_board)) == &p_board);

    /* Tie at same specificity & priority: latest registration wins */
    struct nami_profile_desc tie = {
        NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
        "gpu.test", "0x06020000", "LaterOverride", NAMI_PROFILE_PRIO_BOARD, 0u, 1u, 0u, &p_tie, sizeof(p_tie)
    };
    assert(nami_profile_register(&tie) == 0);
    assert(nami_profile_find("gpu.test", "0x06020000", 1u, sizeof(p_tie)) == &p_tie);

    /* Multi-domain isolation (same key in different domain + ABI v2) */
    assert(nami_profile_find("panel.dsi", "0x06020000", 2u, sizeof(p_panel)) == &p_panel);
    assert(nami_profile_find("panel.dsi", "0x06020000", 1u, sizeof(p_soc)) == NULL);
    assert(nami_profile_list("gpu.test", NULL, 0) == 6);
    assert(nami_profile_list("panel.dsi", NULL, 0) == 1);
    assert(nami_profile_list(NULL, NULL, 0) == 7);

    /* Summary formatting */
    char summary[512];
    size_t slen = nami_profile_format_summary(summary, sizeof(summary));
    assert(slen > 0);
    assert(strstr(summary, "gpu.test/0x06020000@v1:BoardOverride") != NULL);
    assert(strstr(summary, "panel.dsi/0x06020000@v2:PanelKext") != NULL);
}

static void test_capacity_limit(void) {
    nami_profile_reset_for_test();
    static const struct dummy_payload_v1 p = { .tag = 9u, .value = 99u };
    char keybuf[NAMI_PROFILE_MAX_ENTRIES + 2u][16];
    for (size_t i = 0; i < NAMI_PROFILE_MAX_ENTRIES; i++) {
        snprintf(keybuf[i], sizeof(keybuf[i]), "k%zu", i);
        struct nami_profile_desc d = {
            NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
            "cap.test", keybuf[i], "CapTest", NAMI_PROFILE_PRIO_SOC, 0u, 1u, 0u, &p, sizeof(p)
        };
        assert(nami_profile_register(&d) == 0);
    }
    struct nami_profile_desc extra = {
        NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
        "cap.test", "overflow", "CapTest", NAMI_PROFILE_PRIO_SOC, 0u, 1u, 0u, &p, sizeof(p)
    };
    assert(nami_profile_register(&extra) == ENOSPC);
    assert(nami_profile_list("cap.test", NULL, 0) == NAMI_PROFILE_MAX_ENTRIES);
}

static void test_qcom_data_profiles(void) {
    nami_profile_reset_for_test();

    /* Missing profile returns NULL cleanly before registration */
    assert(nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06020000",
        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile)) == NULL);
    assert(nami_qcom_pmic_profile_lookup("redfin", "sm7250", NULL) == NULL);

    /* Register all 3 Qualcomm data-profile kexts (order-independent) */
    nami_qcom_sm8150_profile_init();
    nami_qcom_sm7150_profile_init();
    nami_qcom_sm7250_profile_init();

    /* Verify Adreno 620 (SM7250 / redfin) */
    struct nami_profile_info ginfo;
    const struct nami_a6xx_profile *a620 = (const struct nami_a6xx_profile *)
        nami_profile_find_ex(NAMI_A6XX_PROFILE_DOMAIN, "0x06020000",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile), &ginfo);
    assert(a620 != NULL);
    assert(strcmp(a620->name, "Adreno 620") == 0);
    assert(strcmp(ginfo.owner, "QcomSM7250Profile") == 0);
    assert(a620->silicon_verified == true);
    assert(a620->gmem_size == 0x80000u);
    assert(a620->rsc_seq != NULL && a620->rsc_seq_count == 5u);
    assert(a620->rscc_regs != NULL && a620->rscc_reg_count == 12u);
    assert(a620->pdc_seq != NULL && a620->pdc_seq_count == 5u);
    assert(a620->hwcg_regs != NULL && a620->hwcg_count == 49u);
    assert(a620->protect_regs != NULL && a620->protect_count == 39u && a620->protect_slots == 48u);
    /* Wildcard patch revision & model-name lookup also resolve to A620 */
    assert(nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06020001",
        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile)) == a620);
    assert(nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "Adreno 620",
        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile)) == a620);

    /* Verify Adreno 618 (SM7150) & Adreno 640 (SM8150) */
    const struct nami_a6xx_profile *a618 = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06010800",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
    assert(a618 != NULL && strcmp(a618->name, "Adreno 618") == 0 && !a618->silicon_verified);
    assert(a618->gmem_size == 0x80000u && a618->hfi_version == 1u);

    const struct nami_a6xx_profile *a640 = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06040001",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
    assert(a640 != NULL && strcmp(a640->name, "Adreno 640") == 0 && !a640->silicon_verified);
    assert(a640->gmem_size == 0x100000u && a640->tcs3_cx_val == 3u);

    /* Unknown Adreno chip returns NULL cleanly */
    assert(nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06090000",
        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile)) == NULL);

    /* Verify Qualcomm PMIC profiles (PM8150 SID 0 + PM7250B SID 2 + PM8150L SID 4/5) */
    struct nami_profile_info pinfo;
    const struct nami_qcom_pmic_profile *pm7250 =
        nami_qcom_pmic_profile_lookup("redfin", "sm7250", &pinfo);
    assert(pm7250 != NULL);
    assert(strcmp(pinfo.owner, "QcomSM7250Profile") == 0);
    assert(pm7250->silicon_verified == true);
    assert(pm7250->pon_sid == 0u && pm7250->pon_base == 0x0800u);
    assert(pm7250->rtc_sid == 0u && pm7250->rtc_rw_base == 0x6000u && pm7250->rtc_rdata0_off == 0x48u);
    assert(pm7250->charger_sid == 2u && pm7250->chgr_base == 0x1000u && pm7250->usb_base == 0x1300u);
    assert(pm7250->bcl_sid == 2u && pm7250->bcl_base == 0x1d00u);
    assert(pm7250->adc_sid == 2u && pm7250->adc_base == 0x3100u && pm7250->adc_therm_ch == 0x4au);
    assert(pm7250->qg_sid == 2u && pm7250->qg_base == 0x4800u && pm7250->qg_sdam_base == 0xb100u);
    assert(pm7250->flash_sid == 5u && pm7250->flash_base == 0xd300u && pm7250->volup_sid == 4u && pm7250->volup_base == 0xc400u);

    const struct nami_qcom_pmic_profile *pm7150 =
        nami_qcom_pmic_profile_lookup("sunfish", "sm7150", NULL);
    assert(pm7150 != NULL && pm7150->pon_sid == 0u && pm7150->charger_sid == 0u && pm7150->volup_base == 0xc100u);

    const struct nami_qcom_pmic_profile *pm8150 =
        nami_qcom_pmic_profile_lookup("flame", "sm8150", NULL);
    assert(pm8150 != NULL && pm8150->pon_sid == 0u && pm8150->charger_sid == 2u && pm8150->volup_sid == 0u);

    /* Non-Qualcomm / unknown SoC returns NULL cleanly */
    assert(nami_qcom_pmic_profile_lookup("oriole", "gs101", NULL) == NULL);

    /* Board-specific PMIC override takes precedence over SoC profile */
    struct nami_qcom_pmic_profile custom_board = *pm7250;
    custom_board.name = "CustomBoardPMIC";
    custom_board.volup_base = 0xc900u;
    struct nami_profile_desc board_desc = {
        NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
        NAMI_QCOM_PMIC_PROFILE_DOMAIN, "redfin", "BoardOverrideKext",
        NAMI_PROFILE_PRIO_BOARD, 0u, NAMI_QCOM_PMIC_PROFILE_ABI_VERSION, 0u,
        &custom_board, sizeof(custom_board)
    };
    assert(nami_profile_register(&board_desc) == 0);
    const struct nami_qcom_pmic_profile *got_board =
        nami_qcom_pmic_profile_lookup("redfin", "sm7250", &pinfo);
    assert(got_board == &custom_board && strcmp(pinfo.owner, "BoardOverrideKext") == 0);
    /* Sibling SM7250 board (bramble) still gets the SM7250 SoC profile */
    assert(nami_qcom_pmic_profile_lookup("bramble", "sm7250", NULL) == pm7250);
}

int main(void) {
    test_abi_and_validation();
    test_priority_wildcards_and_multidomain();
    test_capacity_limit();
    test_qcom_data_profiles();
    printf("SYS-53 core/nami_profile host unit tests PASS\n");
    return 0;
}
"""


class TestSys53ProfileRegistry(unittest.TestCase):
    def test_host_c_unit_tests(self) -> None:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "host C compiler required")
        with tempfile.TemporaryDirectory(prefix="nami-profile-unit-") as td:
            tmp = Path(td)
            harness = tmp / "test_profile.c"
            exe = tmp / "test_profile"
            harness.write_text(PROFILE_UNIT_HARNESS_C, encoding="utf-8")
            cmd = [
                cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{CORE_DIR}",
                f"-I{QCOM_DIR}",
                str(CORE_DIR / "nami_profile.c"),
                str(SM7250_SRC),
                str(SM7150_SRC),
                str(SM8150_SRC),
                str(harness),
                "-o",
                str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn("SYS-53 core/nami_profile host unit tests PASS", run.stdout)

    def test_standalone_sdk_profile_kext_zero_qcom_dep(self) -> None:
        """Build !in_tree data-profile kext against exported nami-kext-sdk with NAMI_KPI_ABI_V1_COMPAT=0."""
        try:
            clang, ld = mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-profile-sdk-") as td:
            tmp = Path(td)
            sdk = tmp / "sdk"
            mk_kext.export_nami_kext_sdk(sdk)
            # Confirm core/nami_profile.h and _nami_profile_* exports made it into the SDK
            self.assertTrue((sdk / "include" / "nami" / "core" / "nami_profile.h").is_file())
            exports_txt = (sdk / "kpi-exports.txt").read_text(encoding="utf-8")
            self.assertIn("_nami_profile_register", exports_txt)
            self.assertIn("_nami_profile_find", exports_txt)

            out_kext = tmp / "NamiSampleProfile.kext"
            env = {
                "PATH": os.environ["PATH"],
                "HOME": str(tmp),
                "XNU_CLANG": str(clang),
                "XNU_LD": str(ld),
            }
            r = subprocess.run(
                [
                    sys.executable,
                    str(sdk / "tools" / "mk-nami-kext.py"),
                    "-D", "NAMI_KPI_ABI_V1_COMPAT=0",
                    "-o", str(out_kext),
                    str(SAMPLE_PROFILE_SRC),
                ],
                capture_output=True,
                text=True,
                env=env,
                cwd=tmp,
            )
            self.assertEqual(r.returncode, 0, f"SDK build failed:\n{r.stderr}\n{r.stdout}")

            meta = nkl.read_kext_meta(out_kext)
            self.assertEqual(meta["name"], "NamiSampleProfile")
            self.assertEqual(meta["version"], "1.0.0")
            self.assertEqual(meta["kpi_abi_version"], 1)
            sec_names = {(seg, sect) for seg, sect, _ in meta["sections"]}
            self.assertIn(("__DATA_CONST", "__nami_kext_meta"), sec_names)
            self.assertIn(("__DATA_CONST", "__nami_init"), sec_names)
            # Pure-data profile kext imports ONLY core/nami_profile_register (zero QcomSoC/vendor symbols)
            undef = set(meta["undef_symbols"])
            self.assertIn("_nami_profile_register", undef)
            for sym in undef:
                self.assertFalse(
                    sym.startswith(("_sweet_", "_qcom_", "_nami_spmi", "_nami_rpmh", "_nami_tlmm")),
                    f"unexpected vendor import {sym} in pure-data kext",
                )

            if DEFAULT_NODRIVERS_KERNEL.is_file():
                # Verify prelink if the driverless base kernel already exports _nami_profile_register
                ksyms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
                if "_nami_profile_register" in ksyms:
                    _, link_info = nkl.prelink_kexts(
                        DEFAULT_NODRIVERS_KERNEL,
                        [out_kext],
                        base_va=0xFFFFFE0008000000,
                        exports_dir=sdk / "kpi-exports.txt",
                    )
                    self.assertEqual(link_info["count"], 1)
                    self.assertEqual(link_info["kexts"][0]["peer_imports"], 0)

    def test_out_of_tree_qcom_sibling_profiles_compile_cleanly(self) -> None:
        """QcomSM7150Profile & QcomSM8150Profile compile as !in_tree kexts with NAMI_KPI_ABI_V1_COMPAT=0."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="nami-qcom-profiles-") as td:
            tmp = Path(td)
            for name, src in (("QcomSM7150Profile", SM7150_SRC), ("QcomSM8150Profile", SM8150_SRC)):
                out = tmp / f"{name}.kext"
                info = mk_kext.compile_kext(
                    [src],
                    out,
                    bundle_meta=(name, "1.0.0"),
                    defines=["NAMI_KPI_ABI_V1_COMPAT=0"],
                    in_tree=False,
                    check_meta=True,
                    check_kpi=True,
                )
                meta = info["meta"]
                self.assertEqual(meta["name"], name)
                self.assertEqual(meta["kpi_abi_version"], 1)
                self.assertEqual(set(meta["undef_symbols"]), {"_nami_profile_register"})


if __name__ == "__main__":
    unittest.main()
