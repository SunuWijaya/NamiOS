/*
 * nami_qcom_sm8150_profile.c — Standalone pure-data hardware profile kext for
 * Qualcomm SM8150 (Snapdragon 855 / msmnile, e.g. Pixel 4 flame) (SYS-53).
 *
 * Out-of-tree (`in_tree = false`), zero QcomSoC dependency. Structural /
 * unverified on NamiOS silicon.
 */
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"

/* ---- Adreno 640 (SM8150 / msmnile) structural hardware tables ---- */

static const uint32_t sm8150_rsc_seq[] = {
	0xeaaae5a0u, 0xe1a1ebabu, 0xa2e0a581u, 0xecac82e2u, 0x0020edadu,
};

static const struct nami_a6xx_reg_val sm8150_rscc_regs[] = {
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

static const uint32_t sm8150_pdc_seq[] = {
	0xfebea1e1u, 0xa5a4a3a2u, 0x8382a6e0u, 0xbce3e284u, 0x002081fcu,
};

static const uint32_t sm8150_a640_fallback_khz[] = { 0u, 257000u, 345000u, 427000u, 499000u, 585000u };
static const uint32_t sm8150_a640_fallback_lvl[] = { 0u, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM, A6_LVL_TURBO };

static const struct nami_a6xx_profile sm8150_a640_profile = {
	.chip_id                      = 0x06040001u,
	.chip_id_mask                 = 0xffffff00u,
	.name                         = "Adreno 640",
	.silicon_verified             = false,
	.gmu_fw                       = "a640_gmu.bin",
	.sqe_fw                       = "a630_sqe.fw",
	.zap_mdt                      = "a640_zap.mdt",
	.zap_b02                      = "a640_zap.b02",
	.hfi_version                  = 2u,
	.gmu_vma_a650                 = false,
	.veto_fal10                   = false,
	.has_apriv                    = false,
	.has_bicubic                  = false,
	.has_vrm_soc                  = false,
	.gmu_log_va                   = 0x60001000u,
	.oob_gpu_set_bit              = 26u,
	.oob_gpu_clr_bit              = 27u,
	.oob_gpu_ack_bit              = 27u,
	.tcs3_cx_val                  = 3u,
	.gmem_size                    = 0x100000u,
	.preempt_rec_size             = 0x00400000u,
	.hang_detect_cycles           = 0x1ffffu,
	.pc_dbg_eco_cntl              = 0x00180000u,
	.rb_ccu_cntl                  = 0x10000000u,
	.rb_nc_mode_cntl              = (1u << 4) | (2u << 1),
	.tpl1_nc_mode_cntl            = (2u << 1),
	.sp_nc_mode_cntl              = (2u << 1),
	.uche_mode_cntl               = (2u << 21),
	.rbbm_clock_cntl_on           = 0u,
	.gmu_cgc_mode                 = 0u,
	.gmu_cgc_delay                = 0u,
	.gmu_cgc_hyst                 = 0u,
	.gpucc = {
		.cx_gdscr             = 0x106cu,
		.gx_gdscr             = 0x100cu,
		.gmu_rcg              = 0x1120u,
		.ahb                  = 0x1078u,
		.cxo                  = 0x109cu,
		.cx_gmu               = 0x1098u,
		.hlos1_vote_smmu      = 0u,
	},
	.gcc = {
		.cfg_ahb              = 0x71004u,
		.ddrss_gpu_axi        = 0x71154u,
		.memnoc_gfx           = 0x7100cu,
		.snoc_dvm_gfx         = 0x71018u,
	},
	.rsc_seq                      = sm8150_rsc_seq,
	.rsc_seq_count                = (uint32_t)(sizeof(sm8150_rsc_seq) / sizeof(sm8150_rsc_seq[0])),
	.rscc_regs                    = sm8150_rscc_regs,
	.rscc_reg_count               = (uint32_t)(sizeof(sm8150_rscc_regs) / sizeof(sm8150_rscc_regs[0])),
	.pdc_seq                      = sm8150_pdc_seq,
	.pdc_seq_count                = (uint32_t)(sizeof(sm8150_pdc_seq) / sizeof(sm8150_pdc_seq[0])),
	.hwcg_regs                    = NULL,
	.hwcg_count                   = 0u,
	.protect_regs                 = NULL,
	.protect_count                = 0u,
	.protect_slots                = 32u,
	.bcm_mc                       = "MC0",
	.bcm_sh                       = "SH0",
	.bcm_cn                       = "CN0",
	.bcm_acv                      = "ACV",
	.gmu_default_khz              = 200000u,
	.gmu_default_lvl              = A6_LVL_MIN_SVS,
	.fallback_gpu_khz             = sm8150_a640_fallback_khz,
	.fallback_gpu_lvl             = sm8150_a640_fallback_lvl,
	.fallback_gpu_n               = (uint32_t)(sizeof(sm8150_a640_fallback_khz) / sizeof(sm8150_a640_fallback_khz[0])),
	.max_threads_per_threadgroup  = 1024u,
	.max_threadgroup_memory       = 32768u,
	.min_linear_texture_alignment = 64u,
	.sample_count_mask            = A6_SAMPLE_MASK_1_2_4,
	.max_buffer_length            = 256ull << 20,
	.max_viewport_count           = 16u,
	.hw_feature_flags             = A6_HW_CAP_ALL_A6XX,
};

/* ---- Qualcomm SM8150 PMIC layout: PM8150 (SID 0) + PM8150B (SID 2) + PM8150L (SID 4/5) ---- */

static const struct nami_qcom_pmic_profile sm8150_pmic_profile = {
	.name              = "PM8150+PM8150B+PM8150L",
	.soc               = "sm8150",
	.silicon_verified  = false,
	.spmi_ee           = 0u,
	.arb_gen           = 5u,
	.reserved0         = 0u,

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

	.flash_sid         = 5u,
	.flash_ch_mask     = 0x3u,
	.temp_alarm_sid    = 4u,
	.volup_sid         = 0u,
	.flash_base        = 0xd300u,
	.temp_alarm_base   = 0x2400u,
	.volup_base        = 0xc500u, /* PM8150 GPIO6 on Pixel 4 */
	.pdc_pmic_pin      = 1u,
};

static const struct nami_profile_desc sm8150_gpu_chipid_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "0x060400*",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_WILDCARD,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_a640_profile,
	.data_size        = sizeof(sm8150_a640_profile),
};

static const struct nami_profile_desc sm8150_gpu_model_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_A6XX_PROFILE_DOMAIN,
	.key              = "Adreno 640",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_A6XX_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_a640_profile,
	.data_size        = sizeof(sm8150_a640_profile),
};

static const struct nami_profile_desc sm8150_pmic_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = NAMI_QCOM_PMIC_PROFILE_DOMAIN,
	.key              = "sm8150",
	.owner            = "QcomSM8150Profile",
	.priority         = NAMI_PROFILE_PRIO_SOC,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = NAMI_QCOM_PMIC_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &sm8150_pmic_profile,
	.data_size        = sizeof(sm8150_pmic_profile),
};

#ifndef KERNEL
void nami_qcom_sm8150_profile_init(void);
void
#else
static void
#endif
nami_qcom_sm8150_profile_init(void)
{
	(void)nami_profile_register(&sm8150_gpu_chipid_desc);
	(void)nami_profile_register(&sm8150_gpu_model_desc);
	(void)nami_profile_register(&sm8150_pmic_desc);
}
#ifdef KERNEL
NAMI_PROFILE_INIT_ENTRY("qcom-sm8150-profile", nami_qcom_sm8150_profile_init);
#endif
