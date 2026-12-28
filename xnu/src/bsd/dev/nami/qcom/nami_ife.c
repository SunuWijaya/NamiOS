/*
 * Qualcomm SM7250 (lito / Pixel 5 redfin) Titan 175 IFE0 hardware NV12 pixel-path driver.
 *
 * Clean-room XNU implementation driving:
 *   - CAMCC ife_0_gdsc (0x0ad0a004), PLL3 (0x0ad03000), and IFE0/CSID0 clock branches
 *   - CSID0 (0x0acb3000, csid175_200) Image Pixel Path (IPP): MIPI CSI-2 RAW10 -> 10-bit pixel stream
 *   - IFE0  (0x0acaf000, vfe175_130) pixel pipeline:
 *       CAMIF -> BLS12 -> [LSC34] -> Demosaic36 -> WB12 -> CC12 -> Gamma16 (DMI) ->
 *       CST12 (full-range BT.601) -> MNDS16 (Y 1:1, CbCr 4:2:0) -> Full Crop/RoundClamp ->
 *       Bus Ver2 WM3 (Y PLAIN_8) + WM4 (CbCr PLAIN_8_SWAP = NV12)
 *
 * Shares titan_top GDSC, PLL0, CAMNOC/CPAS AXI, and the Apps SMMU bypass context bank with nami_cam.c.
 */
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <vm/memory_types.h>

#ifdef ARM64_BOARD_CONFIG_NAMI

#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"
#include "nami_kpi.h"
#include "nami_ife.h"

/* ---- Register windows (the bases are cam_ife0 and cam_csid0 in device.toml) ---- */
/* IFE0's 0x5200 bytes reach into CSID0's page (0xacb3000): only what is used here is mapped */
#define IFE0_SIZE               0x4000u
#define CSID0_SIZE              0x1000u

/* ---- CAMCC offsets inside CAMCC_PA (0x0ad00000) ---- */
#define CAMCC_PLL3_OFF          0x3000u
#define PLL_MODE                0x00u
#define PLL_L                   0x04u
#define PLL_CAL_L               0x08u
#define PLL_USER                0x0cu
#define PLL_USER_U              0x10u
#define PLL_CONFIG              0x18u
#define PLL_CONFIG_U            0x1cu
#define PLL_CONFIG_U1           0x20u
#define PLL_TEST_U1             0x2cu
#define PLL_OPMODE              0x38u
#define PLL_ALPHA               0x40u

#define CAMCC_IFE0_GDSC         0xa004u
#define CAMCC_IFE0_CLK_SRC      0xa010u /* RCG: parent_map_4 cfg 6 = PLL3 (even 380 MHz) */
#define CAMCC_IFE0_CLK          0xa028u
#define CAMCC_IFE0_CSID_SRC     0xa03cu /* RCG: src 2 = PLL0 even (600 MHz), div 3 (/2 = 300 MHz) */
#define CAMCC_IFE0_CSID_CLK     0xa054u
#define CAMCC_IFE0_CPHY_RX_CLK  0xa07cu
#define CAMCC_IFE0_AXI_CLK      0xa080u

#define CBCR_OFF                (1u << 31)
#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_PWR_ON             (1u << 31)

/* ---- CSID0 (csid175_200, base 0x0acb3000) ---- */
#define CSID_HW_VERSION         0x000u
#define CSID_RST_STROBES        0x010u
#define CSID_RX_IRQ_STATUS      0x020u
#define CSID_RX_IRQ_MASK        0x024u
#define CSID_RX_IRQ_CLEAR       0x028u
#define CSID_IPP_IRQ_STATUS     0x030u
#define CSID_IPP_IRQ_MASK       0x034u
#define CSID_IPP_IRQ_CLEAR      0x038u
#define CSID_TOP_IRQ_STATUS     0x070u
#define CSID_TOP_IRQ_MASK       0x074u
#define CSID_TOP_IRQ_CLEAR      0x078u
#define CSID_IRQ_CMD            0x080u
#define CSID_RX_CFG0            0x100u
#define CSID_RX_CFG1            0x104u
#define CSID_RX_PKTS            0x160u
#define CSID_RX_ECC             0x164u
#define CSID_RX_CRC             0x168u

#define CSID_IPP_CFG0           0x200u
#define CSID_IPP_CFG1           0x204u
#define CSID_IPP_CTRL           0x208u
#define CSID_IPP_FRM_DROP_PAT   0x20cu
#define CSID_IPP_FRM_DROP_PER   0x210u
#define CSID_IPP_IRQ_SUB_PAT    0x214u
#define CSID_IPP_IRQ_SUB_PER    0x218u
#define CSID_IPP_H_CROP         0x21cu
#define CSID_IPP_V_CROP         0x220u
#define CSID_IPP_PIX_DROP_PAT   0x224u
#define CSID_IPP_PIX_DROP_PER   0x228u
#define CSID_IPP_LINE_DROP_PAT  0x22cu
#define CSID_IPP_LINE_DROP_PER  0x230u
#define CSID_IPP_STATUS         0x254u

#define CSID_TPG_CTRL           0x600u
#define CSID_TPG_VC_CFG0        0x604u
#define CSID_TPG_VC_CFG1        0x608u
#define CSID_TPG_LFSR_SEED      0x60cu
#define CSID_TPG_DT0_CFG0       0x610u
#define CSID_TPG_DT0_CFG1       0x614u
#define CSID_TPG_DT0_CFG2       0x618u
#define CSID_TPG_COLOR_BARS     0x640u
#define CSID_TPG_COMMON_GEN     0x648u

#define RAW10_DT                0x2bu
#define TPG_VC                  0xau

/* ---- IFE0 Top & CAMIF (vfe175_130, base 0x0acaf000) ---- */
#define IFE_HW_VERSION          0x0000u
#define IFE_GLOBAL_RESET        0x0018u
#define IFE_CGC_OVD_LENS        0x002cu
#define IFE_CGC_OVD_STATS       0x0030u
#define IFE_CGC_OVD_COLOR       0x0034u
#define IFE_CGC_OVD_ZOOM        0x0038u
#define IFE_MODULE_LENS_EN      0x0040u
#define IFE_MODULE_STATS_EN     0x0044u
#define IFE_MODULE_COLOR_EN     0x0048u
#define IFE_MODULE_ZOOM_EN      0x004cu
#define IFE_CORE_CFG            0x0050u
#define IFE_IRQ_GLOBAL_CLEAR    0x0058u
#define IFE_IRQ_MASK0           0x005cu
#define IFE_IRQ_MASK1           0x0060u
#define IFE_IRQ_CLEAR0          0x0064u
#define IFE_IRQ_CLEAR1          0x0068u
#define IFE_IRQ_STATUS0         0x006cu
#define IFE_IRQ_STATUS1         0x0070u
#define IFE_VIOLATION_STATUS    0x007cu

#define IFE_CAMIF_CMD           0x0478u
#define IFE_CAMIF_CFG           0x047cu
#define IFE_CAMIF_LINE_SKIP     0x0488u /* PDAF lineSkip mask (0 when PDAF skip disabled) */
#define IFE_CAMIF_PIXEL_SKIP    0x048cu /* PDAF pixelSkip mask (0 when PDAF skip disabled) */
#define IFE_CAMIF_SUBSAMPLE     0x0490u
#define IFE_CAMIF_IRQ_SUB_PAT   0x049cu
#define IFE_CAMIF_EPOCH_IRQ     0x04a0u
#define IFE_REG_UPDATE          0x04acu
#define IFE_CAMIF_DEBUG         0x0c48u
#define IFE_CAMIF_STATUS        0x0c4cu
#define IFE_CAMIF_RAW_CROP_W    0x0ce4u
#define IFE_CAMIF_RAW_CROP_H    0x0ce8u
#define IFE_FLUSH_HALT_CFG      0x0f80u
#define IFE_DISP_EN             0x0fb0u
#define IFE_MNDS_DISP_Y         0x1040u
#define IFE_MNDS_DISP_C         0x106cu
#define IFE_DISP_Y_RCC_EN       0x1134u
#define IFE_DISP_Y_CLAMP        0x1140u
#define IFE_DISP_Y_ROUND        0x1144u
#define IFE_DISP_C_RCC_EN       0x1148u
#define IFE_DISP_C_CLAMP        0x1154u
#define IFE_DISP_C_ROUND        0x1158u

#define IFE_IRQ0_CAMIF_SOF      (1u << 0)
#define IFE_IRQ0_RESET_ACK      (1u << 31)
#define IFE_RUP_CAMIF           (1u << 0)

/* ---- IFE0 Module Enable Bits (vfe175_130) ---- */
#define LENS_EN_DEMUX           (1u << 2)
#define LENS_EN_LSC             (1u << 8)
#define LENS_EN_DEMOSAIC        (1u << 10)
#define LENS_EN_BLS             (1u << 11)

#define COLOR_EN_CC             (1u << 1)
#define COLOR_EN_GAMMA          (1u << 3)

#define ZOOM_EN_CST             (1u << 0)
#define ZOOM_EN_MNDS_FULL_Y     (1u << 3)
#define ZOOM_EN_MNDS_FULL_C     (1u << 4)

#define RCC_EN_CROP             (1u << 9)
#define RCC_EN_ROUND            (1u << 10)
#define RCC_EN_CLAMP            (1u << 11)

