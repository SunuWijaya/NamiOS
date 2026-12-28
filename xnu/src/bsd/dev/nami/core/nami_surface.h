/*
 * nami_surface.h — Vendor-neutral IOSurface backend registration and multi-SoC
 * GPU/display/video surface ABI (SYS-43).
 *
 * Replaces the 20 C++-mangled `sweet_surface_*` / `NamiSurface::kernelAddress`
 * and 4 `sweet_venus_surf_*` exports with a single versioned C ops table
 * (`struct nami_surface_ops`, registered by iokit/Kernel/arm/nami/NamiSurface.cpp).
 *
 * Multi-SoC design:
 *   - Vendor-neutral `struct nami_surface_mod_layout` using `NAMI_DISP_MOD_*`
 *     (LINEAR, QCOM_UBWC, ARM_AFBC, NV_BLOCK, ARM_AFRC, AMD_DCC).
 *   - Multi-queue `uint32_t queue_id` + 64-bit `uint64_t fence` (no hardcoded
 *     2-ring bit-31 Adreno fence packing in the core ABI).
 *   - Explicit `NAMI_SURF_COH_HW_COHERENT` flag so ACE-Lite/CCI/CMN-coherent
 *     GPUs (Mali/Exynos/Tensor/Dimensity) skip redundant PoC cache flushes.
 */
#ifndef _NAMI_SURFACE_H_
#define _NAMI_SURFACE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_display.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_SURFACE_OPS_ABI_VERSION 1u

/* Coherency flags for nami_surface_coh_before() / nami_surface_coh_after(). */
#define NAMI_SURF_COH_NONE          0u
#define NAMI_SURF_COH_HW_COHERENT   (1u << 0) /* GPU/device snoops CPU cache; skip PoC clean/inv */

/* Sentinel 64-bit fence values for nami_surface_gpu_hold(). */
#define NAMI_SURF_FENCE_PENDING     0ULL
#define NAMI_SURF_FENCE_CANCEL      (~0ULL)

/* Tuning parameter keys for nami_surface_get_param() / nami_surface_set_param(). */
#define NAMI_SURF_PARAM_KEEP_ROW      1u /* Explicit row-stride retention mode (0..2) */
#define NAMI_SURF_PARAM_PAD_ROWS      2u /* Pad allocations to tile-row groups (0..1) */
#define NAMI_SURF_PARAM_PAD_GREW      3u /* Read-only counter of padded allocations */
#define NAMI_SURF_PARAM_ALIGN_LIMITS  4u /* Selector-13 alignment limit setting */
#define NAMI_SURF_PARAM_LIMITS_MASK   5u /* Read-only resolved alignment mask */

/* Vendor-neutral compressed/tiled scanout modifier layout descriptor. */
struct nami_surface_mod_layout {
	uint32_t modifier;     /* NAMI_DISP_MOD_* (LINEAR, QCOM_UBWC, ARM_AFBC, ARM_AFRC, AMD_DCC, NV_BLOCK) */
	uint32_t version;      /* Modifier format version (e.g. UBWC 3, AFBC 1.2) */
	uint32_t meta_offset;  /* Aux/metadata plane byte offset from surface base */
	uint32_t meta_pitch;   /* Aux/metadata plane stride in bytes */
	uint32_t meta_size;    /* Aux/metadata plane size in bytes */
	uint32_t data_offset;  /* Primary pixel plane byte offset from surface base */
	uint32_t data_pitch;   /* Primary pixel plane stride in bytes */
	uint32_t vendor_param; /* Vendor-specific tiling param (e.g. UBWC HBB, AFBC superblock) */
	uint8_t  ready;        /* Non-zero when surface is sized/prepared for this modifier */
	uint8_t  active;       /* Non-zero when surface is currently rendered/scanned compressed */
	uint8_t  reserved[2];
};

struct nami_surface_plane_info {
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint32_t offset;
	uint32_t size;
};

struct nami_surface_cpu_view {
	void    *handle;       /* Opaque retained surface handle (pass to cpu_lock/unlock/release) */
	uint8_t *kva;          /* Kernel virtual address of pixel buffer */
	uint32_t width;
	uint32_t height;
	uint32_t pixel_format;
	uint32_t alloc_size;
	uint32_t plane_count;
	struct nami_surface_plane_info plane[2];
};

struct nami_surface_ops {
	NAMI_ABI_HEADER;
	/* Lookup, lifecycle & kernel mapping (opaque void * = NamiSurface *, void *md = IOMemoryDescriptor *) */
	void     *(*retain_by_id)(uint32_t id);
	uint32_t  (*find_id_by_pa)(uint64_t pa);
	uintptr_t (*kernel_address)(void *surf);
	void     *(*pin_memory)(void *surf);
	void      (*unpin_memory)(void *surf, void *md);
	void     *(*create_physical)(uint64_t phys, uint32_t width, uint32_t height,
	              uint32_t bytes_per_row, uint32_t pixel_format);
	uint32_t  (*port_in_task)(void *surf, void *task);
	void      (*publish_use)(void *surf);

	/* Scanout slot pool & modifier layout (vendor-neutral) */
	uint32_t  (*scan_mode)(void);
	uint32_t  (*scan_mod_boot)(void);
	void      (*scan_reserve)(void);
	void     *(*scan_copy)(uint32_t slot, uint64_t *pa_out);
	void     *(*scan_md)(uint32_t slot, uint64_t *pa_out);
	void     *(*scan_find_pa)(uint64_t pa);
	bool      (*get_mod_layout)(void *surf, struct nami_surface_mod_layout *out);
	bool      (*activate_mod)(void *surf, uint32_t modifier);

