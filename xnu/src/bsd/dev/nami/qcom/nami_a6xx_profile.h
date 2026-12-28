/*
 * nami_a6xx_profile.h — Versioned Adreno A6xx hardware data-profile schema (SYS-53).
 *
 * Registered into `core/nami_profile` under domain "gpu.a6xx" by pure-data
 * chip-profile kexts (e.g. QcomSM7250Profile, QcomSM7150Profile, QcomSM8150Profile)
 * and consumed at runtime by QcomAdrenoA6xx (`qcom/nami_a6xx.c`).
 *
 * Dual-compiles in XNU (KERNEL), standalone !in_tree data kexts, and host tests.
 */
#ifndef _NAMI_A6XX_PROFILE_H_
#define _NAMI_A6XX_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_A6XX_PROFILE_DOMAIN       "gpu.a6xx"
#define NAMI_A6XX_PROFILE_ABI_VERSION  1u

struct nami_a6xx_reg_val {
	uint32_t reg;
	uint32_t val;
};

struct nami_a6xx_gpucc_regs {
	uint32_t cx_gdscr;
	uint32_t gx_gdscr;
	uint32_t gmu_rcg;
	uint32_t ahb;
	uint32_t cxo;
	uint32_t cx_gmu;
	uint32_t hlos1_vote_smmu;	/* 0 if absent on this SoC */
};

struct nami_a6xx_gcc_regs {
	uint32_t cfg_ahb;
	uint32_t ddrss_gpu_axi;
	uint32_t memnoc_gfx;
	uint32_t snoc_dvm_gfx;
};

/*
 * Versioned Adreno A6xx chip-generation hardware profile.
 * Contains zero board-specific physical addresses, IRQs, or stream IDs (those
 * come from devices/<codename>/device.toml + live FDT via nami_soc_*()).
 */
struct nami_a6xx_profile {
	uint32_t chip_id;		/* canonical qcom,chipid (e.g. 0x06020000) */
	uint32_t chip_id_mask;		/* family fallback mask when exact rev differs */
	const char *name;
	bool silicon_verified;		/* true only for chips verified on NamiOS silicon */

	/* Default firmware filenames (overridable via /chosen/nami-board) */
	const char *gmu_fw;
	const char *sqe_fw;
	const char *zap_mdt;
	const char *zap_b02;

	/* GMU / HFI / architecture features */
	uint8_t  hfi_version;		/* 1 = legacy (A618), 2 = HFI v2 (A620/A640/A650) */
	bool     gmu_vma_a650;		/* A650-family GMU VMA (PREALLOC_REQ, DTCM @ 0x10004000, separate RSCC) */
	bool     veto_fal10;		/* write GMU_CX_FAL_INTF (0x1f8f0) = 1 */
	bool     has_apriv;		/* program CP_APRIV_CNTL (0x0844) */
	bool     has_bicubic;		/* program TPL1_BICUBIC_WEIGHTS_TABLE_0..4 (0xb608..0xb60c) */
	bool     has_vrm_soc;		/* add TCS1/TCS3 cmd3 for vrm.soc + 4 when in cmd-db */
	uint32_t gmu_log_va;		/* 0x60001000u (A620/A640/A650) or 0x60010000u (A618) */
	uint32_t oob_gpu_set_bit;	/* GMU_H2G_SET bit for OOB_GPU_SET */
	uint32_t oob_gpu_clr_bit;	/* GMU_H2G_SET bit for OOB_GPU_CLEAR */
	uint32_t oob_gpu_ack_bit;	/* GMU_G2H_INFO bit for OOB_GPU_SET ack */
	uint32_t tcs3_cx_val;		/* PDC TCS3 cmd1 data (2 on A618/A620/A650, 3 on A640) */