/* ---- IFE0 Pixel Pipeline Blocks ---- */
#define IFE_DEMUX_BASE          0x0560u /* 7 regs */
#define IFE_BLS_BASE            0x06b0u /* 3 regs */
#define IFE_LSC_BASE            0x06bcu /* 11 regs */
#define IFE_DEMOSAIC_CFG        0x06f8u /* 1 reg */
#define IFE_WB_BASE             0x06fcu /* 4 regs */
#define IFE_DEMOSAIC_INTERP     0x071cu /* 2 regs */
#define IFE_CC_BASE             0x0760u /* 13 regs */
#define IFE_GAMMA_CFG           0x0798u /* 1 reg: bank bits [0]=R, [1]=G, [2]=B */
#define IFE_MNDS_FD_Y           0x09acu /* 11 regs: Face-Detect Luma (not Full!) */
#define IFE_MNDS_FD_C           0x09d8u /* 11 regs: Face-Detect Chroma */
#define IFE_MNDS_FULL_Y         0x0a3cu /* 11 regs: Video (Full) Luma -> WM3 */
#define IFE_MNDS_FULL_C         0x0a68u /* 11 regs: Video (Full) Chroma -> WM4 */

/*
 * Hardware-versioned IFE register map (SM7250 Titan 175 vfe175_130).
 * Sibling Snapdragon Titan 17x chips (SM7150/SM8150) can add an entry keyed
 * by VFE_HW_VERSION without touching the programming logic.
 */
struct nami_ife_hw_regs {
	const char     *name;
	uint32_t        hw_ver_mask;
	uint32_t        hw_ver_val;
	uint32_t        mnds_full_y;
	uint32_t        mnds_full_c;
	uint32_t        full_y_rcc_en;
	uint32_t        full_y_clamp;
	uint32_t        full_y_round;
	uint32_t        full_c_rcc_en;
	uint32_t        full_c_clamp;
	uint32_t        full_c_round;
	uint32_t        cst_base;
	uint32_t        wm_full_y;
	uint32_t        wm_full_c;
};

static const struct nami_ife_hw_regs ife_hw_table[] = {
	{
		.name          = "vfe175_130",
		.hw_ver_mask   = 0xffff0000u,
		.hw_ver_val    = 0x10040000u,
		.mnds_full_y   = IFE_MNDS_FULL_Y,
		.mnds_full_c   = IFE_MNDS_FULL_C,
		.full_y_rcc_en = 0x0e0cu,
		.full_y_clamp  = 0x0e18u,
		.full_y_round  = 0x0e1cu,
		.full_c_rcc_en = 0x0e2cu,
		.full_c_clamp  = 0x0e38u,
		.full_c_round  = 0x0e3cu,
		.cst_base      = 0x0f30u,
		.wm_full_y     = 3u,
		.wm_full_c     = 4u,
	},
};

static const struct nami_ife_hw_regs *
ife_lookup_hw(uint32_t hw_ver)
{
	for (unsigned i = 0; i < sizeof(ife_hw_table) / sizeof(ife_hw_table[0]); i++) {
		if ((hw_ver & ife_hw_table[i].hw_ver_mask) == ife_hw_table[i].hw_ver_val) {
			return &ife_hw_table[i];
		}
	}
	return &ife_hw_table[0];
}

#define IFE_DMI_CFG             0x0c24u
#define IFE_DMI_ADDR            0x0c28u
#define IFE_DMI_DATA_HI         0x0c2cu
#define IFE_DMI_DATA_LO         0x0c30u
#define DMI_AUTO_INC            (1u << 8)
#define DMI_BANK_LSC_GR0        0x0eu   /* ping-pong 0x0e / 0x12 (221 dwords = 17x13) */
#define DMI_BANK_LSC_BG0        0x0fu   /* ping-pong 0x0f / 0x13 (221 dwords = 17x13) */
#define DMI_BANK_LSC_GR1        0x12u
#define DMI_BANK_LSC_BG1        0x13u
#define DMI_BANK_GAMMA_R0       0x1au   /* ping-pong 0x1a / 0x1b */
#define DMI_BANK_GAMMA_G0       0x1cu   /* ping-pong 0x1c / 0x1d */
#define DMI_BANK_GAMMA_B0       0x1eu   /* ping-pong 0x1e / 0x1f */

#define IFE_FULL_Y_RCC_EN       0x0e0cu
#define IFE_FULL_Y_CROP_H       0x0e10u
#define IFE_FULL_Y_CROP_V       0x0e14u
#define IFE_FULL_Y_CLAMP        0x0e18u
#define IFE_FULL_Y_ROUND        0x0e1cu

#define IFE_FULL_C_RCC_EN       0x0e2cu
#define IFE_FULL_C_CROP_H       0x0e30u
#define IFE_FULL_C_CROP_V       0x0e34u
#define IFE_FULL_C_CLAMP        0x0e38u
#define IFE_FULL_C_ROUND        0x0e3cu

#define IFE_CST_BASE            0x0f30u /* 12 regs */

/* ---- IFE0 Bus Ver2 (offsets inside IFE0_PA) ---- */
#define BUS_HW_VERSION          0x2000u
#define BUS_CGC_OVD             0x200cu
#define BUS_COMP_GROUP_0        0x2010u
#define BUS_IRQ_MASK0           0x2044u
#define BUS_IRQ_MASK1           0x2048u
#define BUS_IRQ_CLEAR0          0x2050u
#define BUS_IRQ_CLEAR1          0x2054u
#define BUS_IRQ_STATUS0         0x205cu
#define BUS_IRQ_STATUS1         0x2060u
#define BUS_IRQ_STATUS2         0x2064u
#define BUS_IRQ_GLOBAL_CLEAR    0x2068u
#define BUS_COMP_ERROR          0x206cu
#define BUS_IMAGE_SIZE_VIOL     0x2074u
#define BUS_CCIF_VIOL           0x2078u
#define BUS_ADDR_SYNC_FRAME_HDR 0x2080u
#define BUS_ADDR_SYNC_NO_SYNC   0x2084u
#define BUS_TEST_CTRL           0x211cu
#define BUS_PERF_CFG            0x226cu /* vfe175_130_bus_hw_info+0x4c: init to 0x82 */

/* Write Master k (WM3 = FULL Y, WM4 = FULL CbCr) */
#define WM_BASE(k)              (0x2200u + 0x100u * (k))
#define WM_STATUS0(k)           (WM_BASE(k) + 0x00u)
#define WM_STATUS1(k)           (WM_BASE(k) + 0x04u)
#define WM_CFG(k)               (WM_BASE(k) + 0x08u)
#define WM_IMAGE_ADDR(k)        (WM_BASE(k) + 0x14u)
#define WM_WIDTH(k)             (WM_BASE(k) + 0x1cu)
#define WM_HEIGHT(k)            (WM_BASE(k) + 0x20u)
#define WM_PACKER(k)            (WM_BASE(k) + 0x24u)
#define WM_STRIDE(k)            (WM_BASE(k) + 0x28u)
#define WM_IRQ_SUB_PERIOD(k)    (WM_BASE(k) + 0x48u)
#define WM_IRQ_SUB_PATTERN(k)   (WM_BASE(k) + 0x4cu)
#define WM_FRAMEDROP_PERIOD(k)  (WM_BASE(k) + 0x50u)
#define WM_FRAMEDROP_PATTERN(k) (WM_BASE(k) + 0x54u)
#define WM_FRAME_INC(k)         (WM_BASE(k) + 0x58u)
#define WM_BURST_LIMIT(k)       (WM_BASE(k) + 0x5cu)

#define WM_FULL_Y               3u
#define WM_FULL_C               4u
#define WM_PACKER_PLAIN8        0xeu    /* PLAIN_8 (Y plane and NV12 CbCr plane) */
#define WM_PACKER_PLAIN8_SWAP   0xfu    /* PLAIN_8_ODD_EVEN (NV21 CrCb plane) */
#define BUS_IRQ1_WM3_DONE       (1u << WM_FULL_Y)
#define BUS_IRQ1_WM4_DONE       (1u << WM_FULL_C)

/* ---- Runtime sysctls ---- */
/* No on/off switch here: nami.cam.ife (core/nami_flags.c) tells the camera library to ask for NV12, and asking is the switch */
static int nami_ife_dbg = 0;

SYSCTL_INT(_nami_cam, OID_AUTO, ife_dbg, CTLFLAG_RW | CTLFLAG_LOCKED, &nami_ife_dbg, 0,
    "SYS-40: verbose IFE0 pixel path log");

