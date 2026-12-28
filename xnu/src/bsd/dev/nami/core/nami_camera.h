/*
 * nami_camera.h — Vendor-neutral NamiOS camera core interconnect (SYS-25).
 *
 * Decouples iOS camera capture userland (/dev/redwood-camera, nami.cam.* core
 * sysctls, and bring-up debug commands) from hardware-specific ISP, CSI-PHY,
 * actuator, and image sensor drivers in SoC or peripheral driver layers.
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Lives in bsd/dev/nami/core/ and never names any vendor hardware or driver.
 */
#ifndef _NAMI_CAMERA_H_
#define _NAMI_CAMERA_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --------------------------------------------------------------------------
 * /dev/redwood-camera wire ABI (100% backwards-compatible with userland)
 * -------------------------------------------------------------------------- */

#define NAMI_CAM_FRAME_MAGIC            "RWFRAME1"
#define NAMI_CAM_NO_FOCUS               0xffffffffu
#define NAMI_CAM_READ_WAIT_MS_DEFAULT   1000u
#define NAMI_CAM_FLASH_FRAMES_MAX       8u

/* Wire command IDs written to /dev/redwood-camera */
enum nami_camera_wire_cmd_id {
	NAMI_CAM_CMD_EXPOSURE = 1,
	NAMI_CAM_CMD_KEEP     = 2,
	NAMI_CAM_CMD_SENSOR   = 3,
	NAMI_CAM_CMD_FOCUS    = 4,
	NAMI_CAM_CMD_FLASH    = 5,
	NAMI_CAM_CMD_FORMAT   = 6,      /* a: enum nami_camera_pixel_format wanted, b: bit mask of modes (0 = all) */
	NAMI_CAM_CMD_COLOUR   = 7,      /* a: enum nami_camera_colour_table, its values follow (none: the default) */
};

/* COLOUR's tables; the values follow the command, `bytes` long */
enum nami_camera_colour_table {
	NAMI_CAM_COLOUR_MATRIX  = 1,    /* int32_t[9], 4096 = 1.0, rows R G B out, columns R G B in */
	NAMI_CAM_COLOUR_GAMMA   = 2,    /* uint16_t[65], output 0..1023 at input i/64 */
	NAMI_CAM_COLOUR_SHADING = 3,    /* uint16_t[4] {17, 13, 4, 12}, then uint16_t[4][13][17] R Gr Gb B, 4096 = 1.0 */
};
#define NAMI_CAM_GAMMA_KNOTS            65u
#define NAMI_CAM_SHADING_W              17u
#define NAMI_CAM_SHADING_H              13u
#define NAMI_CAM_SHADING_BYTES          (4u * NAMI_CAM_SHADING_H * NAMI_CAM_SHADING_W * 2u)
#define NAMI_CAM_CMD_DATA_MAX           (8u + NAMI_CAM_SHADING_BYTES)

/* Frame flags packed into wire header reserved[0] (bit 3 is NV12 isp shading flag) */
#define NAMI_CAM_FLAG_FLASH_LIT         (1u << 0)
#define NAMI_CAM_FLAG_LENS_MOVING       (1u << 1)
#define NAMI_CAM_FLAG_MODE_CHANGED      (1u << 2)
#define NAMI_CAM_FLAG_SHADED            (1u << 3) /* backend applied HW LSC -> wire_nv12.isp |= 2 */

/* Focus command modes */
#define NAMI_CAM_FOCUS_MOVE             0u
#define NAMI_CAM_FOCUS_PARK             1u

/* Mode selection classes (when mode == ~0u) */
enum nami_camera_mode_class {
	NAMI_CAM_CLASS_AUTO    = 0,
	NAMI_CAM_CLASS_PHOTO   = 1,
	NAMI_CAM_CLASS_VIDEO   = 2,
	NAMI_CAM_CLASS_VIDEO60 = 3,
};

/* Pixel format identifiers */
enum nami_camera_pixel_format {
	NAMI_CAM_FMT_UNKNOWN = 0,
	NAMI_CAM_FMT_RAW10   = 1,
	NAMI_CAM_FMT_NV12    = 2,
};

/*
 * Exact binary header read from /dev/redwood-camera before frame payload bytes.
 * Layout is frozen (120 bytes on LP64/arm64) for userland compatibility.
 */
