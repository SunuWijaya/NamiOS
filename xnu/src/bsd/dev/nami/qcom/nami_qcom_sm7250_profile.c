/*
 * nami_qcom_sm7250_profile.c — Pure-data hardware profile kext for Qualcomm
 * SM7250 (Snapdragon 765G / lito: Pixel 5 redfin, Pixel 4a 5G bramble,
 * Pixel 5a barbet) (SYS-53).
 *
 * Registers versioned data tables into `core/nami_profile` with ZERO driver
 * logic and ZERO QcomSoC dependency:
 *   - domain "gpu.a6xx":  Adreno 620 (0x060200*, "Adreno 620") GMU RSC/PDC
 *     sequences, HWCG table, CP_PROTECT ranges, GMEM/UBWC/OPP/cap parameters.
 *   - domain "pmic.qcom": PM8150 (SID 0) + PM7250B (SID 2) + PM8150L (SID 4/5)
 *     SPMI peripheral map (PON, RTC, SMB5 charger, BCL, ADC5, QG, flash LED).
 *
 * Dual-compiles in monolithic XNU, QcomSM7250Profile.kext, and host tests.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <stdint.h>

#include "../core/nami_abi.h"
#include "../core/nami_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"

/* ---- Adreno 620 (SM7250 / lito) hardware tables ---- */

static const uint32_t sm7250_rsc_seq[] = {
	0xeaaae5a0u, 0xe1a1ebabu, 0xa2e0a581u, 0xecac82e2u, 0x0020edadu,
};

static const struct nami_a6xx_reg_val sm7250_rscc_regs[] = {
	{ 0x0004u, 1u << 24 },
	{ 0x000bu, 1u },
	{ 0x000eu, 0u },
	{ 0x000du, 0u },
	{ 0x0010u, 0u },
	{ 0x000fu, 0u },
	{ 0x0012u, 0x80000000u },
	{ 0x0011u, 0u },
	{ 0x0100u, 0u },
	{ 0x0008u, 0x4520u },
	{ 0x0009u, 0x4510u },
	{ 0x000au, 0x4514u },
};

static const uint32_t sm7250_pdc_seq[] = {
	0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu,
};

/* GPU-39: Adreno 620 hardware clock gating (upstream Linux a6xx_catalog.c a620_hwcg) */
static const struct nami_a6xx_reg_val sm7250_a620_hwcg_regs[] = {
	{ 0x00b0u, 0x02222222u }, { 0x00b4u, 0x02222220u }, { 0x00b8u, 0x00000080u }, { 0x00bcu, 0x0000f3cfu },
	{ 0x00c0u, 0x02222222u }, { 0x00c4u, 0x22222222u }, { 0x00c8u, 0x22222222u }, { 0x00ccu, 0x00022222u },
	{ 0x00d0u, 0x11111111u }, { 0x00d4u, 0x11111111u }, { 0x00d8u, 0x11111111u }, { 0x00dcu, 0x00011111u },
	{ 0x00e0u, 0x77777777u }, { 0x00e4u, 0x77777777u }, { 0x00e8u, 0x77777777u }, { 0x00ecu, 0x00077777u },
	{ 0x00f0u, 0x22222222u }, { 0x00f4u, 0x01002222u }, { 0x00f8u, 0x00002220u }, { 0x0100u, 0x00040f00u },
	{ 0x0104u, 0x25222022u }, { 0x0105u, 0x00005555u }, { 0x0106u, 0x00000011u }, { 0x0107u, 0x00445044u },
	{ 0x0108u, 0x04222222u }, { 0x0111u, 0x00002222u }, { 0x0114u, 0x00222222u }, { 0x0117u, 0x00000002u },
	{ 0x011bu, 0x00002222u }, { 0x0109u, 0x00004000u }, { 0x0112u, 0x00002222u }, { 0x0115u, 0x00000200u },
	{ 0x011cu, 0x00000000u }, { 0x010au, 0x00000000u }, { 0x0113u, 0x00000000u }, { 0x0116u, 0x04104004u },
	{ 0x011du, 0x00000000u }, { 0x0120u, 0x00000222u }, { 0x0121u, 0x00000111u }, { 0x0122u, 0x00000777u },
	{ 0x010bu, 0x22222222u }, { 0x0110u, 0x00000004u }, { 0x010fu, 0x00000002u }, { 0x0533u, 0x00000182u },
	{ 0x0044u, 0x00000000u }, { 0x0042u, 0x00000000u }, { 0x0118u, 0x00000222u }, { 0x0119u, 0x00000111u },
	{ 0x011au, 0x00000555u },
};