/* ---- Local MMIO helpers ---- */
static inline uint32_t
ird(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void
iwr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
iwait_bits(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned us)
{
	for (unsigned i = 0; i <= us; i++) {
		if ((ird(base, off) & mask) == want) {
			return true;
		}
		delay(1);
	}
	return false;
}

extern void IOSleep(unsigned milliseconds);

/* ---- Driver state ---- */
static struct {
	vm_offset_t     camcc;
	vm_offset_t     csid0;
	vm_offset_t     ife0;
	const struct nami_ife_hw_regs *hw;
	uint32_t        pll3_old;
	uint32_t        rcg_ife0_old;
	uint32_t        rcg_csid0_old;
	bool            gdsc_set;
	bool            pll3_set;
	bool            rcg_ife0_set;
	bool            rcg_csid0_set;
	bool            br_set[4];      /* axi, ife0, csid0, cphy_rx */
	bool            csid_on;
	bool            ife_on;
	bool            tpg_on;
	uint32_t        gamma_bank;     /* 0 or 1: active ping-pong bank for Gamma16 */
	uint32_t        lsc_bank;       /* 0 or 1: active ping-pong bank for LSC34 */
	bool            lsc_on;         /* true when LSC34 is active in IFE_MODULE_LENS_EN */
	uint32_t        lens_en;        /* shadow of IFE_MODULE_LENS_EN for live LSC toggle */
	uint32_t        wm_done_seen;   /* accumulated WM3/WM4 done mask across polls */
	uint32_t        sof_cnt;        /* CAMIF SOF events observed by poll loop */
	uint32_t        done_cnt;       /* complete WM3+WM4 frames observed by poll loop */
	uint32_t        width;
	uint32_t        height;
	uint32_t        stride;
} ife;

/* ---- Default sRGB gamma curve (65 knots, 0..1023, matching camera_isp.c isp_gamma_knots) ---- */
static const uint16_t default_srgb_gamma[NAMI_IFE_GAMMA_KNOTS] = {
	   0,  135,  198,  245,  284,  317,  346,  373,
	 398,  420,  442,  462,  481,  499,  517,  533,
	 549,  565,  580,  594,  608,  622,  635,  648,
	 661,  673,  685,  697,  709,  720,  731,  742,
	 752,  763,  773,  783,  793,  803,  812,  822,
	 831,  840,  849,  858,  867,  876,  884,  893,
	 901,  909,  918,  926,  934,  941,  949,  957,
	 965,  972,  980,  987,  994, 1002, 1009, 1016,
	1023,
};

void
nami_ife_gamma_default(uint16_t out[NAMI_IFE_GAMMA_KNOTS])
{
	memcpy(out, default_srgb_gamma, sizeof(default_srgb_gamma));
}

void
nami_ife_params_init(struct nami_ife_params *p)
{
	bzero(p, sizeof(*p));
	p->wb_r = 256;
	p->wb_g = 256;
	p->wb_b = 256;
	p->ccm[0] = 4096;
	p->ccm[4] = 4096;
	p->ccm[8] = 4096;
	p->ccm_valid = true;
	memcpy(p->gamma, default_srgb_gamma, sizeof(p->gamma));
	p->gamma_valid = true;
	p->wb_dirty = true;
	p->ccm_dirty = true;
	p->gamma_dirty = true;
}

void
nami_ife_nv12_layout(uint32_t width, uint32_t height, uint32_t *stride_out,
    uint32_t *uv_off_out, uint32_t *total_bytes_out)
{
	uint32_t stride = (width + 15u) & ~15u;
	uint32_t y_bytes = stride * height;
	uint32_t uv_off = y_bytes;              /* 16-byte aligned for all even heights; matches userland need */
	uint32_t uv_bytes = stride * (height / 2u);
	if (stride_out) *stride_out = stride;
	if (uv_off_out) *uv_off_out = uv_off;
	if (total_bytes_out) *total_bytes_out = uv_off + uv_bytes;
}

/* ---- Clocks & GDSC bring-up / teardown ---- */
static const struct { const char *name; uint32_t cbcr; } ife0_branches[4] = {
	{ "ife_0_axi",     CAMCC_IFE0_AXI_CLK },
	{ "ife_0",         CAMCC_IFE0_CLK },
	{ "ife_0_csid",    CAMCC_IFE0_CSID_CLK },
	{ "ife_0_cphy_rx", CAMCC_IFE0_CPHY_RX_CLK },
};

bool
nami_ife_clocks_up(vm_offset_t camcc)
{
	if (!camcc) {
		return false;
	}
	ife.camcc = camcc;
	if (!ife.csid0 || !ife.ife0) {
		uint64_t csid_pa = 0, ife_pa = 0;
		if (!nami_soc_pa(NAMI_PA_CAM_CSID0, &csid_pa) || !nami_soc_pa(NAMI_PA_CAM_IFE0, &ife_pa)) {
			printf("NAMI IFE: no cam_csid0/cam_ife0 board address\n");
			return false;
		}
		if (!ife.csid0) {
			ife.csid0 = nami_kpi_io_map(csid_pa, CSID0_SIZE, NAMI_IO_MAP_DEVICE);
		}
		if (!ife.ife0) {
			ife.ife0 = nami_kpi_io_map(ife_pa, IFE0_SIZE, NAMI_IO_MAP_DEVICE);
		}
	}
	if (!ife.csid0 || !ife.ife0) {
		printf("NAMI IFE: MMIO mapping failed\n");
		return false;
	}

	/* 1. Power on ife_0_gdsc (0x0ad0a004) */
	uint32_t gdsc = ird(camcc, CAMCC_IFE0_GDSC);
	if (!(gdsc & GDSC_PWR_ON)) {
		iwr(camcc, CAMCC_IFE0_GDSC, gdsc & ~GDSC_SW_COLLAPSE);
		ife.gdsc_set = true;
		if (!iwait_bits(camcc, CAMCC_IFE0_GDSC, GDSC_PWR_ON, GDSC_PWR_ON, 2000)) {
			printf("NAMI IFE: ife_0_gdsc does not power on (%#x)\n", ird(camcc, CAMCC_IFE0_GDSC));
			nami_ife_clocks_down();
			return false;
		}
	}

	/* 2. Configure & lock cam_cc_pll3 (Lucid PLL @ 0x3000: 760 MHz main, 380 MHz even) */
	vm_offset_t pll3 = camcc + CAMCC_PLL3_OFF;
	uint32_t mode = ird(pll3, PLL_MODE);
	if (!(mode & (1u | (1u << 20)))) {
		static const struct { uint32_t off, val; } cfg[] = {
			{ PLL_L,         0x27u },
			{ PLL_CAL_L,     0x44u },
			{ PLL_ALPHA,     0x9555u },
			{ PLL_CONFIG,    0x20485699u },
			{ PLL_CONFIG_U,  0x00002261u },
			{ PLL_CONFIG_U1, 0x329a699cu },
			{ PLL_USER,      0x00003101u },
			{ PLL_USER_U,    0x00000805u },
			{ PLL_TEST_U1,   0x01800000u },
		};
		ife.pll3_old = mode;
		for (unsigned i = 0; i < sizeof(cfg) / sizeof(cfg[0]); i++) {
			iwr(pll3, cfg[i].off, cfg[i].val);
		}
		ife.pll3_set = true;
		iwr(pll3, PLL_MODE, ird(pll3, PLL_MODE) | (1u << 23));
		iwr(pll3, PLL_MODE, ird(pll3, PLL_MODE) & ~1u);
		iwr(pll3, PLL_OPMODE, 0);
		iwr(pll3, PLL_MODE, ird(pll3, PLL_MODE) | (1u << 2));
		iwr(pll3, PLL_OPMODE, 1);
		if (!iwait_bits(pll3, PLL_MODE, 1u << 31, 1u << 31, 2000)) {
			printf("NAMI IFE: camcc PLL3 does not lock (mode %#x)\n", ird(pll3, PLL_MODE));
			nami_ife_clocks_down();
			return false;
		}
		iwr(pll3, PLL_USER, ird(pll3, PLL_USER) | 7u);
		iwr(pll3, PLL_MODE, ird(pll3, PLL_MODE) | 1u);
	}

	/* 3. RCGs: ife_0_clk_src = PLL3 even (380 MHz: cfg 6, div 1), ife_0_csid_clk_src = PLL0 even /2 (300 MHz: cfg 2, div 3) */
	ife.rcg_ife0_old = ird(camcc, CAMCC_IFE0_CLK_SRC + 4);
	iwr(camcc, CAMCC_IFE0_CLK_SRC + 4, (ife.rcg_ife0_old & ~0x371fu) | (6u << 8) | 1u);
	ife.rcg_ife0_set = true;
	iwr(camcc, CAMCC_IFE0_CLK_SRC, ird(camcc, CAMCC_IFE0_CLK_SRC) | 1u);
	if (!iwait_bits(camcc, CAMCC_IFE0_CLK_SRC, 1u, 0, 500)) {
		printf("NAMI IFE: ife_0_clk_src RCG update timeout (%#x)\n", ird(camcc, CAMCC_IFE0_CLK_SRC));
		nami_ife_clocks_down();
		return false;
	}

	ife.rcg_csid0_old = ird(camcc, CAMCC_IFE0_CSID_SRC + 4);
	iwr(camcc, CAMCC_IFE0_CSID_SRC + 4, (ife.rcg_csid0_old & ~0x371fu) | (2u << 8) | 3u);
	ife.rcg_csid0_set = true;
	iwr(camcc, CAMCC_IFE0_CSID_SRC, ird(camcc, CAMCC_IFE0_CSID_SRC) | 1u);
	if (!iwait_bits(camcc, CAMCC_IFE0_CSID_SRC, 1u, 0, 500)) {
		printf("NAMI IFE: ife_0_csid_clk_src RCG update timeout (%#x)\n", ird(camcc, CAMCC_IFE0_CSID_SRC));
		nami_ife_clocks_down();
		return false;
	}

	/* 4. Enable IFE0 + CSID0 branches */
	for (unsigned i = 0; i < 4; i++) {
		uint32_t v = ird(camcc, ife0_branches[i].cbcr);
		if (!(v & 1u)) {
			iwr(camcc, ife0_branches[i].cbcr, v | 1u);
			ife.br_set[i] = true;
			if (!iwait_bits(camcc, ife0_branches[i].cbcr, CBCR_OFF, 0, 500)) {
				printf("NAMI IFE: branch %s (%#x) does not run\n",
				    ife0_branches[i].name, ird(camcc, ife0_branches[i].cbcr));
				nami_ife_clocks_down();
				return false;
			}
		}
	}
	if (nami_ife_dbg) {
		printf("NAMI IFE: clocks + GDSC up (PLL3 mode %#x)\n", ird(pll3, PLL_MODE));
	}
	return true;
}

void
nami_ife_clocks_down(void)
{
	vm_offset_t camcc = ife.camcc;
	if (!camcc) {
		return;
	}
	for (int i = 3; i >= 0; i--) {
		if (ife.br_set[i]) {
			iwr(camcc, ife0_branches[i].cbcr, ird(camcc, ife0_branches[i].cbcr) & ~1u);
			ife.br_set[i] = false;
		}
	}
	if (ife.rcg_csid0_set) {
		iwr(camcc, CAMCC_IFE0_CSID_SRC + 4, ife.rcg_csid0_old);
		iwr(camcc, CAMCC_IFE0_CSID_SRC, ird(camcc, CAMCC_IFE0_CSID_SRC) | 1u);
		(void)iwait_bits(camcc, CAMCC_IFE0_CSID_SRC, 1u, 0, 500);
		ife.rcg_csid0_set = false;
	}
	if (ife.rcg_ife0_set) {
		iwr(camcc, CAMCC_IFE0_CLK_SRC + 4, ife.rcg_ife0_old);
		iwr(camcc, CAMCC_IFE0_CLK_SRC, ird(camcc, CAMCC_IFE0_CLK_SRC) | 1u);
		(void)iwait_bits(camcc, CAMCC_IFE0_CLK_SRC, 1u, 0, 500);
		ife.rcg_ife0_set = false;
	}
	if (ife.pll3_set) {
		vm_offset_t pll3 = camcc + CAMCC_PLL3_OFF;
		iwr(pll3, PLL_MODE, ird(pll3, PLL_MODE) & ~1u);
		iwr(pll3, PLL_USER, ird(pll3, PLL_USER) & ~7u);
		iwr(pll3, PLL_OPMODE, 0);
		iwr(pll3, PLL_MODE, ird(pll3, PLL_MODE) & ~(1u << 2));
		iwr(pll3, PLL_MODE, ife.pll3_old);
		ife.pll3_set = false;
	}
	if (ife.gdsc_set) {
		iwr(camcc, CAMCC_IFE0_GDSC, ird(camcc, CAMCC_IFE0_GDSC) | GDSC_SW_COLLAPSE);
		ife.gdsc_set = false;
	}
}

/* ---- CSID0 (csid175_200) IPP pixel path ---- */
static bool
csid0_reset(void)
{
	vm_offset_t c = ife.csid0;
	iwr(c, CSID_RX_IRQ_MASK, 0);
	iwr(c, CSID_IPP_IRQ_MASK, 0);
	iwr(c, CSID_TOP_IRQ_CLEAR, 1);
	iwr(c, CSID_RX_IRQ_CLEAR, 0x0fffffffu);
	iwr(c, CSID_IPP_IRQ_CLEAR, 0x7fffu);
	iwr(c, CSID_IRQ_CMD, 1);
	iwr(c, CSID_RX_CFG1, 0x80u);
	iwr(c, CSID_IPP_CFG0, 0);

	for (unsigned hw = 0; hw < 2; hw++) {
		iwr(c, CSID_TOP_IRQ_CLEAR, 1);
		iwr(c, CSID_IRQ_CMD, 1);
		if (hw) {
			iwr(c, CSID_TOP_IRQ_MASK, 1);
			iwr(c, CSID_IRQ_CMD, 1);
		}
		iwr(c, CSID_RST_STROBES, hw ? 0x1eu : 0x1u);
		if (!hw) {
			iwr(c, CSID_TOP_IRQ_MASK, 1);
			iwr(c, CSID_IRQ_CMD, 1);
		}
		if (!iwait_bits(c, CSID_TOP_IRQ_STATUS, 1u, 1u, 100000)) {
			printf("NAMI IFE: CSID0 %s reset timeout (top irq %#x)\n",
			    hw ? "hw" : "reg", ird(c, CSID_TOP_IRQ_STATUS));
			return false;
		}
		iwr(c, CSID_TOP_IRQ_CLEAR, 1);
		iwr(c, CSID_IRQ_CMD, 1);
	}
	if (nami_ife_dbg) {
		printf("NAMI IFE: CSID0 reset (version %#x)\n", ird(c, CSID_HW_VERSION));
	}
	return true;
}

static bool
csid0_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height)
{
	vm_offset_t c = ife.csid0;
	/*
	 * CSID175_200 IPP_CFG0 (0x200) (verified against cam_ife_csid.ko cam_ife_csid_init_hw):
	 *   [26:22] VC, [21:16] DT (0x2b = RAW10), [15:12] decode_format (2 = MIPI RAW10 -> 10-bit),
	 *   [7] ipp_pix_sel (ipp_reg_offset+0x94 = 7), [1:0] 0x3, [31] pipe_en.
	 *   IPP_CFG1 (0x204) |= 0x2.
	 */
	uint32_t ipp_cfg0 = (vc << 22) | (RAW10_DT << 16) | (2u << 12) | (1u << 7) | 0x3u;

	iwr(c, CSID_RX_CFG0, (lanes - 1u) | (lane_cfg << 4) | ((uint32_t)(phy < 0 ? 0 : (phy & 3)) << 20));
	iwr(c, CSID_RX_CFG1, (1u << 6) | 1u);
	if (phy >= 0) {
		iwr(c, CSID_RX_IRQ_MASK, 0x0fffffffu);
	} else {
		/* Internal TPG for standalone "c 24" self-test */
		iwr(c, CSID_TPG_VC_CFG0, (1u << 10) | vc);
		iwr(c, CSID_TPG_VC_CFG1, (0x3ffu << 12) | 0x740u);
		iwr(c, CSID_TPG_LFSR_SEED, 0x12345678u);
		iwr(c, CSID_TPG_DT0_CFG0, (width << 16) | height);
		iwr(c, CSID_TPG_DT0_CFG1, RAW10_DT);
		iwr(c, CSID_TPG_DT0_CFG2, (2u << 16) | 0x8u);
		iwr(c, CSID_TPG_COLOR_BARS, 1u << 5);
		iwr(c, CSID_TPG_COMMON_GEN, 0);
	}

	iwr(c, CSID_IPP_CFG0, ipp_cfg0);
	iwr(c, CSID_IPP_CFG1, ird(c, CSID_IPP_CFG1) | 0x2u);
	iwr(c, CSID_IPP_FRM_DROP_PER, 1);
	iwr(c, CSID_IPP_FRM_DROP_PAT, 0);
	iwr(c, CSID_IPP_IRQ_SUB_PER, 1);
	iwr(c, CSID_IPP_IRQ_SUB_PAT, 0);
	iwr(c, CSID_IPP_H_CROP, 0);
	iwr(c, CSID_IPP_V_CROP, 0);
	iwr(c, CSID_IPP_PIX_DROP_PAT, 0);
	iwr(c, CSID_IPP_PIX_DROP_PER, 1);
	iwr(c, CSID_IPP_LINE_DROP_PAT, 0);
	iwr(c, CSID_IPP_LINE_DROP_PER, 1);
	iwr(c, CSID_IPP_CTRL, 0);
	return true;
}

