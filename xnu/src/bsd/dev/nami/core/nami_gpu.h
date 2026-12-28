/*
 * NamiOS GPU surface coherency & pool hot-path interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetSurface{,Coh}.cpp; registered once at boot by
 * qcom/sweet_gpu.c. Single acquire pointer read, no locks or lookups.
 */
#ifndef _NAMI_GPU_H_
#define _NAMI_GPU_H_

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/errno.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_GPU_SURFACE_OPS_ABI_VERSION 1u
#define NAMI_GPU_PM_OPS_ABI_VERSION      1u
#define NAMI_GPU_CAPS_ABI_VERSION        1u

struct nami_gpu_surface_ops {
	NAMI_ABI_HEADER;
	bool     (*fence_done)(uint32_t fence);
	int      (*wait_fence_ns)(uint32_t fence, uint64_t timeout_ns);
	unsigned (*submit_ring)(void);
	int      (*pool_alloc)(uint64_t bytes, uint64_t *pa);
	void     (*prewake)(int why);
};

extern const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;

int nami_gpu_surface_register(const struct nami_gpu_surface_ops *ops);

/* Optional GPU power-management / thermal cap / DMA-pool free ops (SYS-34). */
struct nami_gpu_pm_ops {
	NAMI_ABI_HEADER;
	void (*bus_pm_tick)(void);
	void (*dcvs_boost)(int why);
	int  (*level_cap)(unsigned max_lvl);
	void (*pool_free)(uint64_t pa, uint64_t bytes);
};

int  nami_gpu_pm_register(const struct nami_gpu_pm_ops *ops);
void nami_gpu_bus_pm_tick(void);
void nami_gpu_dcvs_boost(int why);
int  nami_gpu_level_cap(unsigned max_lvl);
void nami_gpu_pool_free(uint64_t pa, uint64_t bytes);

/*
 * Vendor-neutral hardware GPU capabilities (SYS-18).
 *
 * Populated by the active GPU driver (e.g. qcom/sweet_a6xx.c from the A6xx
 * catalog) via nami_gpu_caps_register(), published on IOAcceleratorES by the
 * accelerator service via nami_gpu_caps_set_observer(), and exposed read-only
 * via the `nami.gpu.caps` sysctl. Keeps layer calls strictly one-way.
 */
#define NAMI_GPU_CAP_UBWC               (1u << 0)  /* Qualcomm hardware UBWC compression */
#define NAMI_GPU_CAP_XR10               (1u << 1)  /* extended-range 10-bit formats */
#define NAMI_GPU_CAP_ASTC               (1u << 2)  /* hardware ASTC texture decompression */
#define NAMI_GPU_CAP_NONUNIFORM_TG      (1u << 3)  /* non-uniform compute threadgroups */
#define NAMI_GPU_CAP_3D                 (1u << 4)  /* 3D caps (swizzle, cube array, MSAA depth/stencil resolve, layered, multi-viewport) */
#define NAMI_GPU_CAP_AFBC               (1u << 5)  /* ARM Frame Buffer Compression (Mali / Immortalis) */
#define NAMI_GPU_CAP_AFRC               (1u << 6)  /* ARM Fixed-Rate Compression */
#define NAMI_GPU_CAP_DCC                (1u << 7)  /* AMD Delta Color Compression (Exynos Xclipse / RDNA) */
#define NAMI_GPU_CAP_COHERENT_DMA       (1u << 8)  /* Hardware-coherent GPU DMA (ACE-Lite / CCI / CMN) */

#define NAMI_GPU_NAME_MAX               64

struct nami_gpu_caps {
	NAMI_ABI_HEADER;
	uint32_t valid;                         /* non-zero once populated by an active GPU driver */
	uint32_t chip_id;                       /* vendor chip ID (e.g. 0x06020000 for Adreno 620) */
	char     gpu_name[NAMI_GPU_NAME_MAX];   /* human-readable GPU model name */
	uint32_t max_threads_per_threadgroup;   /* compute threads per threadgroup */
	uint32_t max_threadgroup_memory;        /* threadgroup/shared memory bytes */
	uint32_t min_linear_texture_alignment;  /* minimum linear texture alignment bytes */
	uint32_t sample_count_mask;             /* bit N set => N-sample MSAA supported (e.g. (1<<1)|(1<<2)|(1<<4)) */
	uint64_t max_buffer_length;             /* maximum single buffer allocation bytes */
	uint32_t hw_feature_flags;              /* NAMI_GPU_CAP_* bitmask */
	uint32_t gmem_bytes;                    /* on-chip tile memory bytes */
	uint32_t max_viewport_count;            /* hardware viewport/scissor array count */
};

typedef void (*nami_gpu_caps_observer_t)(const struct nami_gpu_caps *caps);

int  nami_gpu_caps_register(const struct nami_gpu_caps *caps);
bool nami_gpu_caps_get(struct nami_gpu_caps *out);
void nami_gpu_caps_set_observer(nami_gpu_caps_observer_t fn);
void nami_gpu_caps_format(const struct nami_gpu_caps *caps, char *buf, size_t len);

static inline bool
nami_gpu_fence_done(uint32_t fence)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->fence_done != NULL) ? ops->fence_done(fence) : true;
}

static inline int
nami_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->wait_fence_ns != NULL) ? ops->wait_fence_ns(fence, timeout_ns) : 0;
}

static inline unsigned
nami_gpu_submit_ring(void)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->submit_ring != NULL) ? ops->submit_ring() : 0;
}

static inline int
nami_gpu_pool_alloc(uint64_t bytes, uint64_t *pa)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->pool_alloc == NULL) {
		if (pa != NULL) {
			*pa = 0;
		}
		return ENODEV;
	}
	return ops->pool_alloc(bytes, pa);
}

static inline void
nami_gpu_prewake(int why)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->prewake != NULL) {
		ops->prewake(why);
	}
}

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_GPU_H_ */
