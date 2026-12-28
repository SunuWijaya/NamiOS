/*
 * NamiOS display shared state, vendor-neutral scanout modifier caps, DPU
 * backend interconnect, and driver interface (SYS-12 step 6, SYS-22, SYS-26).
 *
 * Generic display state (display_off, pm_idle_flags, bl_nits, fb_sleep_blank),
 * scanout modifier negotiation (nami_display_caps), DPU backend operations
 * (nami_dpu_ops with warm linear framebuffer fallback), and pluggable panel
 * selection (core/nami_panel.h) live in core/ so IOPMrootDomain, sweet_motion,
 * SweetMesa, and NamiSurface do not link directly against hardware display
 * drivers (iokit/Kernel/arm/nami/qcom/ or periph/nami_panel_*.c).
 *
 * Driver-to-core contract:
 *   1. Register display runtime hooks via nami_display_register() (optional).
 *   2. Register a hardware DPU backend via nami_dpu_register() (optional).
 *      When no DPU driver registers, core/ falls back to the warm bootloader
 *      linear framebuffer ("warm-linear-fb", NAMI_DISP_MOD_LINEAR only).
 *   3. Register static hardware geometry and supported scanout modifiers via
 *      nami_display_caps_register(). NAMI_DISP_MOD_LINEAR is always forced on
 *      as the universal baseline; optional modifiers (Qualcomm UBWC, ARM AFBC,
 *      NVIDIA block-linear) are advertised in supported_mods and negotiated
 *      with GPU capabilities (core/nami_gpu.h) and runtime policy.
 *   4. Panel drivers in periph/ register via nami_panel_register_ops()
 *      (core/nami_panel.h) and are selected at display startup.
 */
#ifndef _NAMI_DISPLAY_H_
#define _NAMI_DISPLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_panel.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Vendor-neutral scanout surface modifiers (SYS-22, SYS-43). */
#define NAMI_DISP_MOD_LINEAR     (1u << 0)  /* universal linear scanout (always supported) */
#define NAMI_DISP_MOD_QCOM_UBWC  (1u << 1)  /* Qualcomm UBWC compressed scanout */
#define NAMI_DISP_MOD_ARM_AFBC   (1u << 2)  /* ARM AFBC compressed scanout */
#define NAMI_DISP_MOD_NV_BLOCK   (1u << 3)  /* NVIDIA block-linear scanout */
#define NAMI_DISP_MOD_ARM_AFRC   (1u << 4)  /* ARM Fixed-Rate Compression scanout */
#define NAMI_DISP_MOD_AMD_DCC    (1u << 5)  /* AMD Delta Color Compression scanout (Exynos Xclipse/RDNA) */

#define NAMI_DISP_NAME_MAX       64

#define NAMI_DISPLAY_CAPS_ABI_VERSION 1u
#define NAMI_DPU_OPS_ABI_VERSION      1u
#define NAMI_DISPLAY_OPS_ABI_VERSION  1u

struct nami_display_caps {
	NAMI_ABI_HEADER;
	uint32_t valid;                           /* non-zero once populated by an active display driver */
	char     driver_name[NAMI_DISP_NAME_MAX]; /* human-readable display controller name (e.g. "qcom-dpu") */
	uint32_t panel_width;                     /* native panel pixels */
	uint32_t panel_height;
	uint32_t logical_width;                   /* presented logical pixels */
	uint32_t logical_height;
	uint32_t max_refresh_hz;                  /* peak panel refresh rate */
	uint32_t supported_mods;                  /* NAMI_DISP_MOD_* bitmask supported by DPU (LINEAR always set) */
	uint32_t enabled_mods;                    /* NAMI_DISP_MOD_* bitmask currently enabled by runtime policy */
	/* Optional scanout memory policy advertised by DPU driver (SYS-44; 0 = platform default / unbounded). */
	uint64_t scanout_max_pa;                  /* max physical DMA address (0 = IOMMU / unbounded; 1ULL<<32 for 32-bit bypass) */
	uint64_t scanout_slot_len;                /* bytes per scanout slot (0 = auto-sized from logical/panel geometry) */
	uint64_t scanout_carve_pa;                /* optional bootloader carve-out PA for slot 0 (0 = none) */
	uint32_t scanout_align;                   /* required row stride alignment in bytes (0 = default 64 B) */
};