static void
csid0_start_ipp(void)
{
	vm_offset_t c = ife.csid0;
	iwr(c, CSID_IPP_CFG0, ird(c, CSID_IPP_CFG0) | (1u << 31));
	iwr(c, CSID_IPP_CTRL, 1);       /* resume at frame boundary */
	iwr(c, CSID_IPP_IRQ_MASK, 0x7eu);
	ife.csid_on = true;
}

/* ---- IFE0 IQ stage writers ---- */
static void
ife0_write_bls(uint32_t black10)
{
	/*
	 * Titan 175 BLS12 (0x6b0..0x6b8): 14-bit pipeline (RAW10 << 4).
	 *   0x6b0: [13:0] blackLevelOffset, [31:15] Q11 scale = round(2048 * 16384 / (16384 - b14))
	 *   0x6b4: [13:0] / [29:16] per-channel delta offsets (Gr/Gb)
	 *   0x6b8: [13:0] / [29:16] per-channel delta offsets (R/B)
	 * Verified against SM7250 Titan 175 BLS12 scale format (2048 = 1.0 in Q11).
	 */
	uint32_t b14 = (black10 & 0x3ffu) << 4;
	if (b14 > 4096u) b14 = 4096u;
	uint32_t denom = 16384u - b14;
	uint32_t scale = (uint32_t)(((uint64_t)16384u * 2048u + (denom / 2u)) / denom);
	if (scale > 0xffffu) scale = 0xffffu;

	iwr(ife.ife0, IFE_BLS_BASE + 0x0, (b14 & 0x3fffu) | ((scale & 0x1ffffu) << 15));
	iwr(ife.ife0, IFE_BLS_BASE + 0x4, 0);
	iwr(ife.ife0, IFE_BLS_BASE + 0x8, 0);
}

static void
ife0_write_wb(uint32_t wb_r, uint32_t wb_g, uint32_t wb_b)
{
	/*
	 * WB12 (0x6fc..0x708): Q7 gains (128 = 1.0, 12-bit unsigned) in Titan G/B/R channel order.
	 * Userspace passes 256 = 1.0.
	 */
	uint32_t g = (wb_g ? (wb_g + 1u) >> 1 : 128u);
	uint32_t b = (wb_b ? (wb_b + 1u) >> 1 : 128u);
	uint32_t r = (wb_r ? (wb_r + 1u) >> 1 : 128u);
	if (g > 0xfffu) g = 0xfffu;
	if (b > 0xfffu) b = 0xfffu;
	if (r > 0xfffu) r = 0xfffu;

	iwr(ife.ife0, IFE_WB_BASE + 0x0, (g & 0xfffu) | ((b & 0xfffu) << 16));
	iwr(ife.ife0, IFE_WB_BASE + 0x4, r & 0xfffu);
	iwr(ife.ife0, IFE_WB_BASE + 0x8, 0);
	iwr(ife.ife0, IFE_WB_BASE + 0xc, 0);
}