/* GPU-39: Adreno 620/650 CP_PROTECT (upstream Linux a6xx_catalog.c a650_protect_regs, 48 slots) */
static const uint32_t sm7250_a620_protect_regs[] = {
	A6_PROT_RDONLY(0x00000, 0x04ff), A6_PROT_RDONLY(0x00501, 0x0005), A6_PROT_RDONLY(0x0050b, 0x02f4),
	A6_PROT_NORDWR(0x0050e, 0x0000), A6_PROT_NORDWR(0x00510, 0x0000), A6_PROT_NORDWR(0x00534, 0x0000),
	A6_PROT_NORDWR(0x00800, 0x0082), A6_PROT_NORDWR(0x008a0, 0x0008), A6_PROT_NORDWR(0x008ab, 0x0024),
	A6_PROT_RDONLY(0x008de, 0x00ae), A6_PROT_NORDWR(0x00900, 0x004d), A6_PROT_NORDWR(0x0098d, 0x0272),
	A6_PROT_NORDWR(0x00e00, 0x0001), A6_PROT_NORDWR(0x00e03, 0x000c), A6_PROT_NORDWR(0x03c00, 0x00c3),
	A6_PROT_RDONLY(0x03cc4, 0x1fff), A6_PROT_NORDWR(0x08630, 0x01cf), A6_PROT_NORDWR(0x08e00, 0x0000),
	A6_PROT_NORDWR(0x08e08, 0x0000), A6_PROT_NORDWR(0x08e50, 0x001f), A6_PROT_NORDWR(0x08e80, 0x027f),
	A6_PROT_NORDWR(0x09624, 0x01db), A6_PROT_NORDWR(0x09e60, 0x0011), A6_PROT_NORDWR(0x09e78, 0x0187),
	A6_PROT_NORDWR(0x0a630, 0x01cf), A6_PROT_NORDWR(0x0ae02, 0x0000), A6_PROT_NORDWR(0x0ae50, 0x032f),
	A6_PROT_NORDWR(0x0b604, 0x0000), A6_PROT_NORDWR(0x0b608, 0x0007), A6_PROT_NORDWR(0x0be02, 0x0001),
	A6_PROT_NORDWR(0x0be20, 0x17df), A6_PROT_NORDWR(0x0f000, 0x0bff), A6_PROT_RDONLY(0x0fc00, 0x1fff),
	A6_PROT_NORDWR(0x18400, 0x1fff), A6_PROT_NORDWR(0x1a800, 0x1fff), A6_PROT_NORDWR(0x1f400, 0x0443),
	A6_PROT_RDONLY(0x1f844, 0x007b), A6_PROT_NORDWR(0x1f887, 0x001b), A6_PROT_NORDWR(0x1f8c0, 0x0000),
};

static const uint32_t sm7250_a620_fallback_khz[] = { 0u, 275000u, 400000u, 500000u, 625000u };
static const uint32_t sm7250_a620_fallback_lvl[] = { 0u, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM };

