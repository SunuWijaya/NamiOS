/*
 * hm_gpu_caps.h — vendor-neutral GPU hardware capability intersection for
 * NamiMetalDevice (SYS-18).
 *
 * Pure C header so both NamiMetal.bundle (HMPluginDevice.m) and Linux host unit
 * tests (metal/tests/hm_caps_test.c) compile and test the exact same logic.
 *
 * Effective capabilities are always `kernel_hw_caps & metal_driver_caps`:
 * - Upper-bound limits (threads/TG, TG memory, buffer length, viewports) take min().
 * - Lower-bound alignment constraints (min linear texture alignment) take max().
 * - Bitmasks (sample counts, feature flags) take bitwise AND (1x MSAA always kept).
 * - featureProfile is strictly gated by NamiMetal's compiled-in ceiling (1) and
 *   never raised purely because silicon advertises more.
 */
#ifndef HM_GPU_CAPS_H
#define HM_GPU_CAPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Must match NAMI_GPU_CAP_* in xnu/src/bsd/dev/nami/core/nami_gpu.h */
#define HM_GPU_CAP_UBWC               (1u << 0)
#define HM_GPU_CAP_XR10               (1u << 1)
#define HM_GPU_CAP_ASTC               (1u << 2)
#define HM_GPU_CAP_NONUNIFORM_TG      (1u << 3)
#define HM_GPU_CAP_3D                 (1u << 4)

#define HM_GPU_NAME_MAX               64u

#define HM_GPU_SAMPLE_MASK_1          (1u << 1)
#define HM_GPU_SAMPLE_MASK_1_2_4      ((1u << 1) | (1u << 2) | (1u << 4))

/* Presence bits for struct hm_gpu_caps.present_mask (from IORegistry NamiGPUCaps) */
#define HM_GPU_FIELD_CHIP_ID          (1u << 0)
#define HM_GPU_FIELD_GPU_NAME         (1u << 1)
#define HM_GPU_FIELD_MAX_THREADS      (1u << 2)
#define HM_GPU_FIELD_MAX_TG_MEM       (1u << 3)
#define HM_GPU_FIELD_MIN_LINEAR_ALIGN (1u << 4)
#define HM_GPU_FIELD_SAMPLE_MASK      (1u << 5)
#define HM_GPU_FIELD_MAX_BUF_LEN      (1u << 6)
#define HM_GPU_FIELD_HW_FLAGS         (1u << 7)
#define HM_GPU_FIELD_MAX_VIEWPORTS    (1u << 8)
#define HM_GPU_FIELD_GPU_CORES        (1u << 9)
#define HM_GPU_FIELD_ALL              ((1u << 9) - 1u)
#define HM_GPU_FIELD_ALL_V2           ((1u << 10) - 1u)

struct hm_gpu_caps {
	uint32_t present_mask;
	uint32_t chip_id;
	char     gpu_name[HM_GPU_NAME_MAX];
	uint32_t feature_profile;               /* driver ceiling only; default 1 (override via HM_FEATURE_PROFILE) */
	uint32_t max_threads_per_threadgroup;
	uint32_t max_threadgroup_memory;
	uint32_t min_linear_texture_alignment;
	uint32_t sample_count_mask;
	uint64_t max_buffer_length;
	uint32_t max_viewport_count;
	uint32_t feature_flags;
	uint32_t gpu_core_count;                /* SP count (Adreno 620 = 2 SPs) */
};

/* Compiled-in ceiling of what NamiMetal + AIR->NIR->ir3 actually implement. */
static inline struct hm_gpu_caps
hm_gpu_driver_caps(void)
{
	struct hm_gpu_caps drv;

	memset(&drv, 0, sizeof(drv));
	drv.present_mask = HM_GPU_FIELD_ALL_V2;
	drv.feature_profile = 1u;                               /* Apple1, Apple2, Common1 */
	drv.max_threads_per_threadgroup = 1024u;                /* compute::kMaxLocalThreads */
	drv.max_threadgroup_memory = 32u * 1024u;               /* compute::kMaxSharedBytes */
	drv.min_linear_texture_alignment = 64u;                 /* Texture::overBuffer */
	drv.sample_count_mask = HM_GPU_SAMPLE_MASK_1_2_4;       /* texture.cpp: 1, 2, 4 */
	drv.max_buffer_length = 256ull << 20;                   /* 256 MiB */
	drv.max_viewport_count = 16u;                           /* _viewports[16] / _scissors[16] */
	/* ASTC intentionally omitted until NamiMetal + AIR implement it */
	drv.feature_flags = HM_GPU_CAP_UBWC | HM_GPU_CAP_XR10 |
	                    HM_GPU_CAP_NONUNIFORM_TG | HM_GPU_CAP_3D;
	drv.gpu_core_count = 2u;                                /* Adreno 620: 2 SPs */
	return drv;
}