static void
ife0_write_ccm(const int32_t ccm_rgb[9])
{
	/*
	 * CC12 (0x760..0x790): 9 signed 12-bit coeffs in G, B, R row & column order, 3 offsets (0),
	 * and Q-factor word at +0x30 (q in 0..3 -> unity = 128 << q).
	 * Userspace ccm_rgb[row*3 + col] is R=0, G=1, B=2 with 4096 = 1.0.
	 */
	static const unsigned map[3] = { 1, 2, 0 }; /* Titan {G, B, R} -> RGB {1, 2, 0} */
	int32_t gbr[9];
	int32_t max_abs = 0;
	for (unsigned r = 0; r < 3; r++) {
		for (unsigned c = 0; c < 3; c++) {
			int32_t v = ccm_rgb[map[r] * 3 + map[c]];
			gbr[r * 3 + c] = v;
			int32_t a = v < 0 ? -v : v;
			if (a > max_abs) max_abs = a;
		}
	}

	/* Choose highest Q-factor (3=Q10 -> 0=Q7) where all entries fit signed 12-bit [-2048..2047] */
	uint32_t q = 3;
	while (q > 0 && ((int64_t)max_abs * (128 << q) + 2048) / 4096 > 2040) {
		q--;
	}
	int32_t unity = 128 << q;
	for (unsigned i = 0; i < 9; i++) {
		int64_t scaled = (int64_t)gbr[i] * unity;
		int32_t cval = (int32_t)((scaled >= 0 ? scaled + 2048 : scaled - 2048) / 4096);
		if (cval > 2047) cval = 2047;
		if (cval < -2048) cval = -2048;
		uint32_t u = (uint32_t)cval & 0xfffu;
		/* CC12 packs dual matrices ([11:0] and [27:16]); populate both identically */
		iwr(ife.ife0, IFE_CC_BASE + i * 4u, u | (u << 16));
	}
	iwr(ife.ife0, IFE_CC_BASE + 0x24u, 0);
	iwr(ife.ife0, IFE_CC_BASE + 0x28u, 0);
	iwr(ife.ife0, IFE_CC_BASE + 0x2cu, 0);
	iwr(ife.ife0, IFE_CC_BASE + 0x30u, (q & 3u) | ((q & 3u) << 16));
}

static void
ife0_dmi_write_bank(uint32_t bank, const uint32_t *words, uint32_t count)
{
	iwr(ife.ife0, IFE_DMI_CFG, DMI_AUTO_INC | (bank & 0xffu));
	iwr(ife.ife0, IFE_DMI_ADDR, 0);
	for (uint32_t i = 0; i < count; i++) {
		iwr(ife.ife0, IFE_DMI_DATA_HI, 0);
		iwr(ife.ife0, IFE_DMI_DATA_LO, words[i]);
	}
	uint32_t end_addr = ird(ife.ife0, IFE_DMI_ADDR);
	iwr(ife.ife0, IFE_DMI_CFG, 0);
	if (nami_ife_dbg && bank <= (DMI_BANK_GAMMA_R0 + 1u)) {
		printf("NAMI IFE: dmi bank %#x wrote %u words -> addr %#x\n", bank, count, end_addr);
	}
}

static void
ife0_write_gamma(const uint16_t knots[NAMI_IFE_GAMMA_KNOTS])
{
	/*
	 * Gamma16 DMI LUT: 64 piecewise-linear entries per channel (R/G/B) in ping-pong banks.
	 * Each 32-bit word packs 10-bit base [9:0] and signed 10-bit delta [19:10].
	 */
	uint32_t lut[64];
	for (unsigned i = 0; i < 64; i++) {
		int32_t y0 = knots[i] > 1023u ? 1023 : (int32_t)knots[i];
		int32_t y1 = knots[i + 1] > 1023u ? 1023 : (int32_t)knots[i + 1];
		int32_t d = y1 - y0;
		if (d > 511) d = 511;
		if (d < -512) d = -512;
		lut[i] = ((uint32_t)y0 & 0x3ffu) | (((uint32_t)d & 0x3ffu) << 10);
	}
	uint32_t next_bank = ife.gamma_bank ^ 1u;
	ife0_dmi_write_bank(DMI_BANK_GAMMA_R0 + next_bank, lut, 64);
	ife0_dmi_write_bank(DMI_BANK_GAMMA_G0 + next_bank, lut, 64);
	ife0_dmi_write_bank(DMI_BANK_GAMMA_B0 + next_bank, lut, 64);
	ife.gamma_bank = next_bank;
	iwr(ife.ife0, IFE_GAMMA_CFG, next_bank ? 0x7u : 0x0u);
}

static void
ife0_write_lsc(const uint16_t mesh[4][NAMI_IFE_LSC_H][NAMI_IFE_LSC_W])
{
	/*
	 * Titan 175 LSC34 (0x6bc..0x6e4, 11 regs + 2 DMI banks of 221 dwords = 17x13 knots):
	 *   DMI GR bank (0x0e / 0x12): [12:0] = R,  [25:13] = Gr  (Q10: 1024 = 1.0)
	 *   DMI BG bank (0x0f / 0x13): [12:0] = B,  [25:13] = Gb  (Q10: 1024 = 1.0)
	 * Userspace sends R=0, Gr=1, Gb=2, B=3 in Q12 (4096 = 1.0).
	 */
	uint32_t half_w = ife.width / 2u;
	uint32_t half_h = ife.height / 2u;
	if (half_w < 16u || half_h < 12u) {
		return;
	}

	uint32_t mesh_x = NAMI_IFE_LSC_W - 1u;  /* 16 */
	uint32_t mesh_y = NAMI_IFE_LSC_H - 1u;  /* 12 */
	uint32_t interp = 4u;
	uint32_t sub_w = 0, sub_h = 0, blk_w = 0, blk_h = 0, extra_x = 0, extra_y = 0;

	while (true) {
		if (interp == 0u) {
			break;
		}
		interp--;
		uint32_t mask = (1u << interp) - 1u;
		sub_w = (((half_w - 1u) + mesh_x) / mesh_x + mask) >> interp;
		sub_h = (((half_h - 1u) + mesh_y) / mesh_y + mask) >> interp;
		blk_w = sub_w << interp;
		blk_h = sub_h << interp;
		extra_x = blk_w * mesh_x - half_w;
		extra_y = blk_h * mesh_y - half_h;
		if (blk_w < 18u || blk_h < 9u || sub_w < 9u || sub_h < 9u) {
			continue;
		}
		if (extra_x >= blk_w || extra_y >= blk_h) {
			continue;
		}
		uint32_t ox = (extra_x + 1u) / 2u;
		if (blk_w - ox < 18u || sub_w - (ox % sub_w) < 9u) {
			continue;
		}
		break;
	}
	if (sub_w < 9u) sub_w = 9u;
	if (sub_h < 9u) sub_h = 9u;
	if (blk_w < 18u) blk_w = 18u;
	if (blk_h < 9u) blk_h = 9u;

	uint32_t ox = (extra_x + 1u) / 2u;
	uint32_t oy = (extra_y + 1u) / 2u;
	uint32_t sub_cnt = 1u << interp;
	uint32_t init_sub_x = (ox / sub_w) & (sub_cnt - 1u);
	uint32_t init_sub_y = (oy / sub_h) & (sub_cnt - 1u);
	uint32_t init_bx = (ox / sub_w) / sub_cnt;
	uint32_t init_by = (oy / sub_h) / sub_cnt;
	uint32_t init_dx = ox % sub_w;
	uint32_t init_dy = oy % sub_h;
	uint32_t inv_sub_w = (1u << 20) / sub_w;
	uint32_t inv_sub_h = (1u << 20) / sub_h;

	uint32_t gr_lut[NAMI_IFE_LSC_H * NAMI_IFE_LSC_W];
	uint32_t bg_lut[NAMI_IFE_LSC_H * NAMI_IFE_LSC_W];
	for (uint32_t y = 0; y < NAMI_IFE_LSC_H; y++) {
		for (uint32_t x = 0; x < NAMI_IFE_LSC_W; x++) {
			uint32_t r  = ((uint32_t)mesh[0][y][x] + 2u) >> 2;
			uint32_t gr = ((uint32_t)mesh[1][y][x] + 2u) >> 2;
			uint32_t gb = ((uint32_t)mesh[2][y][x] + 2u) >> 2;
			uint32_t b  = ((uint32_t)mesh[3][y][x] + 2u) >> 2;
			if (r  > 0x1fffu) r  = 0x1fffu;
			if (gr > 0x1fffu) gr = 0x1fffu;
			if (gb > 0x1fffu) gb = 0x1fffu;
			if (b  > 0x1fffu) b  = 0x1fffu;
			uint32_t idx = y * NAMI_IFE_LSC_W + x;
			gr_lut[idx] = (r & 0x1fffu) | ((gr & 0x1fffu) << 13);
			bg_lut[idx] = (b & 0x1fffu) | ((gb & 0x1fffu) << 13);
		}
	}

	uint32_t next_bank = ife.lsc_bank ^ 1u;
	uint32_t n = NAMI_IFE_LSC_H * NAMI_IFE_LSC_W;
	ife0_dmi_write_bank(next_bank ? DMI_BANK_LSC_GR1 : DMI_BANK_LSC_GR0, gr_lut, n);
	ife0_dmi_write_bank(next_bank ? DMI_BANK_LSC_BG1 : DMI_BANK_LSC_BG0, bg_lut, n);
	ife.lsc_bank = next_bank;

	uint32_t r0 = ((next_bank & 1u) << 16) | (((mesh_x - 1u) & 0x3fu) << 18) | (((mesh_y - 1u) & 0x3fu) << 24);
	uint32_t r_blk = ((blk_w - 1u) & 0x7ffu) | (((blk_h - 1u) & 0x3ffu) << 16);
	uint32_t r_subh = ((sub_h - 1u) & 0x3ffu) | ((inv_sub_h & 0x1ffffu) << 12) | ((interp & 3u) << 30);
	uint32_t r_subw = ((sub_w - 1u) & 0x7ffu) | ((inv_sub_w & 0x1ffffu) << 12);
	uint32_t r_init0 = (init_bx & 0x3fu) | ((init_by & 0x3fu) << 6) | (((inv_sub_h * init_dy) & 0xfffffu) << 12);
	uint32_t r_init1 = (init_dx & 0x7ffu) | ((init_dy & 0x3ffu) << 12) |
	    ((init_sub_x & 7u) << 24) | ((init_sub_y & 7u) << 28);

	iwr(ife.ife0, IFE_LSC_BASE + 0x00u, r0);
	iwr(ife.ife0, IFE_LSC_BASE + 0x04u, r_blk);
	iwr(ife.ife0, IFE_LSC_BASE + 0x08u, r_subh);
	iwr(ife.ife0, IFE_LSC_BASE + 0x0cu, r_subw);
	iwr(ife.ife0, IFE_LSC_BASE + 0x10u, r_blk);
	iwr(ife.ife0, IFE_LSC_BASE + 0x14u, r_subh);
	iwr(ife.ife0, IFE_LSC_BASE + 0x18u, r_subw);
	iwr(ife.ife0, IFE_LSC_BASE + 0x1cu, r_init0);
	iwr(ife.ife0, IFE_LSC_BASE + 0x20u, r_init1);
	iwr(ife.ife0, IFE_LSC_BASE + 0x24u, r_init0);
	iwr(ife.ife0, IFE_LSC_BASE + 0x28u, r_init1);
	if (nami_ife_dbg) {
		printf("NAMI IFE: LSC34 bank %u (%ux%u blk %ux%u sub %ux%u interp %u init %u/%u)\n",
		    next_bank, ife.width, ife.height, blk_w, blk_h, sub_w, sub_h, interp, init_dx, init_dy);
	}
}

