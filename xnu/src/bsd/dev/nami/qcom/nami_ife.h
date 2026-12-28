/*
 * Clean-room Qualcomm SM7250 (Titan 175, vfe175_130 / csid175_200) IFE0 hardware NV12 pixel-path interface
 * for Pixel 5 (redfin) /dev/redwood-camera.
 *
 * Keeps all full-IFE0 register, clock/GDSC, CSID0-IPP, IQ pipeline, and Bus-Ver2 WM3/WM4 logic isolated in
 * nami_ife.c so nami_cam.c stays minimal and easy to maintain.
 */
#ifndef _BSD_DEV_NAMI_IFE_H_
#define _BSD_DEV_NAMI_IFE_H_

#include <stdint.h>
#include <stdbool.h>
#include <mach/vm_types.h>

#define NAMI_IFE_LSC_W         17u
#define NAMI_IFE_LSC_H         13u
#define NAMI_IFE_GAMMA_KNOTS   65u

/* Per-opening colour & format state requested by userspace via /dev/redwood-camera write() */
struct nami_ife_params {
	uint32_t        wb_r, wb_g, wb_b;       /* 256 = 1x */
	int32_t         ccm[9];                 /* 4096 = 1.0, rows R/G/B out, cols R/G/B in */
	uint16_t        gamma[NAMI_IFE_GAMMA_KNOTS]; /* 0..1023 at i/64 */
	uint16_t        lsc[4][NAMI_IFE_LSC_H][NAMI_IFE_LSC_W]; /* R, Gr, Gb, B in 1/4096 */
	bool            ccm_valid;
	bool            gamma_valid;
	bool            lsc_valid;
	bool            wb_dirty;
	bool            ccm_dirty;
	bool            gamma_dirty;
	bool            lsc_dirty;
};

/* Reset per-opening colour parameters to neutral defaults (sRGB gamma, identity CCM, 1x WB) */
void nami_ife_params_init(struct nami_ife_params *p);
void nami_ife_gamma_default(uint16_t out[NAMI_IFE_GAMMA_KNOTS]);

/* Compute tightly packed NV12 plane geometry for width x height (16-byte aligned stride) */
void nami_ife_nv12_layout(uint32_t width, uint32_t height, uint32_t *stride_out,
    uint32_t *uv_off_out, uint32_t *total_bytes_out);

/* Power/clock/MMIO bring-up and teardown for IFE0 + CSID0 (caller already holds sweet_cam_common + SMMU) */
bool nami_ife_clocks_up(vm_offset_t camcc);
void nami_ife_clocks_down(void);

/* Configure CSID0 IPP (phy < 0 = internal TPG) and IFE0 full pixel pipeline -> NV12 (WM3 Y + WM4 CbCr) */
bool nami_ife_start(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc,
    uint32_t width, uint32_t height, uint32_t bayer, uint32_t black,
    uint32_t y_pa, uint32_t uv_pa, uint32_t stride, struct nami_ife_params *params);

/* Program next ping-pong frame buffer pair + latch any dirty WB/CCM/Gamma/LSC on next SOF */
void nami_ife_queue_frame(uint32_t y_pa, uint32_t uv_pa, struct nami_ife_params *params);

/* True when hardware LSC34 lens shading is currently enabled on IFE0 */
bool nami_ife_lsc_active(void);

/* Poll/clear IFE0 CAMIF SOF and Bus WM3+WM4 done events; returns bitmask (bit 0 = SOF, bit 1 = DONE) */
#define NAMI_IFE_EVT_SOF       (1u << 0)
#define NAMI_IFE_EVT_DONE      (1u << 1)
uint32_t nami_ife_poll_events(void);

/* Halt CSID0 IPP and IFE0 WM3/WM4 cleanly at a frame boundary, then tear down paths */
void nami_ife_halt(uint32_t frame_ms);
void nami_ife_stop(void);

/* Diagnostic register dump */
void nami_ife_show_paths(const char *when);

/* Standalone CSID0 TPG -> IFE0 NV12 self-test ("c 24"): writes one frame to pa and reports status */
int nami_ife_tpg_test(vm_offset_t camcc, uint64_t frames_pa, vm_offset_t frames_va);

#endif /* _BSD_DEV_NAMI_IFE_H_ */
