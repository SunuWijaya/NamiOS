#!/usr/bin/env python3
"""Host unit tests for SYS-32: sibling Snapdragon GPU (NamiMetal A618/A640) and
Qualcomm IPA (v4.1/v4.2) catalog support.

Compiles and runs real C/C++ code extracted/included from:
  1. xnu/src/bsd/dev/nami/qcom/nami_ipa.{h,c} — nami_ipa_table[] + nami_ipa_lookup()
     (checks v4.7 bit-for-bit preservation, v4.1/v4.2 upstream Linux layouts,
     non-overlapping SRAM regions, canary non-overlap, MMIO/channel/event bounds,
     and fail-closed lookup for unknown hardware versions).
  2. metal/include/hakios-metal/a6xx_{compute,render_helpers}.hpp +
     SYS-53 data-profile kexts (QcomSM7250Profile, QcomSM7150Profile,
     QcomSM8150Profile via core/nami_profile.c) — chipFor(), rbCcuCntlSysmem(),
     gmemCcuColorOffset(), rbCcuCntlGmem(), and cross-consistency with kernel
     gpu.a6xx data profiles (gmem_size, rb_ccu_cntl) for A618, A620, and A640.
  3. devices/{sunfish,flame,redfin}/device.toml gpu_chip_id resolution against
     both catalogs.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
QCOM_DIR = REPO / "xnu/src/bsd/dev/nami/qcom"
METAL_INC = REPO / "metal/include"
NAMI_IPA_C = QCOM_DIR / "nami_ipa.c"
NAMI_IPA_H = QCOM_DIR / "nami_ipa.h"
SM7250_PROFILE_C = QCOM_DIR / "nami_qcom_sm7250_profile.c"
SM7150_PROFILE_C = REPO / "kexts/data/qcom/QcomSM7150Profile/src/nami_qcom_sm7150_profile.c"
SM8150_PROFILE_C = REPO / "kexts/data/qcom/QcomSM8150Profile/src/nami_qcom_sm8150_profile.c"


def extract_ipa_catalog_c(src: str) -> str:
    """Extract IPA_MAX_*, canary arrays, nami_ipa_table[], and nami_ipa_lookup() from nami_ipa.c."""
    m_start = re.search(r"^#define IPA_PROBE_REG_SIZE\b", src, re.M)
    m_end = re.search(r"^/\* IPA registers \*/", src, re.M)
    if not m_start or not m_end or m_end.start() <= m_start.start():
        raise AssertionError("Failed to locate nami_ipa_table section in nami_ipa.c")
    return src[m_start.start() : m_end.start()]


IPA_HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_ipa.h"

/* Extracted verbatim from xnu/src/bsd/dev/nami/qcom/nami_ipa.c */
__IPA_CATALOG_C__

struct sram_region {
    const char *name;
    uint32_t off;
    uint32_t size;
};

static void check_entry_invariants(const struct nami_ipa_data *d) {
    assert(d != NULL);
    assert(d->hw_version != 0);
    assert(d->ver_name != NULL && d->ver_name[0] != '\0');

    /* Channel and event bounds */
    assert(d->ev_shared < IPA_MAX_EV);
    assert(d->ch_mdm_tx < IPA_MAX_CH);
    assert(d->ch_mdm_rx < IPA_MAX_CH);
    assert(d->ch_mdm_tx != d->ch_mdm_rx);

    /* Endpoint MMIO bounds: EP_STATUS is at +0x40 (4 bytes) */
    uint32_t max_ep = d->ep_mdm_tx > d->ep_mdm_rx ? d->ep_mdm_tx : d->ep_mdm_rx;
    assert(d->ep_base + max_ep * d->ep_stride + 0x44u <= d->reg_size);

    /* GSI EE0 window and EE1 adjacency */
    assert(d->gsi_ee0_hi > d->gsi_ee0_lo);
    assert((d->gsi_ee0_hi - d->gsi_ee0_lo) == 0x4000u);
    assert(d->gsi_ee1_ch_base == d->gsi_ee0_hi);
    assert(d->gsi_ch_stride == 0x80u);

    /* SRAM window ordering */
    assert(d->sram_zero_start < d->sram_zero_end);
    assert(d->sram_zero_end <= d->smem_expect_size);
    assert(d->smem_expect_size <= d->shared_window_size);
    assert(d->shared_window_size <= d->shared_map_size);
    assert(d->mdm_hdr_size <= d->hdr_size);
    assert(d->flt_slots * 8u == d->flt_rt_tbl_bytes);
    assert(d->rt_slots * 8u == d->flt_rt_tbl_bytes);

    /* Collect active SRAM regions and verify alignment, bounds, and pairwise non-overlap */
    struct sram_region regs[13];
    size_t n = 0;
#define ADD_REG(nm, o, sz) do { \
    if ((o) != 0 || (sz) != 0) { \
        assert((o) != 0 && (sz) != 0); \
        assert(((o) & 7u) == 0); \
        assert((o) >= d->sram_zero_start); \
        assert((o) + (sz) <= d->sram_zero_end); \
        regs[n].name = (nm); \
        regs[n].off = (o); \
        regs[n].size = (sz); \
        n++; \
    } \
} while (0)

    ADD_REG("v4_flt_hash",  d->v4_flt_hash,  d->v4_flt_hash  ? d->flt_rt_tbl_bytes : 0u);
    ADD_REG("v4_flt_nhash", d->v4_flt_nhash, d->flt_rt_tbl_bytes);
    ADD_REG("v6_flt_hash",  d->v6_flt_hash,  d->v6_flt_hash  ? d->flt_rt_tbl_bytes : 0u);
    ADD_REG("v6_flt_nhash", d->v6_flt_nhash, d->flt_rt_tbl_bytes);
    ADD_REG("v4_rt_hash",   d->v4_rt_hash,   d->v4_rt_hash   ? d->flt_rt_tbl_bytes : 0u);
    ADD_REG("v4_rt_nhash",  d->v4_rt_nhash,  d->flt_rt_tbl_bytes);
    ADD_REG("v6_rt_hash",   d->v6_rt_hash,   d->v6_rt_hash   ? d->flt_rt_tbl_bytes : 0u);
    ADD_REG("v6_rt_nhash",  d->v6_rt_nhash,  d->flt_rt_tbl_bytes);
    ADD_REG("hdr",          d->hdr_off,      d->hdr_size);
    ADD_REG("proc_ctx",     d->proc_ctx_off, d->proc_ctx_size);
    ADD_REG("stats_quota",  d->stats_quota_off, d->stats_quota_size);
    ADD_REG("stats_drop",   d->stats_drop_off,  d->stats_drop_size);
    ADD_REG("modem_mem",    d->modem_mem_off,   d->modem_mem_size);
#undef ADD_REG

    for (size_t i = 0; i < n; i++) {
        for (size_t j = i + 1; j < n; j++) {
            uint32_t a0 = regs[i].off, a1 = a0 + regs[i].size;
            uint32_t b0 = regs[j].off, b1 = b0 + regs[j].size;
            if (!(a1 <= b0 || b1 <= a0)) {
                fprintf(stderr, "OVERLAP in IPA %s: %s [%#x..%#x) vs %s [%#x..%#x)\n",
                        d->ver_name, regs[i].name, a0, a1, regs[j].name, b0, b1);
                abort();
            }
        }
    }

    /* Canaries: sorted, unique, 4-byte aligned, inside zero range, never overlapping any region */
    assert(d->canaries != NULL && d->ncanaries > 0);
    for (uint32_t i = 0; i < d->ncanaries; i++) {
        uint32_t c = d->canaries[i];
        assert((c & 3u) == 0);
        assert(c >= d->sram_zero_start && c + 4u <= d->sram_zero_end);
        if (i > 0) {
            assert(c > d->canaries[i - 1]);
        }
        for (size_t j = 0; j < n; j++) {
            uint32_t r0 = regs[j].off, r1 = r0 + regs[j].size;
            if (!(c + 4u <= r0 || r1 <= c)) {
                fprintf(stderr, "CANARY OVERLAP in IPA %s: canary %#x vs %s [%#x..%#x)\n",
                        d->ver_name, c, regs[j].name, r0, r1);
                abort();
            }
        }
    }
}

int main(void) {
    const size_t n = sizeof(nami_ipa_table) / sizeof(nami_ipa_table[0]);
    assert(n == 3);
    for (size_t i = 0; i < n; i++) {
        check_entry_invariants(&nami_ipa_table[i]);
    }

    /* Fail-closed on unknown / zero versions */
    assert(nami_ipa_lookup(0u) == NULL);
    assert(nami_ipa_lookup(0x40050000u) == NULL);
    assert(nami_ipa_lookup(0x40090000u) == NULL);
    assert(nami_ipa_lookup(0xffffffffu) == NULL);

    /* IPA v4.7 (SM7250 / redfin): silicon-verified, 100%% unchanged */
    const struct nami_ipa_data *v47 = nami_ipa_lookup(0x40070000u);
    assert(v47 != NULL);
    assert(strcmp(v47->ver_name, "v4.7") == 0);
    assert(v47->silicon_verified == true);
    assert(v47->shared_off == 0x10000u && v47->shared_map_size == 0x5000u && v47->shared_window_size == 0x4b20u);
    assert(v47->smem_expect_base == 0u && v47->smem_expect_size == 0x3000u);
    assert(v47->gsi_ee0_lo == 0xf000u && v47->gsi_ee0_hi == 0x13000u);
    assert(v47->ch_mdm_tx == 2u && v47->ch_mdm_rx == 7u && v47->ev_shared == 2u);
    assert(v47->ep_mdm_tx == 2u && v47->ep_mdm_rx == 16u && v47->ep_modem_ap_rx == 14u);
    assert(v47->tx_rsrc_grp == 0u && v47->rx_rsrc_grp == 0u && v47->tx_seq_val == 4u);
    assert(v47->flt_ep_bitmap == ((1u << 2 | 1u << 5 | 1u << 8) << 1));
    assert(v47->hdr_off == 0x688u && v47->hdr_size == 0x440u && v47->mdm_hdr_size == 0x240u);
    assert(v47->proc_ctx_off == 0xad0u && v47->proc_ctx_size == 0xac0u);
    assert(v47->modem_mem_off == 0x27d8u && v47->modem_mem_size == 0x800u);
    assert(v47->qtime_ts_cfg == 0x00180e8eu && v47->qtime_pulse_gran == 0x00000123u);
    assert(v47->filt_rout_hash_flush_mask == 0x1111u);
    assert(v47->ncanaries == 25u);

    /* IPA v4.1 (SM8150 / flame): structural, unverified, GSI v4.0, hashed tables enabled */
    const struct nami_ipa_data *v41 = nami_ipa_lookup(0x40010000u);
    assert(v41 != NULL);
    assert(strcmp(v41->ver_name, "v4.1") == 0);
    assert(v41->silicon_verified == false);
    assert(v41->shared_off == 0x7000u && v41->smem_expect_base == 0u && v41->smem_expect_size == 0x2800u);
    assert(v41->gsi_ee0_lo == 0x1c000u && v41->gsi_ee0_hi == 0x20000u);
    assert(v41->ch_mdm_tx == 3u && v41->ch_mdm_rx == 6u);
    assert(v41->ep_mdm_tx == 2u && v41->ep_mdm_rx == 11u && v41->ep_modem_ap_rx == 13u);
    assert(v41->tx_rsrc_grp == 1u && v41->rx_rsrc_grp == 1u && v41->tx_seq_val == 0x0804u);
    assert(v41->flt_ep_bitmap == ((1u << 2 | 1u << 3) << 1));
    assert(v41->v4_flt_hash == 0x288u && v41->v4_flt_nhash == 0x308u);
    assert(v41->hdr_off == 0x688u && v41->hdr_size == 0x140u && v41->mdm_hdr_size == 0x140u);
    assert(v41->proc_ctx_off == 0x7d0u && v41->proc_ctx_size == 0x200u);
    assert(v41->stats_quota_off == 0xc30u && v41->stats_quota_size == 0x60u);
    assert(v41->stats_drop_off == 0x13d0u && v41->stats_drop_size == 0x20u);
    assert(v41->modem_mem_off == 0x13f0u && v41->modem_mem_size == 0x100cu);
    assert(v41->qtime_ts_cfg == 0u && v41->qtime_pulse_gran == 0u);
    assert(v41->filt_rout_hash_flush_mask == 0x1111u);
    assert(v41->ncanaries == 25u);

    /* IPA v4.2 (SM7150 / sunfish): structural, unverified, GSI v4.0, NO hashed tables / NO drop stats */
    const struct nami_ipa_data *v42 = nami_ipa_lookup(0x40020000u);
    assert(v42 != NULL);
    assert(strcmp(v42->ver_name, "v4.2") == 0);
    assert(v42->silicon_verified == false);
    assert(v42->shared_off == 0x7000u && v42->smem_expect_base == 0u && v42->smem_expect_size == 0x2000u);
    assert(v42->gsi_ee0_lo == 0x1c000u && v42->gsi_ee0_hi == 0x20000u);
    assert(v42->ch_mdm_tx == 0u && v42->ch_mdm_rx == 3u && v42->ev_shared == 0u);
    assert(v42->ep_mdm_tx == 1u && v42->ep_mdm_rx == 9u && v42->ep_modem_ap_rx == 10u);
    assert(v42->tlv_mdm_tx == 8u && v42->tlv_mdm_rx == 6u);
    assert(v42->tx_rsrc_grp == 0u && v42->rx_rsrc_grp == 0u && v42->tx_seq_val == 0x0806u);
    assert(v42->flt_ep_bitmap == ((1u << 1 | 1u << 4) << 1));
    assert(v42->v4_flt_hash == 0u && v42->v6_flt_hash == 0u && v42->v4_rt_hash == 0u && v42->v6_rt_hash == 0u);
    assert(v42->v4_flt_nhash == 0x290u && v42->v6_flt_nhash == 0x318u);
    assert(v42->v4_rt_nhash == 0x3a0u && v42->v6_rt_nhash == 0x428u);
    assert(v42->hdr_off == 0x4a8u && v42->hdr_size == 0x140u && v42->mdm_hdr_size == 0x140u);
    assert(v42->proc_ctx_off == 0x5f0u && v42->proc_ctx_size == 0x200u);
    assert(v42->stats_quota_off == 0xa50u && v42->stats_quota_size == 0x60u);
    assert(v42->stats_drop_off == 0u && v42->stats_drop_size == 0u);
    assert(v42->modem_mem_off == 0xbf0u && v42->modem_mem_size == 0x140cu);
    assert(v42->qtime_ts_cfg == 0u && v42->qtime_pulse_gran == 0u);
    assert(v42->filt_rout_hash_flush_mask == 0u);
    assert(v42->ncanaries == 25u);

    printf("IPA catalog OK (3 versions: v4.7 verified, v4.1/v4.2 structural)\n");
    return 0;
}
"""