static void
ife0_write_cst_bt601_full(void)
{
	/*
	 * CST12 (0xf30..0xf5c): full-range BT.601 / sRGB (420f) 10-bit RGB(G,B,R) -> YCbCr.
	 * Verified against Titan 175 hardware defaults.
	 */
	static const uint32_t cst[12] = {
		0x00750259u, 0x00000132u, 0x00000000u, 0x03ff0000u, /* Y:  0.587G + 0.114B + 0.299R */
		0x01fe1eaeu, 0x00001f54u, 0x02000000u, 0x03ff0000u, /* Cb:-0.331G + 0.500B - 0.169R + 512 */
		0x1fad1e55u, 0x000001feu, 0x02000000u, 0x03ff0000u, /* Cr:-0.419G - 0.081B + 0.500R + 512 */
	};
	for (unsigned i = 0; i < 12; i++) {
		iwr(ife.ife0, IFE_CST_BASE + i * 4u, cst[i]);
	}
}

static void
ife0_write_mnds_plane(uint32_t base, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h)
{
	/*
	 * Titan 175 MNDS16 (11 regs per plane, verified against camera.lito.so camxifemnds16titan17x):
	 *   +0x00 cfg:                [0] h_en, [1] v_en (0x3 for 1:1 and downscaling)
	 *   +0x04 horizontalSize:     [13:0] in_w-1, [29:16] out_w-1
	 *   +0x08 horizontalPhase:    [21:0] (in_w << (14 + q)) / out_w, [29:28] q (0..3)
	 *   +0x0c horizontalStripe0:  0 (single-stripe)
	 *   +0x10 horizontalStripe1:  0
	 *   +0x14 horizontalPadding:  [13:0] in_w-1
	 *   +0x18 verticalSize:       [13:0] in_h-1, [29:16] out_h-1
	 *   +0x1c verticalPhase:      [21:0] (in_h << (14 + q)) / out_h, [29:28] q (0..3)
	 *   +0x20 verticalStripe0:    0
	 *   +0x24 verticalStripe1:    0
	 *   +0x28 verticalPadding:    [13:0] in_h-1
	 */
	uint32_t qh = 0, qv = 0;
	while (qh < 3u && in_w > (out_w << (qh + 1u))) {
		qh++;
	}
	while (qv < 3u && in_h > (out_h << (qv + 1u))) {
		qv++;
	}
	uint32_t h_step = (uint32_t)(((uint64_t)in_w << (14u + qh)) / out_w);
	uint32_t v_step = (uint32_t)(((uint64_t)in_h << (14u + qv)) / out_h);
	iwr(ife.ife0, base + 0x00u, 0x3u);
	iwr(ife.ife0, base + 0x04u, ((out_w - 1u) << 16) | ((in_w - 1u) & 0x3fffu));
	iwr(ife.ife0, base + 0x08u, (qh << 28) | (h_step & 0x3fffffu));
	iwr(ife.ife0, base + 0x0cu, 0);
	iwr(ife.ife0, base + 0x10u, 0);
	iwr(ife.ife0, base + 0x14u, (in_w - 1u) & 0x3fffu);
	iwr(ife.ife0, base + 0x18u, ((out_h - 1u) << 16) | ((in_h - 1u) & 0x3fffu));
	iwr(ife.ife0, base + 0x1cu, (qv << 28) | (v_step & 0x3fffffu));
	iwr(ife.ife0, base + 0x20u, 0);
	iwr(ife.ife0, base + 0x24u, 0);
	iwr(ife.ife0, base + 0x28u, (in_h - 1u) & 0x3fffu);
}

static void
ife0_apply_dirty_params(struct nami_ife_params *p)
{
	if (!p) {
		return;
	}
	if (p->wb_dirty) {
		ife0_write_wb(p->wb_r, p->wb_g, p->wb_b);
		p->wb_dirty = false;
	}
	if (p->ccm_dirty && p->ccm_valid) {
		ife0_write_ccm(p->ccm);
		p->ccm_dirty = false;
	}
	if (p->gamma_dirty && p->gamma_valid) {
		ife0_write_gamma(p->gamma);
		p->gamma_dirty = false;
	}
	if (p->lsc_dirty) {
		if (p->lsc_valid) {
			ife0_write_lsc(p->lsc);
			if (!ife.lsc_on) {
				ife.lsc_on = true;
				ife.lens_en |= LENS_EN_LSC;
				if (ife.ife_on) {
					iwr(ife.ife0, IFE_MODULE_LENS_EN, ife.lens_en);
				}
			}
		} else if (ife.lsc_on) {
			ife.lsc_on = false;
			ife.lens_en &= ~LENS_EN_LSC;
			if (ife.ife_on) {
				iwr(ife.ife0, IFE_MODULE_LENS_EN, ife.lens_en);
			}
		}
		p->lsc_dirty = false;
	}
}

bool
nami_ife_lsc_active(void)
{
	return ife.ife_on && ife.lsc_on;
}

/* ---- Bus Ver2 WM configuration for NV12 (WM3 Y + WM4 CbCr) ---- */
static void
ife0_config_wm(uint32_t wm, uint32_t pa, uint32_t width_bytes, uint32_t height, uint32_t stride, uint32_t packer)
{
	vm_offset_t f = ife.ife0;
	iwr(f, WM_BURST_LIMIT(wm), 0xfu);
	iwr(f, WM_WIDTH(wm), width_bytes);
	iwr(f, WM_HEIGHT(wm), height);
	iwr(f, WM_PACKER(wm), packer);
	iwr(f, WM_STRIDE(wm), stride);
	iwr(f, WM_FRAMEDROP_PERIOD(wm), 0);
	iwr(f, WM_FRAMEDROP_PATTERN(wm), 1);
	iwr(f, WM_IRQ_SUB_PERIOD(wm), 0);
	iwr(f, WM_IRQ_SUB_PATTERN(wm), 1);
	iwr(f, WM_IMAGE_ADDR(wm), pa);
	iwr(f, WM_FRAME_INC(wm), stride * height);
	iwr(f, WM_CFG(wm), 1u); /* line mode */
}