static const struct nami_a6xx_profile sm7250_a620_profile = {
	.chip_id                      = 0x06020000u,
	.chip_id_mask                 = 0xffffff00u,
	.name                         = "Adreno 620",
	.silicon_verified             = true,
	.gmu_fw                       = "a650_gmu.bin",
	.sqe_fw                       = "a650_sqe.fw",
	.zap_mdt                      = "a620_zap.mdt",
	.zap_b02                      = "a620_zap.b02",
	.hfi_version                  = 2u,
	.gmu_vma_a650                 = true,
	.veto_fal10                   = true,
	.has_apriv                    = true,
	.has_bicubic                  = true,
	.has_vrm_soc                  = true,
	.gmu_log_va                   = 0x60001000u,
	.oob_gpu_set_bit              = 30u,
	.oob_gpu_clr_bit              = 31u,
	.oob_gpu_ack_bit              = 31u,
	.tcs3_cx_val                  = 2u,
	.gmem_size                    = 0x80000u,
	.preempt_rec_size             = 0x00440000u,
	.hang_detect_cycles           = 0x3ffffu,
	.pc_dbg_eco_cntl              = 0x00010000u | (1u << 9),
	.rb_ccu_cntl                  = 0x08000000u,
	.rb_nc_mode_cntl              = (1u << 4) | (1u << 1),
	.tpl1_nc_mode_cntl            = (1u << 1),
	.sp_nc_mode_cntl              = (2u << 4) | (1u << 1),
	.uche_mode_cntl               = (1u << 21),
	.rbbm_clock_cntl_on           = 0x8aa8aa82u,
	.gmu_cgc_mode                 = 0x00020200u,
	.gmu_cgc_delay                = 0x00010111u,
	.gmu_cgc_hyst                 = 0x00005555u,
	.gpucc = {
		.cx_gdscr             = 0x106cu,
		.gx_gdscr             = 0x100cu,
		.gmu_rcg              = 0x1120u,
		.ahb                  = 0x1078u,
		.cxo                  = 0x109cu,
		.cx_gmu               = 0x1098u,
		.hlos1_vote_smmu      = 0x5000u,
	},
	.gcc = {
		.cfg_ahb              = 0x71004u,
		.ddrss_gpu_axi        = 0x71154u,
		.memnoc_gfx           = 0x7100cu,
		.snoc_dvm_gfx         = 0x71018u,
	},
	.rsc_seq                      = sm7250_rsc_seq,
	.rsc_seq_count                = (uint32_t)(sizeof(sm7250_rsc_seq) / sizeof(sm7250_rsc_seq[0])),
	.rscc_regs                    = sm7250_rscc_regs,
	.rscc_reg_count               = (uint32_t)(sizeof(sm7250_rscc_regs) / sizeof(sm7250_rscc_regs[0])),
	.pdc_seq                      = sm7250_pdc_seq,
	.pdc_seq_count                = (uint32_t)(sizeof(sm7250_pdc_seq) / sizeof(sm7250_pdc_seq[0])),
	.hwcg_regs                    = sm7250_a620_hwcg_regs,
	.hwcg_count                   = (uint32_t)(sizeof(sm7250_a620_hwcg_regs) / sizeof(sm7250_a620_hwcg_regs[0])),
	.protect_regs                 = sm7250_a620_protect_regs,
	.protect_count                = (uint32_t)(sizeof(sm7250_a620_protect_regs) / sizeof(sm7250_a620_protect_regs[0])),
	.protect_slots                = 48u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = "ACV",
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A6_LVL_MIN_SVS,
	.fallback_gpu_khz             = sm7250_a620_fallback_khz,
	.fallback_gpu_lvl             = sm7250_a620_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm7250_a620_fallback_khz) / sizeof(sm7250_a620_fallback_khz[0])),
	.max_threads_per_threadgroup  = 1024u,
	.max_threadgroup_memory       = 32768u,
	.min_linear_texture_alignment = 64u,
	.sample_count_mask            = A6_SAMPLE_MASK_1_2_4,
	.max_buffer_length            = 256ull << 20,
	.max_viewport_count           = 16u,
	.hw_feature_flags             = A6_HW_CAP_ALL_A6XX,
};