METAL_CROSSCHECK_CPP = r"""
#include <cassert>
#include <cstdio>

#include "hakios-metal/a6xx.hpp"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"

extern "C" {
void nami_qcom_sm7250_profile_init(void);
void nami_qcom_sm7150_profile_init(void);
void nami_qcom_sm8150_profile_init(void);
}

int main() {
    using namespace hakios::metal::a6xx;

    nami_profile_reset_for_test();
    nami_qcom_sm7250_profile_init();
    nami_qcom_sm7150_profile_init();
    nami_qcom_sm8150_profile_init();

    /* Chip lookup */
    assert(chipFor(0x06010800u) == &kChipA618);
    assert(chipFor(0x060108ffu) == &kChipA618);
    assert(chipFor(0x06020000u) == &kChipA620);
    assert(chipFor(0x06020001u) == &kChipA620);
    assert(chipFor(0x06030500u) == &kChipA635);
    assert(chipFor(0x06040001u) == &kChipA640);
    assert(chipFor(0x06040000u) == &kChipA640);
    assert(chipFor(0x060400ffu) == &kChipA640);
    assert(chipFor(0u) == nullptr);
    assert(chipFor(0x06050002u) == nullptr);
    assert(chipFor(0x06010900u) == nullptr);

    /* CCU calculations */
    assert(rbCcuCntlSysmem(kChipA618) == 0x08000000u);
    assert(rbCcuCntlSysmem(kChipA620) == 0x08000000u);
    assert(rbCcuCntlSysmem(kChipA635) == 0x10000000u);
    assert(rbCcuCntlSysmem(kChipA640) == 0x10000000u);
    assert(gmemCcuColorOffset(kChipA618) == 0x7c000u && rbCcuCntlGmem(kChipA618) == 0x3e400000u);
    assert(gmemCcuColorOffset(kChipA620) == 0x7c000u && rbCcuCntlGmem(kChipA620) == 0x3e400000u);
    assert(gmemCcuColorOffset(kChipA635) == 0x78000u && rbCcuCntlGmem(kChipA635) == 0x3c400000u);
    assert(gmemCcuColorOffset(kChipA640) == 0xf8000u && rbCcuCntlGmem(kChipA640) == 0x7c400000u);

    /* Cross-check kernel gpu.a6xx data profiles <-> NamiMetal ChipInfo for A618, A620, A640 */
    const uint32_t ids[] = { 0x06010800u, 0x06020000u, 0x06040001u };
    for (uint32_t id : ids) {
        char key[16];
        std::snprintf(key, sizeof(key), "0x%08x", id);
        const struct nami_a6xx_profile *kd = static_cast<const struct nami_a6xx_profile *>(
            nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, key,
                NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile)));
        const ChipInfo *md = chipFor(id);
        assert(kd != nullptr && md != nullptr);
        assert(kd->gmem_size == md->gmemBytes);
        assert(kd->rb_ccu_cntl == rbCcuCntlSysmem(*md));
    }

    std::printf("Metal + kernel A6xx cross-check OK (A618, A620, A635, A640)\n");
    return 0;
}
"""