	/* Multi-queue GPU holds, cross-queue sync & CPU/GPU coherency */
	int       (*inuse_mode)(void);
	int       (*inuse_set)(int mode);
	int       (*coh_mode)(void);
	void      (*gpu_hold)(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
	              uint32_t n, uint32_t queue_id, uint64_t fence, uint8_t *pend);
	void      (*gpu_kick)(void);
	void      (*coh_before)(const uint32_t *ids, const uint64_t *pas, uint32_t n, uint32_t coh_flags);
	void      (*coh_after)(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
	              uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags);
	void      (*xqueue_wait)(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
	              uint32_t n, uint32_t queue_id);
	void      (*import_stat)(bool matched);
	void      (*submit_stat)(bool listed, uint32_t named, uint32_t held, bool overflow);

	/* CPU-view acquire/lock/unlock/release (used by video/camera/M2M drivers) */
	int       (*cpu_acquire)(uint32_t id, struct nami_surface_cpu_view *out);
	void      (*cpu_lock)(void *handle, bool read_only);
	void      (*cpu_unlock)(void *handle, bool read_only);
	void      (*cpu_release)(void *handle);

	/* Surface tuning parameter accessors */
	uint32_t  (*get_param)(uint32_t key);
	int       (*set_param)(uint32_t key, uint32_t val);

	/* GPU-51: single-retain surface handle batch ops for zero-repeat-lookup GPU submit paths */
	uint32_t  (*retain_batch)(const uint32_t *ids, const uint64_t *pas, uint32_t n, void **handles_out);
	void      (*release_batch)(void *const *handles, uint32_t n);
	void      (*gpu_hold_handles)(void *const *handles, const uint8_t *writes,
	              uint32_t n, uint32_t queue_id, uint64_t fence, uint8_t *pend);
	void      (*coh_before_handles)(void *const *handles, uint32_t n, uint32_t coh_flags);
	void      (*coh_after_handles)(void *const *handles, const uint8_t *writes,
	              uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags);
	void      (*xqueue_wait_handles)(void *const *handles, const uint8_t *writes,
	              uint32_t n, uint32_t queue_id);
};

int       nami_surface_register(const struct nami_surface_ops *ops);

void     *nami_surface_retain_by_id(uint32_t id);
uint32_t  nami_surface_find_id_by_pa(uint64_t pa);
uintptr_t nami_surface_kernel_address(void *surf);
void     *nami_surface_pin_memory(void *surf);
void      nami_surface_unpin_memory(void *surf, void *md);
void     *nami_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
              uint32_t bytes_per_row, uint32_t pixel_format);
uint32_t  nami_surface_port_in_task(void *surf, void *task);
void      nami_surface_publish_use(void *surf);

uint32_t  nami_surface_scan_mode(void);
uint32_t  nami_surface_scan_mod_boot(void);
void      nami_surface_scan_reserve(void);
void     *nami_surface_scan_copy(uint32_t slot, uint64_t *pa_out);
void     *nami_surface_scan_md(uint32_t slot, uint64_t *pa_out);
void     *nami_surface_scan_find_pa(uint64_t pa);
bool      nami_surface_get_mod_layout(void *surf, struct nami_surface_mod_layout *out);
bool      nami_surface_activate_mod(void *surf, uint32_t modifier);

int       nami_surface_inuse_mode(void);
int       nami_surface_inuse_set(int mode);
int       nami_surface_coh_mode(void);
void      nami_surface_gpu_hold(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
              uint32_t n, uint32_t queue_id, uint64_t fence, uint8_t *pend);
void      nami_surface_gpu_kick(void);
void      nami_surface_coh_before(const uint32_t *ids, const uint64_t *pas, uint32_t n, uint32_t coh_flags);
void      nami_surface_coh_after(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
              uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags);
void      nami_surface_xqueue_wait(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
              uint32_t n, uint32_t queue_id);
void      nami_surface_import_stat(bool matched);
void      nami_surface_submit_stat(bool listed, uint32_t named, uint32_t held, bool overflow);

int       nami_surface_cpu_acquire(uint32_t id, struct nami_surface_cpu_view *out);
void      nami_surface_cpu_lock(void *handle, bool read_only);
void      nami_surface_cpu_unlock(void *handle, bool read_only);
void      nami_surface_cpu_release(void *handle);

uint32_t  nami_surface_get_param(uint32_t key);
int       nami_surface_set_param(uint32_t key, uint32_t val);

uint32_t  nami_surface_retain_batch(const uint32_t *ids, const uint64_t *pas, uint32_t n, void **handles_out);
void      nami_surface_release_batch(void *const *handles, uint32_t n);
void      nami_surface_gpu_hold_handles(void *const *handles, const uint8_t *writes,
              uint32_t n, uint32_t queue_id, uint64_t fence, uint8_t *pend);
void      nami_surface_coh_before_handles(void *const *handles, uint32_t n, uint32_t coh_flags);
void      nami_surface_coh_after_handles(void *const *handles, const uint8_t *writes,
              uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags);
void      nami_surface_xqueue_wait_handles(void *const *handles, const uint8_t *writes,
              uint32_t n, uint32_t queue_id);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_SURFACE_H_ */