	/* Core geometry, preemption, UBWC/NC_MODE, and HW quirks */
	uint32_t gmem_size;		/* GMEM bytes (0x80000 = 512 KB, 0x100000 = 1 MB) */
	uint32_t preempt_rec_size;	/* privileged preemption record bytes */
	uint32_t hang_detect_cycles;	/* RBBM_INTERFACE_HANG_INT_CNTL low bits */
	uint32_t pc_dbg_eco_cntl;	/* 0x9e00 */
	uint32_t rb_ccu_cntl;		/* 0x8e07 (blit_init sysmem CCU layout) */
	uint32_t rb_nc_mode_cntl;	/* 0x8e08 */
	uint32_t tpl1_nc_mode_cntl;	/* 0xb604 */
	uint32_t sp_nc_mode_cntl;	/* 0xae02 */
	uint32_t uche_mode_cntl;	/* 0x0e01 */
	uint32_t rbbm_clock_cntl_on;	/* 0x00ae */
	uint32_t gmu_cgc_mode;		/* 0x23b09 */
	uint32_t gmu_cgc_delay;		/* 0x23b0a */
	uint32_t gmu_cgc_hyst;		/* 0x23b0b */

	/* Clock register offsets */
	struct nami_a6xx_gpucc_regs gpucc;
	struct nami_a6xx_gcc_regs   gcc;

	/* GMU RSC / RSCC / PDC micro-sequences */
	const uint32_t             *rsc_seq;
	uint32_t                    rsc_seq_count;
	const struct nami_a6xx_reg_val *rscc_regs;
	uint32_t                    rscc_reg_count;
	const uint32_t             *pdc_seq;
	uint32_t                    pdc_seq_count;

	/* Hardware clock gating & CP_PROTECT tables */
	const struct nami_a6xx_reg_val *hwcg_regs;
	uint32_t hwcg_count;
	const uint32_t *protect_regs;
	uint32_t protect_count;
	uint32_t protect_slots;

	/* RPMh BCM names for bus bandwidth voting */
	const char *bcm_mc;
	const char *bcm_sh;
	const char *bcm_cn;
	const char *bcm_acv;

	/* Default GMU OPP when FDT qcom,gmu omits operating-points-v2 */
	uint32_t gmu_default_khz;
	uint32_t gmu_default_lvl;

	/* Fallback GPU OPPs when live FDT is absent or has no GPU OPPs */
	const uint32_t *fallback_gpu_khz;
	const uint32_t *fallback_gpu_lvl;
	uint32_t fallback_gpu_n;

	/* Hardware compute/render capabilities (SYS-18, published to core/nami_gpu.h) */
	uint32_t max_threads_per_threadgroup;
	uint32_t max_threadgroup_memory;
	uint32_t min_linear_texture_alignment;
	uint32_t sample_count_mask;
	uint64_t max_buffer_length;
	uint32_t max_viewport_count;
	uint32_t hw_feature_flags;
};

/* Adreno A6xx hardware capability flags (translated to NAMI_GPU_CAP_* in nami_a6xx.c) */
#define A6_HW_CAP_UBWC           (1u << 0)
#define A6_HW_CAP_XR10           (1u << 1)
#define A6_HW_CAP_ASTC           (1u << 2)
#define A6_HW_CAP_NONUNIFORM_TG  (1u << 3)
#define A6_HW_CAP_3D             (1u << 4)
#define A6_HW_CAP_ALL_A6XX       (A6_HW_CAP_UBWC | A6_HW_CAP_XR10 | A6_HW_CAP_ASTC | \
                                  A6_HW_CAP_NONUNIFORM_TG | A6_HW_CAP_3D)
#define A6_SAMPLE_MASK_1_2_4     ((1u << 1) | (1u << 2) | (1u << 4))

#define A6_PROT_RDONLY(r, l)	((((uint32_t)(l) & 0x3fffu) << 18) | ((uint32_t)(r) & 0x3ffffu))
#define A6_PROT_NORDWR(r, l)	((1u << 31) | A6_PROT_RDONLY((r), (l)))

/* RPMh ARC voltage corner levels */
#define A6_LVL_MIN_SVS	48u
#define A6_LVL_LOW_SVS	64u
#define A6_LVL_SVS	128u
#define A6_LVL_SVS_L1	192u
#define A6_LVL_SVS_L2	224u
#define A6_LVL_NOM	256u
#define A6_LVL_NOM_L1	320u
#define A6_LVL_TURBO	384u

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_A6XX_PROFILE_H_ */