/* Linear / modifier-tagged frame descriptor for nami_dpu_ops.present_surface() (SYS-26). */
struct nami_dpu_surface {
	const void *pixels;       /* kernel VA of pixel data (required for warm linear FB fallback) */
	uint64_t    phys_addr;    /* physical address (optional for DMA-capable DPU backends) */
	uint32_t    width;
	uint32_t    height;
	uint32_t    stride;       /* bytes per row */
	uint32_t    pixel_format; /* FourCC (e.g. 0x42475241 = 'BGRA') */
	uint32_t    modifier;     /* NAMI_DISP_MOD_* (0 treated as NAMI_DISP_MOD_LINEAR) */
	uint32_t    dst_x;        /* destination origin in panel pixels */
	uint32_t    dst_y;
};

/* Pluggable display controller / DPU backend interface (SYS-26). */
struct nami_dpu_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int  (*present_surface)(void *ctx, const struct nami_dpu_surface *surf);
	int  (*wait_vsync)(void *ctx, uint64_t *ts_abs_out, uint64_t *seq_out);
	int  (*set_power)(void *ctx, bool on);
	int  (*send_dsi_cmd)(void *ctx, const struct nami_dsi_cmd *cmd);
	bool (*get_caps)(void *ctx, struct nami_display_caps *out);
};

extern volatile int sweet_display_off;
extern uint32_t     sweet_pm_idle_flags;
extern uint32_t     sweet_bl_nits;
extern uint32_t     sweet_bl_fix;
extern uint32_t     sweet_fb_sleep_blank;
extern uint32_t     sweet_pace_trace;
extern int          sweet_ubwc_disp;
extern int          sweet_display_fit_x;
extern int          sweet_display_fit_y;
extern int          sweet_display_fit_w;
extern int          sweet_display_fit_h;

struct nami_display_ops {
	NAMI_ABI_HEADER;
	void (*logical_size)(uint32_t *w, uint32_t *h);
	void (*pace_trace_touch)(int finger, bool down, bool was, uint64_t now);
	void (*touch_trace_event)(uint64_t irq, uint64_t hid);
};

int      nami_display_register(const struct nami_display_ops *ops);
void     nami_display_logical_size(uint32_t *w, uint32_t *h);
void     nami_display_pace_trace_touch(int finger, bool down, bool was, uint64_t now);
void     nami_display_touch_trace_event(uint64_t irq, uint64_t hid);
void     nami_display_notify_frame_presented(void);
uint64_t nami_display_frame_count(void);

int      nami_display_caps_register(const struct nami_display_caps *caps);
bool     nami_display_caps_get(struct nami_display_caps *out);
void     nami_display_caps_format(const struct nami_display_caps *caps, char *buf, size_t len);
uint32_t nami_display_supported_mods(void);
uint32_t nami_display_enabled_mods(void);
bool     nami_display_mod_enabled(uint32_t mod);
int      nami_display_mod_set(uint32_t mod, bool on);

/* DPU backend registration & warm linear framebuffer fallback (SYS-26). */
int         nami_dpu_register(const struct nami_dpu_ops *ops, void *ctx);
void        nami_dpu_warm_fb_configure(void *fb_kva, uint64_t fb_pa,
                                       uint32_t width, uint32_t height, uint32_t stride);
bool        nami_dpu_is_fallback(void);
const char *nami_dpu_driver_name(void);
int         nami_dpu_present_surface(const struct nami_dpu_surface *surf);
int         nami_dpu_wait_vsync(uint64_t *ts_abs_out, uint64_t *seq_out);
int         nami_dpu_set_power(bool on);
int         nami_dpu_send_dsi_cmd(const struct nami_dsi_cmd *cmd);
bool        nami_dpu_get_caps(struct nami_display_caps *out);

#ifndef KERNEL
void        nami_display_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_DISPLAY_H_ */