bool
nami_ife_start(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc,
    uint32_t width, uint32_t height, uint32_t bayer, uint32_t black,
    uint32_t y_pa, uint32_t uv_pa, uint32_t stride, struct nami_ife_params *params)
{
	if (!ife.csid0 || !ife.ife0 || (width & 1u) || (height & 1u)) {
		return false;
	}
	ife.width = width;
	ife.height = height;
	ife.stride = stride;
	ife.wm_done_seen = 0;
	ife.sof_cnt = 0;
	ife.done_cnt = 0;
	ife.gamma_bank = 0;
	ife.lsc_bank = 0;
	ife.lsc_on = false;
	ife.lens_en = 0;

	if (!csid0_reset() || !csid0_config(phy, lanes, lane_cfg, vc, width, height)) {
		return false;
	}

	vm_offset_t f = ife.ife0;
	uint32_t hw_ver = ird(f, IFE_HW_VERSION);
	ife.hw = ife_lookup_hw(hw_ver);
	iwr(f, IFE_IRQ_MASK0, IFE_IRQ0_RESET_ACK);
	iwr(f, IFE_GLOBAL_RESET, 0x3f9fu);
	if (!iwait_bits(f, IFE_IRQ_STATUS0, IFE_IRQ0_RESET_ACK, IFE_IRQ0_RESET_ACK, 100000)) {
		printf("NAMI IFE: IFE0 reset timeout (irq0 %#x)\n", ird(f, IFE_IRQ_STATUS0));
		iwr(ife.csid0, CSID_RX_CFG0, 0);
		nami_ife_stop();
		return false;
	}
	iwr(f, IFE_IRQ_CLEAR0, 0xffffffffu);
	iwr(f, IFE_IRQ_CLEAR1, 0xffffffffu);
	iwr(f, IFE_IRQ_GLOBAL_CLEAR, 1);

	/* Un-gate pixel pipeline module clocks before configuring blocks */
	iwr(f, IFE_CGC_OVD_LENS, 0xffffffffu);
	iwr(f, IFE_CGC_OVD_STATS, 0xffffffffu);
	iwr(f, IFE_CGC_OVD_COLOR, 0xffffffffu);
	iwr(f, IFE_CGC_OVD_ZOOM, 0xffffffffu);

	/*
	 * CORE_CFG (0x0050): [1:0] Bayer pattern (0=RGGB, 1=GRBG, 2=BGGR, 3=GBRG).
	 * redwood_camera_frame bayer: 0=RGGB, 1=GRBG, 2=GBRG, 3=BGGR.
	 */
	uint32_t cfa = (bayer == 2u) ? 3u : (bayer == 3u) ? 2u : (bayer & 3u);
	iwr(f, IFE_CORE_CFG, cfa);

	/*
	 * CAMIF (vfe175_130 / camxifecamiftitan17x):
	 *   0x47c CFG       = 0x004000c0 (vfe_output_en + timing defaults, bit 5 PDAF skip off)
	 *   0x488 LINE_SKIP = 0 (PDAF lineSkip mask)
	 *   0x48c PIX_SKIP  = 0 (PDAF pixelSkip mask)
	 *   0x490 SUBSAMPLE = 0x0f0f (no drop)
	 *   0x49c IRQ_SUB   = 0x1
	 *   0xce4 RAW_CROP_W = (first_pixel << 16) | last_pixel
	 *   0xce8 RAW_CROP_H = (first_line  << 16) | last_line
	 */
	iwr(f, IFE_CAMIF_CFG, 0x004000c0u);
	iwr(f, IFE_CAMIF_LINE_SKIP, 0);
	iwr(f, IFE_CAMIF_PIXEL_SKIP, 0);
	iwr(f, IFE_CAMIF_SUBSAMPLE, 0x0f0fu);
	iwr(f, IFE_CAMIF_IRQ_SUB_PAT, 0x1u);
	iwr(f, IFE_CAMIF_RAW_CROP_W, (0u << 16) | ((width - 1u) & 0x3fffu));
	iwr(f, IFE_CAMIF_RAW_CROP_H, (0u << 16) | ((height - 1u) & 0x3fffu));
	iwr(f, IFE_CAMIF_EPOCH_IRQ, ((height / 2u) << 16) | 0x14u);

	/* Pixel pipeline stages */
	ife0_write_bls(black);
	iwr(f, IFE_DEMOSAIC_CFG, 0x100u);
	iwr(f, IFE_DEMOSAIC_INTERP + 0x0, 0x8000u);
	iwr(f, IFE_DEMOSAIC_INTERP + 0x4, 0x08000066u);
	ife0_write_cst_bt601_full();

	/* Full Y (1:1) & Full CbCr (4:2:0) MNDS + 10-bit -> 8-bit Round/Clamp (shift 2 = 0x10) */
	ife0_write_mnds_plane(ife.hw->mnds_full_y, width, height, width, height);
	ife0_write_mnds_plane(ife.hw->mnds_full_c, width, height, width / 2u, height / 2u);

	iwr(f, IFE_FULL_Y_CROP_H, (0u << 16) | ((width - 1u) & 0x3fffu));
	iwr(f, IFE_FULL_Y_CROP_V, (0u << 16) | ((height - 1u) & 0x3fffu));
	iwr(f, IFE_FULL_C_CROP_H, (0u << 16) | (((width / 2u) - 1u) & 0x3fffu));
	iwr(f, IFE_FULL_C_CROP_V, (0u << 16) | (((height / 2u) - 1u) & 0x3fffu));

	iwr(f, ife.hw->full_y_clamp, 0x0ff00000u);
	iwr(f, ife.hw->full_y_round, 0x16u);    /* [5:3]=2 (10b->8b shift), [2:0]=6 (round Y) */

	iwr(f, ife.hw->full_c_clamp, 0x0ff00000u);
	iwr(f, ife.hw->full_c_round, 0x17u);    /* [5:3]=2 (10b->8b shift), [2:0]=7 (round C) */

	/* DEMUX (0x560..0x578): mandatory pixel-path input gate on Titan 175 (vfe175_130).
	 * Unity Q10 gains (0x0400 = 1.0); even/odd cfg defaults from Titan 175. */
	iwr(f, IFE_DEMUX_BASE + 0x00u, 0x1u);
	iwr(f, IFE_DEMUX_BASE + 0x04u, 0x04000400u);
	iwr(f, IFE_DEMUX_BASE + 0x08u, 0x04000400u);
	iwr(f, IFE_DEMUX_BASE + 0x0cu, 0x04000400u);
	iwr(f, IFE_DEMUX_BASE + 0x10u, 0x04000400u);
	iwr(f, IFE_DEMUX_BASE + 0x14u, 0xc9u);
	iwr(f, IFE_DEMUX_BASE + 0x18u, 0xacu);

	/* Apply WB, CCM, Gamma, LSC (marks all dirty on first start) */
	if (params) {
		params->wb_dirty = true;
		params->ccm_dirty = true;
		params->gamma_dirty = true;
		params->lsc_dirty = true;
		ife0_apply_dirty_params(params);
	} else {
		struct nami_ife_params defp;
		nami_ife_params_init(&defp);
		ife0_apply_dirty_params(&defp);
	}

	/* Enable active pixel pipeline blocks */
	uint32_t lens_en = LENS_EN_DEMUX | (ife.lsc_on ? LENS_EN_LSC : 0u) | LENS_EN_BLS | LENS_EN_DEMOSAIC;
	ife.lens_en = lens_en;
	uint32_t color_en = COLOR_EN_CC | COLOR_EN_GAMMA;
	uint32_t zoom_en = ZOOM_EN_CST | ZOOM_EN_MNDS_FULL_Y | ZOOM_EN_MNDS_FULL_C;
	uint32_t rcc_en = RCC_EN_ROUND | RCC_EN_CLAMP;
	uint32_t wm_y = ife.hw->wm_full_y, wm_c = ife.hw->wm_full_c;
	iwr(f, IFE_MODULE_LENS_EN, lens_en);
	iwr(f, IFE_MODULE_STATS_EN, 0);
	iwr(f, IFE_MODULE_COLOR_EN, color_en);
	iwr(f, IFE_MODULE_ZOOM_EN, zoom_en);
	iwr(f, ife.hw->full_y_rcc_en, rcc_en);
	iwr(f, ife.hw->full_c_rcc_en, rcc_en);
	iwr(f, IFE_FLUSH_HALT_CFG, 0xaaaa0001u);

	/* Bus Ver2 setup: WM3 (Y) + WM4 (CbCr) in composite group 0 */
	iwr(f, BUS_PERF_CFG, 0x82u);
	iwr(f, BUS_ADDR_SYNC_FRAME_HDR, 0);
	iwr(f, BUS_CGC_OVD, 0xfffffu);
	iwr(f, BUS_TEST_CTRL, 0);
	uint32_t wm_mask = (1u << wm_y) | (1u << wm_c);
	iwr(f, BUS_ADDR_SYNC_NO_SYNC, 0xffffffu);
	iwr(f, BUS_COMP_GROUP_0, wm_mask);
	ife0_config_wm(wm_y, y_pa, width, height, stride, WM_PACKER_PLAIN8);
	ife0_config_wm(wm_c, uv_pa, width, height / 2u, stride, WM_PACKER_PLAIN8);

	iwr(f, BUS_IRQ_CLEAR0, 0xffffffffu);
	iwr(f, BUS_IRQ_CLEAR1, 0xffffffffu);
	iwr(f, BUS_IRQ_GLOBAL_CLEAR, 1);
	iwr(f, BUS_IRQ_MASK1, wm_mask);

	iwr(f, IFE_IRQ_CLEAR0, 0xffffffffu);
	iwr(f, IFE_IRQ_CLEAR1, 0xffffffffu);
	iwr(f, IFE_IRQ_GLOBAL_CLEAR, 1);
	iwr(f, IFE_IRQ_MASK0, IFE_IRQ0_CAMIF_SOF);

	/* Arm CAMIF (0x4 = enable) + latch first frame configuration, then enable CSID IPP */
	iwr(f, IFE_CAMIF_CMD, 0x4u);
	iwr(f, IFE_REG_UPDATE, IFE_RUP_CAMIF);
	iwr(f, IFE_CAMIF_DEBUG, ird(f, IFE_CAMIF_DEBUG) | 1u);
	csid0_start_ipp();
	ife.ife_on = true;

	printf("NAMI IFE: IFE0 NV12 started (%ux%u stride %u cfa %u, hw %#x bus %#x)\n",
	    width, height, stride, cfa, ird(f, IFE_HW_VERSION), ird(f, BUS_HW_VERSION));
	return true;
}

void
nami_ife_queue_frame(uint32_t y_pa, uint32_t uv_pa, struct nami_ife_params *params)
{
	if (!ife.ife_on) {
		return;
	}
	ife0_apply_dirty_params(params);
	iwr(ife.ife0, WM_IMAGE_ADDR(WM_FULL_Y), y_pa);
	iwr(ife.ife0, WM_IMAGE_ADDR(WM_FULL_C), uv_pa);
	iwr(ife.ife0, IFE_REG_UPDATE, IFE_RUP_CAMIF);
}

uint32_t
nami_ife_poll_events(void)
{
	if (!ife.ife_on) {
		return 0;
	}
	uint32_t top = ird(ife.ife0, IFE_IRQ_STATUS0);
	uint32_t bus = ird(ife.ife0, BUS_IRQ_STATUS1);
	uint32_t ev = 0;

	if (top & IFE_IRQ0_CAMIF_SOF) {
		iwr(ife.ife0, IFE_IRQ_CLEAR0, IFE_IRQ0_CAMIF_SOF);
		iwr(ife.ife0, IFE_IRQ_GLOBAL_CLEAR, 1);
		ife.sof_cnt++;
		ev |= NAMI_IFE_EVT_SOF;
	}
	uint32_t wms = bus & (BUS_IRQ1_WM3_DONE | BUS_IRQ1_WM4_DONE);
	if (wms) {
		iwr(ife.ife0, BUS_IRQ_CLEAR1, wms);
		iwr(ife.ife0, BUS_IRQ_GLOBAL_CLEAR, 1);
		ife.wm_done_seen |= wms;
		if ((ife.wm_done_seen & (BUS_IRQ1_WM3_DONE | BUS_IRQ1_WM4_DONE)) ==
		    (BUS_IRQ1_WM3_DONE | BUS_IRQ1_WM4_DONE)) {
			ife.wm_done_seen = 0;
			ife.done_cnt++;
			ev |= NAMI_IFE_EVT_DONE;
		}
	}
	return ev;
}