struct nami_camera_wire_frame {
	char     magic[8];
	uint32_t header_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t format;
	uint32_t bayer;
	uint32_t black;
	uint64_t sequence;
	uint64_t time;
	uint32_t exposure_lines;
	uint32_t line_ns;
	uint32_t gain;
	uint32_t gain_unity;
	uint32_t gain_max;
	uint32_t frame_lines;
	uint32_t frame_lines_min;
	uint32_t frame_lines_max;
	uint32_t margin;
	uint32_t sensor;
	uint32_t focus;
	uint32_t reserved[5];
};

/*
 * Follows the 120-byte header when format is NAMI_CAM_FMT_NV12 (header_bytes covers both). The frame's stride is the
 * luma plane's. EXPOSURE may carry three uint32_t (R, G, B, 256 = 1x, 0 = as it is) for the white balance.
 */
struct nami_camera_wire_nv12 {
	uint32_t plane1_offset;         /* the CbCr plane, from the frame's first byte */
	uint32_t plane1_stride;
	uint32_t wb_r, wb_g, wb_b;      /* the white balance it was made with, 256 = 1x */
	uint32_t isp;                   /* 1: made by the hardware's pixel path */
	uint32_t reserved[2];
};

/* Exact binary command struct written to /dev/redwood-camera (24 bytes). */
struct nami_camera_wire_cmd {
	uint32_t command;
	uint32_t bytes;
	uint32_t a;
	uint32_t b;
	uint32_t c;
	uint32_t d;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct nami_camera_wire_frame) == 120,
    "nami_camera_wire_frame ABI size mismatch");
_Static_assert(sizeof(struct nami_camera_wire_nv12) == 32,
    "nami_camera_wire_nv12 ABI size mismatch");
_Static_assert(sizeof(struct nami_camera_wire_cmd) == 24,
    "nami_camera_wire_cmd ABI size mismatch");
#endif

/* --------------------------------------------------------------------------
 * Vendor-neutral camera backend interface
 * -------------------------------------------------------------------------- */

#define NAMI_CAM_MAX_SENSORS            8u
#define NAMI_CAM_NAME_MAX               64u

enum nami_camera_facing {
	NAMI_CAM_FACING_BACK  = 0,
	NAMI_CAM_FACING_FRONT = 1,
	NAMI_CAM_FACING_EXT   = 2,
};

/* Sensor capability bits */
#define NAMI_CAM_CAP_AF                 (1u << 0)  /* autofocus lens actuator */
#define NAMI_CAM_CAP_FLASH              (1u << 1)  /* synchronized flash strobe */
#define NAMI_CAM_CAP_DGAIN              (1u << 2)  /* sensor digital gain */
#define NAMI_CAM_CAP_ISP_PIPE           (1u << 3)  /* hardware ISP post-processing */
#define NAMI_CAM_CAP_WARM_MODE          (1u << 4)  /* mode switch without power cycle */

/* Ops registration flags */
#define NAMI_CAM_OPS_F_NO_DEV           (1u << 0)  /* register ops without creating /dev/redwood-camera */

struct nami_camera_sensor_info {
	uint32_t id;                      /* logical sensor ID exposed to iOS (1..N) */
	uint32_t facing;                  /* enum nami_camera_facing */
	uint32_t max_width;
	uint32_t max_height;
	uint32_t max_fps_milli;
	uint32_t caps;                    /* NAMI_CAM_CAP_* */
	char     name[NAMI_CAM_NAME_MAX]; /* human-readable sensor description */
};

struct nami_camera_stream_cfg {
	uint32_t sensor_id;   /* logical sensor ID (0 = keep current) */
	uint32_t mode;        /* backend mode index, or ~0u for mode_class auto-pick */
	uint32_t mode_class;  /* enum nami_camera_mode_class */
	uint32_t width;       /* optional requested width (0 = mode default) */
	uint32_t height;      /* optional requested height (0 = mode default) */
	uint32_t fps_milli;   /* optional requested fps*1000 (0 = mode default) */
	uint32_t format;      /* enum nami_camera_pixel_format (0 = backend default) */
};

/* External capture buffer / surface descriptor for enqueue_surface() */
struct nami_camera_surface {
	uint64_t handle;      /* opaque surface/slot identifier */
	uint64_t phys_addr;   /* physical DMA address (0 if virtual-only) */
	void    *virt_addr;   /* kernel virtual address (NULL if phys-only) */
	uint32_t bytes;       /* buffer capacity in bytes */
	uint32_t stride;      /* row stride in bytes */
	uint32_t width;
	uint32_t height;
	uint32_t format;      /* enum nami_camera_pixel_format */
};