/* Conservative safe defaults used when NamiGPUCaps (or a specific key) is absent. */
static inline struct hm_gpu_caps
hm_gpu_fallback_hw_caps(void)
{
	struct hm_gpu_caps fb;

	memset(&fb, 0, sizeof(fb));
	snprintf(fb.gpu_name, sizeof(fb.gpu_name), "%s", "Adreno");
	fb.feature_profile = 1u;
	fb.max_threads_per_threadgroup = 512u;                  /* Metal Apple1/Apple2 minimum */
	fb.max_threadgroup_memory = 16u * 1024u;                /* 16 KiB Apple1/Apple2 minimum */
	fb.min_linear_texture_alignment = 64u;
	fb.sample_count_mask = HM_GPU_SAMPLE_MASK_1;            /* 1x MSAA guaranteed */
	fb.max_buffer_length = 256ull << 20;                    /* 256 MiB Metal iOS minimum */
	fb.max_viewport_count = 1u;
	fb.feature_flags = 0u;                                  /* no optional HW features assumed */
	fb.gpu_core_count = 1u;                                 /* conservative minimum when unknown */
	return fb;
}

static inline void
hm_gpu_caps_copy_name(char *dst, size_t cap, const char *src)
{
	if (cap == 0) {
		return;
	}
	if (src == NULL || src[0] == '\0') {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/*
 * Intersect kernel-reported hardware capabilities with NamiMetal's compiled-in
 * driver ceiling. Any field missing from `hw` (or if `hw == NULL`) falls back
 * to `hm_gpu_fallback_hw_caps()`.
 */
static inline void
hm_gpu_caps_intersect(const struct hm_gpu_caps *hw, const struct hm_gpu_caps *drv_in,
                      struct hm_gpu_caps *eff)
{
	struct hm_gpu_caps drv = drv_in != NULL ? *drv_in : hm_gpu_driver_caps();
	struct hm_gpu_caps fb = hm_gpu_fallback_hw_caps();
	const uint32_t pm = hw != NULL ? hw->present_mask : 0u;

	memset(eff, 0, sizeof(*eff));
	eff->present_mask = HM_GPU_FIELD_ALL;

	/* Feature profile is strictly owned by NamiMetal and never raised by silicon. */
	eff->feature_profile = drv.feature_profile;

	eff->chip_id = (pm & HM_GPU_FIELD_CHIP_ID) ? hw->chip_id : 0u;
	if ((pm & HM_GPU_FIELD_GPU_NAME) && hw->gpu_name[0] != '\0') {
		hm_gpu_caps_copy_name(eff->gpu_name, sizeof(eff->gpu_name), hw->gpu_name);
	} else {
		hm_gpu_caps_copy_name(eff->gpu_name, sizeof(eff->gpu_name), fb.gpu_name);
	}

	uint32_t hw_tg = ((pm & HM_GPU_FIELD_MAX_THREADS) && hw->max_threads_per_threadgroup > 0u)
	                     ? hw->max_threads_per_threadgroup : fb.max_threads_per_threadgroup;
	eff->max_threads_per_threadgroup = hw_tg < drv.max_threads_per_threadgroup
	                                       ? hw_tg : drv.max_threads_per_threadgroup;

	uint32_t hw_shmem = ((pm & HM_GPU_FIELD_MAX_TG_MEM) && hw->max_threadgroup_memory > 0u)
	                        ? hw->max_threadgroup_memory : fb.max_threadgroup_memory;
	eff->max_threadgroup_memory = hw_shmem < drv.max_threadgroup_memory
	                                  ? hw_shmem : drv.max_threadgroup_memory;

	/* Alignment is a lower-bound constraint: stricter (larger) requirement wins. */
	uint32_t hw_align = ((pm & HM_GPU_FIELD_MIN_LINEAR_ALIGN) && hw->min_linear_texture_alignment > 0u)
	                        ? hw->min_linear_texture_alignment : fb.min_linear_texture_alignment;
	eff->min_linear_texture_alignment = hw_align > drv.min_linear_texture_alignment
	                                        ? hw_align : drv.min_linear_texture_alignment;

	uint32_t hw_msaa = ((pm & HM_GPU_FIELD_SAMPLE_MASK) && hw->sample_count_mask != 0u)
	                       ? hw->sample_count_mask : fb.sample_count_mask;
	eff->sample_count_mask = (hw_msaa & drv.sample_count_mask) | HM_GPU_SAMPLE_MASK_1;

	uint64_t hw_buf = ((pm & HM_GPU_FIELD_MAX_BUF_LEN) && hw->max_buffer_length > 0ull)
	                      ? hw->max_buffer_length : fb.max_buffer_length;
	eff->max_buffer_length = hw_buf < drv.max_buffer_length ? hw_buf : drv.max_buffer_length;

	uint32_t hw_flags = (pm & HM_GPU_FIELD_HW_FLAGS) ? hw->feature_flags : fb.feature_flags;
	eff->feature_flags = hw_flags & drv.feature_flags;

	if ((eff->feature_flags & HM_GPU_CAP_3D) != 0u) {
		uint32_t hw_vp = ((pm & HM_GPU_FIELD_MAX_VIEWPORTS) && hw->max_viewport_count > 0u)
		                     ? hw->max_viewport_count : fb.max_viewport_count;
		eff->max_viewport_count = hw_vp < drv.max_viewport_count ? hw_vp : drv.max_viewport_count;
	} else {
		eff->max_viewport_count = 1u;
	}
	if (eff->max_viewport_count == 0u) {
		eff->max_viewport_count = 1u;
	}

	uint32_t hw_cores = 0u;
	if ((pm & HM_GPU_FIELD_GPU_CORES) && hw->gpu_core_count > 0u) {
		hw_cores = hw->gpu_core_count;
	} else if ((pm & HM_GPU_FIELD_CHIP_ID) && hw->chip_id != 0u) {
		/* Adreno 620 (SM7250, 0x0602xxxx) has 2 SPs; conservative fallback 1 SP otherwise */
		hw_cores = (hw->chip_id >> 16) == 0x0602u ? 2u : drv.gpu_core_count;
	} else {
		hw_cores = fb.gpu_core_count;
	}
	eff->gpu_core_count = hw_cores < drv.gpu_core_count ? hw_cores : drv.gpu_core_count;
	if (eff->gpu_core_count == 0u) {
		eff->gpu_core_count = 1u;
	}
}

static inline bool
hm_gpu_caps_supports_sample_count(const struct hm_gpu_caps *caps, unsigned sample_count)
{
	if (caps == NULL || sample_count == 0u || sample_count >= 32u) {
		return false;
	}
	return (caps->sample_count_mask & (1u << sample_count)) != 0u;
}

static inline void
hm_gpu_caps_flags_str(uint32_t flags, char *buf, size_t cap)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} names[] = {
		{ HM_GPU_CAP_UBWC,          "ubwc" },
		{ HM_GPU_CAP_XR10,          "xr10" },
		{ HM_GPU_CAP_ASTC,          "astc" },
		{ HM_GPU_CAP_NONUNIFORM_TG, "nonuniform_tg" },
		{ HM_GPU_CAP_3D,            "3d" },
	};
	if (buf == NULL || cap == 0) {
		return;
	}
	size_t pos = 0;
	buf[0] = '\0';
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if ((flags & names[i].bit) != 0u) {
			int n = snprintf(buf + pos, cap - pos, "%s%s", pos > 0 ? "," : "", names[i].name);
			if (n > 0) {
				pos += (size_t)n < cap - pos ? (size_t)n : (cap - pos - 1);
			}
		}
	}
	if (pos == 0) {
		snprintf(buf, cap, "%s", "none");
	}
}

#endif /* HM_GPU_CAPS_H */