class Sys32CatalogTests(unittest.TestCase):
    def test_ipa_catalog_invariants_and_lookup(self) -> None:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "C compiler required")
        snippet = extract_ipa_catalog_c(NAMI_IPA_C.read_text())
        with tempfile.TemporaryDirectory() as td:
            c_path = Path(td) / "ipa_test.c"
            bin_path = Path(td) / "ipa_test"
            c_path.write_text(IPA_HARNESS_C.replace("__IPA_CATALOG_C__", snippet))
            subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-I{QCOM_DIR}", str(c_path), "-o", str(bin_path)],
                check=True,
            )
            res = subprocess.run([str(bin_path)], check=True, capture_output=True, text=True)
            self.assertIn("IPA catalog OK", res.stdout)

    def test_metal_and_kernel_a6xx_crosscheck(self) -> None:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        cxx = shutil.which("c++") or shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cc, "C compiler required")
        self.assertIsNotNone(cxx, "C++ compiler required")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            cpp_path = tmp / "metal_check.cpp"
            bin_path = tmp / "metal_check"
            cpp_path.write_text(METAL_CROSSCHECK_CPP)
            c_objs: list[str] = []
            for idx, src in enumerate((CORE_DIR / "nami_profile.c", SM7250_PROFILE_C, SM7150_PROFILE_C, SM8150_PROFILE_C)):
                obj = tmp / f"p{idx}.o"
                subprocess.run(
                    [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-I{CORE_DIR}", f"-I{QCOM_DIR}", "-c", str(src), "-o", str(obj)],
                    check=True,
                )
                c_objs.append(str(obj))
            subprocess.run(
                [
                    cxx,
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{METAL_INC}",
                    f"-I{CORE_DIR}",
                    f"-I{QCOM_DIR}",
                    str(cpp_path),
                    *c_objs,
                    "-o",
                    str(bin_path),
                ],
                check=True,
            )
            res = subprocess.run([str(bin_path)], check=True, capture_output=True, text=True)
            self.assertIn("Metal + kernel A6xx cross-check OK", res.stdout)

    def test_device_packs_gpu_ids_match_catalogs(self) -> None:
        expected = {
            "redfin": 0x06020000,
            "sunfish": 0x06010800,
            "flame": 0x06040001,
        }
        for name, chip_id in expected.items():
            toml_path = REPO / "devices" / name / "device.toml"
            data = tomllib.loads(toml_path.read_text())
            self.assertEqual(data["device"]["gpu_chip_id"], chip_id, f"{name} gpu_chip_id mismatch")


if __name__ == "__main__":
    unittest.main()