struct nami_camera_frame_meta {
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t format;
	uint32_t bayer;
	uint32_t black;
	uint64_t sequence;
	uint64_t timestamp;
	uint64_t sof_timestamp;
	uint32_t exposure_lines;
	uint32_t line_ns;
	uint32_t gain;
	uint32_t gain_unity;
	uint32_t gain_max;
	uint32_t dgain_unity;
	uint32_t dgain_max;
	uint32_t frame_lines;
	uint32_t frame_lines_min;
	uint32_t frame_lines_max;
	uint32_t margin;
	uint32_t sensor_id;
	uint32_t focus;
	uint32_t flags;        /* NAMI_CAM_FLAG_* */
	uint32_t fps_milli;
	/* only with format NAMI_CAM_FMT_NV12 (stride is then the luma plane's) */
	uint32_t uv_offset;    /* the CbCr plane, from the frame's first byte */
	uint32_t uv_stride;
	uint32_t wb_r, wb_g, wb_b; /* the white balance the hardware applied, 256 = 1x */
};

/* Dequeued frame returned by backend->dequeue_frame() and released via release_frame() */
struct nami_camera_frame {
	struct nami_camera_frame_meta meta;
	const void *data;            /* frame pixel buffer KVA (valid until release_frame) */
	uint32_t    data_bytes;      /* payload size in bytes */
	bool        needs_cache_inv; /* true if core should invalidate CPU D-cache before read */
	uint64_t    cookie;          /* backend-private token returned to release_frame() */
};

enum nami_camera_ctrl_id {
	NAMI_CAM_CTRL_EXPOSURE    = 1,
	NAMI_CAM_CTRL_FOCUS       = 2,
	NAMI_CAM_CTRL_SENSOR_MODE = 3,
	NAMI_CAM_CTRL_FPS         = 4,
	NAMI_CAM_CTRL_RESOLUTION  = 5,
	NAMI_CAM_CTRL_GAIN        = 6,
	NAMI_CAM_CTRL_FORMAT      = 7,
	NAMI_CAM_CTRL_WHITE_BALANCE = 8,
	NAMI_CAM_CTRL_COLOUR      = 9,
};

struct nami_camera_control {
	uint32_t id; /* enum nami_camera_ctrl_id */
	union {
		struct {
			uint32_t lines;
			uint32_t gain;
			uint32_t frame_lines;
			uint32_t dgain;
		} exposure;
		struct {
			uint32_t pos;
			uint32_t mode; /* NAMI_CAM_FOCUS_MOVE or NAMI_CAM_FOCUS_PARK */
		} focus;
		struct {
			uint32_t sensor_id;
			uint32_t mode;       /* ~0u = pick by mode_class */
			uint32_t mode_class; /* enum nami_camera_mode_class */
		} sensor_mode;
		struct {
			uint32_t fps_milli;
		} fps;
		struct {
			uint32_t width;
			uint32_t height;
		} resolution;
		struct {
			uint32_t gain;
			uint32_t dgain;
		} gain;
		struct {
			uint32_t format; /* NAMI_CAM_FMT_RAW10 or _NV12, until the last close */
			uint32_t modes;  /* bit n: for mode n */
		} format;
		struct {
			uint32_t r, g, b; /* 256 = 1x, 0 = as it is */
		} white_balance;
		struct {
			uint32_t table;     /* enum nami_camera_colour_table */
			const void *values; /* its values (sizes checked by the core), NULL = the default */
		} colour;
	} u;
};

#define NAMI_CAMERA_OPS_ABI_VERSION     2u      /* 2: SYS-04, NV12 frames, FORMAT / WHITE_BALANCE / COLOUR */
#define NAMI_CAMERA_ISP_OPS_ABI_VERSION 1u
#define NAMI_TORCH_OPS_ABI_VERSION      1u

struct nami_camera_ops {
	NAMI_ABI_HEADER;
	const char *name;  /* short driver name, e.g. "isp-primary", "mock" */
	uint32_t    flags; /* NAMI_CAM_OPS_F_* */

	int  (*enumerate)(void *ctx, struct nami_camera_sensor_info *out,
	         uint32_t max_count, uint32_t *count_out);
	int  (*open)(void *ctx);
	int  (*close)(void *ctx);
	int  (*start_stream)(void *ctx, const struct nami_camera_stream_cfg *cfg);
	int  (*stop_stream)(void *ctx);
	int  (*enqueue_surface)(void *ctx, const struct nami_camera_surface *surf);
	int  (*dequeue_frame)(void *ctx, struct nami_camera_frame *frame_out, uint32_t timeout_ms);
	void (*release_frame)(void *ctx, uint64_t cookie);
	int  (*set_control)(void *ctx, const struct nami_camera_control *ctrl);
	int  (*flash_strobe)(void *ctx, uint32_t ma, uint32_t frames, bool pre);
	int  (*debug_cmd)(void *ctx, uint32_t what, uint64_t a, uint64_t b, uint64_t c);
};