void
nami_ife_halt(uint32_t frame_ms)
{
	if (!ife.ife_on) {
		return;
	}
	uint32_t wait_ms = 2u * frame_ms + 20u;
	for (uint32_t t = 0; t < wait_ms; t++) {
		if ((ird(ife.ife0, BUS_IRQ_STATUS1) & (BUS_IRQ1_WM3_DONE | BUS_IRQ1_WM4_DONE)) != 0) {
			break;
		}
		IOSleep(1);
	}
	iwr(ife.ife0, IFE_IRQ_CLEAR0, IFE_IRQ0_CAMIF_SOF);
	iwr(ife.ife0, IFE_IRQ_GLOBAL_CLEAR, 1);
	iwr(ife.ife0, BUS_IRQ_CLEAR1, BUS_IRQ1_WM3_DONE | BUS_IRQ1_WM4_DONE);
	iwr(ife.ife0, BUS_IRQ_GLOBAL_CLEAR, 1);
	iwr(ife.ife0, WM_CFG(WM_FULL_Y), 0);
	iwr(ife.ife0, WM_CFG(WM_FULL_C), 0);
	iwr(ife.ife0, IFE_CAMIF_CMD, 0);
	iwr(ife.ife0, IFE_REG_UPDATE, IFE_RUP_CAMIF);
	if (ife.csid_on) {
		iwr(ife.csid0, CSID_IPP_CTRL, (ird(ife.csid0, CSID_IPP_CTRL) & ~3u) | 2u);
	}
	for (uint32_t t = 0; t < frame_ms + 20u; t++) {
		if (ird(ife.ife0, IFE_IRQ_STATUS0) & IFE_IRQ0_CAMIF_SOF) {
			break;
		}
		IOSleep(1);
	}
}

void
nami_ife_stop(void)
{
	if (ife.tpg_on && ife.csid0) {
		iwr(ife.csid0, CSID_TPG_CTRL, 0);
		ife.tpg_on = false;
	}
	if (ife.csid_on && ife.csid0) {
		iwr(ife.csid0, CSID_IPP_IRQ_MASK, 0);
		iwr(ife.csid0, CSID_IPP_CTRL, (ird(ife.csid0, CSID_IPP_CTRL) & ~3u) | 2u);
		iwr(ife.csid0, CSID_IPP_CFG0, ird(ife.csid0, CSID_IPP_CFG0) & ~(1u << 31));
		iwr(ife.csid0, CSID_RX_CFG0, 0);
		ife.csid_on = false;
	}
	if (ife.ife_on && ife.ife0) {
		iwr(ife.ife0, WM_CFG(WM_FULL_Y), 0);
		iwr(ife.ife0, WM_CFG(WM_FULL_C), 0);
		iwr(ife.ife0, IFE_CAMIF_CMD, 0);
		iwr(ife.ife0, IFE_REG_UPDATE, IFE_RUP_CAMIF);
		delay(1000);
		ife.ife_on = false;
	}
}

void
nami_ife_show_paths(const char *when)
{
	if (!ife.csid0 || !ife.ife0) {
		return;
	}
	vm_offset_t c = ife.csid0, f = ife.ife0;
	printf("NAMI IFE: %s: CSID0 rx irq %#x pkts %u ecc %#x crc %u; IPP irq %#x status %#x; "
	    "IFE0 irq %#x %#x viol %#x sof %u done %u; bus irq %#x %#x %#x comp %#x isv %#x ccif %#x; WM3 %#x/%#x WM4 %#x/%#x\n",
	    when,
	    ird(c, CSID_RX_IRQ_STATUS), ird(c, CSID_RX_PKTS), ird(c, CSID_RX_ECC), ird(c, CSID_RX_CRC),
	    ird(c, CSID_IPP_IRQ_STATUS), ird(c, CSID_IPP_STATUS),
	    ird(f, IFE_IRQ_STATUS0), ird(f, IFE_IRQ_STATUS1), ird(f, IFE_VIOLATION_STATUS),
	    ife.sof_cnt, ife.done_cnt,
	    ird(f, BUS_IRQ_STATUS0), ird(f, BUS_IRQ_STATUS1), ird(f, BUS_IRQ_STATUS2),
	    ird(f, BUS_COMP_ERROR), ird(f, BUS_IMAGE_SIZE_VIOL), ird(f, BUS_CCIF_VIOL),
	    ird(f, WM_STATUS0(WM_FULL_Y)), ird(f, WM_STATUS1(WM_FULL_Y)),
	    ird(f, WM_STATUS0(WM_FULL_C)), ird(f, WM_STATUS1(WM_FULL_C)));
	printf("NAMI IFE: %s regs: camif_st %#x cmd %#x cfg %#x core %#x en %#x/%#x/%#x rcc %#x/%#x fh %#x; "
	    "WM3 cfg %#x addr %#x %ux%u/%u finc %#x; WM4 cfg %#x addr %#x %ux%u/%u finc %#x\n",
	    when,
	    ird(f, IFE_CAMIF_STATUS), ird(f, IFE_CAMIF_CMD), ird(f, IFE_CAMIF_CFG), ird(f, IFE_CORE_CFG),
	    ird(f, IFE_MODULE_LENS_EN), ird(f, IFE_MODULE_COLOR_EN), ird(f, IFE_MODULE_ZOOM_EN),
	    ird(f, IFE_FULL_Y_RCC_EN), ird(f, IFE_FULL_C_RCC_EN), ird(f, IFE_FLUSH_HALT_CFG),
	    ird(f, WM_CFG(WM_FULL_Y)), ird(f, WM_IMAGE_ADDR(WM_FULL_Y)), ird(f, WM_WIDTH(WM_FULL_Y)),
	    ird(f, WM_HEIGHT(WM_FULL_Y)), ird(f, WM_STRIDE(WM_FULL_Y)), ird(f, WM_FRAME_INC(WM_FULL_Y)),
	    ird(f, WM_CFG(WM_FULL_C)), ird(f, WM_IMAGE_ADDR(WM_FULL_C)), ird(f, WM_WIDTH(WM_FULL_C)),
	    ird(f, WM_HEIGHT(WM_FULL_C)), ird(f, WM_STRIDE(WM_FULL_C)), ird(f, WM_FRAME_INC(WM_FULL_C)));
}

/* Standalone CSID0 TPG -> IFE0 NV12 hardware self-test ("c 24") */
int
nami_ife_tpg_test(vm_offset_t camcc, uint64_t frames_pa, vm_offset_t frames_va)
{
	const uint32_t w = 640, h = 480;
	uint32_t stride, uv_off, total_bytes;
	nami_ife_nv12_layout(w, h, &stride, &uv_off, &total_bytes);

	volatile uint32_t *m = (volatile uint32_t *)frames_va;
	for (uint32_t i = 0; i < total_bytes / 4u; i++) {
		m[i] = 0x5a5a5a5au;
	}
	__asm__ volatile("dsb sy" ::: "memory");

	if (!nami_ife_clocks_up(camcc)) {
		return EIO;
	}
	struct nami_ife_params p;
	nami_ife_params_init(&p);
	if (!nami_ife_start(-1, 4, 0x3210, TPG_VC, w, h, 0, 0,
	    (uint32_t)frames_pa, (uint32_t)(frames_pa + uv_off), stride, &p)) {
		nami_ife_clocks_down();
		return EIO;
	}
	/* Kick CSID0 TPG (same control word as nami_cam.c: payload/color-bar/4-lane/en) */
	iwr(ife.csid0, CSID_TPG_CTRL, (4u << 20) | (0x80u << 8) | (3u << 4) | 7u);
	ife.tpg_on = true;

	bool got_sof = false, got_done = false;
	for (unsigned ms = 0; ms < 500; ms++) {
		uint32_t ev = nami_ife_poll_events();
		if (ev & NAMI_IFE_EVT_SOF) {
			got_sof = true;
		}
		if (ev & NAMI_IFE_EVT_DONE) {
			got_done = true;
			break;
		}
		IOSleep(1);
	}
	nami_ife_show_paths("tpg");
	nami_ife_stop();
	nami_ife_clocks_down();

	uint32_t y_changed = 0, uv_changed = 0;
	const volatile uint32_t *y = (const volatile uint32_t *)frames_va;
	const volatile uint32_t *uv = (const volatile uint32_t *)(frames_va + uv_off);
	for (uint32_t i = 0; i < (stride * h) / 4u; i++) {
		if (y[i] != 0x5a5a5a5au) y_changed++;
	}
	for (uint32_t i = 0; i < (stride * (h / 2u)) / 4u; i++) {
		if (uv[i] != 0x5a5a5a5au) uv_changed++;
	}
	printf("NAMI IFE: TPG %ux%u NV12: sof=%d done=%d y_words=%u/%u uv_words=%u/%u y0=%#x/%#x uv0=%#x/%#x\n",
	    w, h, got_sof ? 1 : 0, got_done ? 1 : 0,
	    y_changed, (stride * h) / 4u, uv_changed, (stride * (h / 2u)) / 4u,
	    y[0], y[80], uv[0], uv[80]);
	if (got_done) {
		const volatile uint8_t *yb = (const volatile uint8_t *)frames_va + 240u * stride;
		const volatile uint8_t *uvb = (const volatile uint8_t *)(frames_va + uv_off) + 120u * stride;
		printf("NAMI IFE: TPG bars(Y/Cb/Cr):");
		for (uint32_t b = 0; b < 8u; b++) {
			uint32_t x = b * 80u + 40u;
			printf(" [%u]=%u/%u/%u", b, yb[x], uvb[x], uvb[x + 1u]);
		}
		printf("\n");
	}
	return got_done ? 0 : ETIMEDOUT;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