/* ---- Qualcomm SM7250 PMIC layout: PM8150 (SID 0) + PM7250B (SID 2) + PM8150L (SID 4/5) ---- */

static const struct nami_qcom_pmic_profile sm7250_pmic_profile = {
	.name              = "PM8150+PM7250B+PM8150L",
	.soc               = "sm7250",
	.silicon_verified  = true,
	.spmi_ee           = 0u,
	.arb_gen           = 5u,
	.reserved0         = 0u,

	/* PM8150 (SID 0): PON + RTC */
	.pon_sid           = 0u,
	.pon_kpdpwr_bit    = (uint8_t)(1u << 0),
	.pon_resin_bit     = (uint8_t)(1u << 1),
	.pon_gen           = 3u,
	.pon_base          = 0x0800u,
	.pon_ps_hold_ctl   = 0x5au,
	.pon_ps_hold_ctl2  = 0x5bu,
	.pon_soft_rb_spare = 0x8fu,
	.pon_gen3_reason   = 0xc0u,
	.reserved1         = 0u,

	.rtc_sid           = 0u,
	.rtc_alarm_bit     = (uint8_t)(1u << 1),
	.rtc_rw_base       = 0x6000u,
	.rtc_alarm_base    = 0x6100u,
	.rtc_rdata0_off    = 0x48u,

	/* PM7250B (SID 2): SMB5 charger, PDPHY, BCL v5, ADC5, QG fuel gauge + SDAM */
	.charger_sid       = 2u,
	.bcl_sid           = 2u,
	.adc_sid           = 2u,
	.qg_sid            = 2u,
	.chgr_base         = 0x1000u,
	.dcdc_base         = 0x1100u,
	.batif_base        = 0x1200u,
	.usb_base          = 0x1300u,
	.dc_base           = 0x1400u,
	.typec_base        = 0x1500u,
	.misc_base         = 0x1600u,
	.pdphy_base        = 0x1700u,
	.bcl_base          = 0x1d00u,
	.adc_base          = 0x3100u,
	.qg_base           = 0x4800u,
	.qg_sdam_base      = 0xb100u,
	.adc_therm_ch      = 0x4au,
	.adc_vbat_ch       = 0x84u,
	.adc_vusb_ch       = 0x08u,
	.reserved2         = 0u,

	/* PM8150L (SID 4/5): flash LED (SID 5 0xd300), temp alarm (SID 4 0x2400), VolUp GPIO5 (SID 4 0xc400) */
	.flash_sid         = 5u,
	.flash_ch_mask     = 0x3u,
	.temp_alarm_sid    = 4u,
	.volup_sid         = 4u,
	.flash_base        = 0xd300u,
	.temp_alarm_base   = 0x2400u,
	.volup_base        = 0xc400u,
	.pdc_pmic_pin      = 1u,
};

/* ---- Profile descriptors (versioned via NAMI_ABI_HEADER) ---- */

static const struct nami_profile_desc sm7250_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "0x060200*",
	.owner            = "QcomSM7250Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7250_a620_profile,
	.data_size        = sizeof(sm7250_a620_profile),
};

static const struct nami_profile_desc sm7250_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "Adreno 620",
	.owner            = "QcomSM7250Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7250_a620_profile,
	.data_size        = sizeof(sm7250_a620_profile),
};

static const struct nami_profile_desc sm7250_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm7250",
	.owner            = "QcomSM7250Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm7250_pmic_profile,
	.data_size        = sizeof(sm7250_pmic_profile),
};

#ifndef KERNEL
void nami_qcom_sm7250_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm7250_profile_init(void)
{
	(void)nami_profile_register(&sm7250_gpu_chipid_desc);
	(void)nami_profile_register(&sm7250_gpu_model_desc);
	(void)nami_profile_register(&sm7250_pmic_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm7250-profile", nami_qcom_sm7250_profile_init);
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