/* Optional vendor-neutral ISP post-processing backend ops (e.g. hardware IPE/DSP). */
struct nami_camera_isp_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int  (*pipe_enabled)(void *ctx);
	int  (*pipe_process)(void *ctx, uint64_t in_pa, uint32_t width, uint32_t height,
	         uint32_t stride, uint32_t uv_off, uint32_t gain_q8,
	         uint8_t **out_kva, uint32_t *out_bytes);
	void (*pipe_release)(void *ctx);
	void (*pipe_stop)(void *ctx);
	int  (*get_status)(void *ctx, char *buf, size_t len);
};

/* Optional camera flash/torch LED ops (periph/nami_torch.c -> qcom/nami_cam.c via core; SYS-34). */
struct nami_torch_ops {
	NAMI_ABI_HEADER;
	int  (*flash)(unsigned ma, unsigned *ms, bool pre);
	void (*flash_off)(void);
};

/* --- Registration --- */
int         nami_camera_register_ops(const struct nami_camera_ops *ops, void *ctx);
void        nami_camera_unregister_ops(const struct nami_camera_ops *ops);
bool        nami_camera_is_registered(void);
const char *nami_camera_driver_name(void);

int         nami_camera_register_isp(const struct nami_camera_isp_ops *ops, void *ctx);
void        nami_camera_unregister_isp(const struct nami_camera_isp_ops *ops);
const char *nami_camera_isp_name(void);

int         nami_torch_register(const struct nami_torch_ops *ops);
int         nami_torch_flash(unsigned ma, unsigned *ms, bool pre);
void        nami_torch_flash_off(void);

/* --- Core -> camera backend dispatch (fail-closed ENODEV when unattached) --- */
int  nami_camera_enumerate(struct nami_camera_sensor_info *out, uint32_t max_count, uint32_t *count_out);
int  nami_camera_open(void);
int  nami_camera_close(void);
int  nami_camera_start_stream(const struct nami_camera_stream_cfg *cfg);
int  nami_camera_stop_stream(void);
int  nami_camera_enqueue_surface(const struct nami_camera_surface *surf);
int  nami_camera_dequeue_frame(struct nami_camera_frame *frame_out, uint32_t timeout_ms);
void nami_camera_release_frame(uint64_t cookie);
int  nami_camera_set_control(const struct nami_camera_control *ctrl);
int  nami_camera_flash_strobe(uint32_t ma, uint32_t frames, bool pre);
int  nami_camera_debug_cmd(uint32_t what, uint64_t a, uint64_t b, uint64_t c);

/* --- Core -> ISP post-processor dispatch (fail-closed ENODEV when unattached) --- */
int  nami_camera_isp_pipe_enabled(void);
int  nami_camera_isp_pipe_process(uint64_t in_pa, uint32_t width, uint32_t height,
         uint32_t stride, uint32_t uv_off, uint32_t gain_q8,
         uint8_t **out_kva, uint32_t *out_bytes);
void nami_camera_isp_pipe_release(void);
void nami_camera_isp_pipe_stop(void);
int  nami_camera_isp_status(char *buf, size_t len);

/* --- Pure wire-protocol & formatting helpers (compiled in KERNEL and host tests) --- */
void nami_camera_pack_wire_frame(const struct nami_camera_frame_meta *meta,
         struct nami_camera_wire_frame *wire_out);
bool nami_camera_pack_wire_nv12(const struct nami_camera_frame_meta *meta,
         struct nami_camera_wire_nv12 *wire_out);
int  nami_camera_dispatch_wire_cmd(const struct nami_camera_wire_cmd *cmd);
int  nami_camera_dispatch_wire_cmd_data(const struct nami_camera_wire_cmd *cmd, const void *data, uint32_t bytes);
void nami_camera_format_driver(char *buf, size_t len);
void nami_camera_format_sensors(char *buf, size_t len);

#ifndef KERNEL
/* Host unit-test helpers */
void     nami_camera_reset_for_test(void);
uint32_t nami_camera_nodrv_log_count(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_CAMERA_H_ */
