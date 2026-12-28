/*
 * hm_caps_test.c — host unit tests for NamiMetalDevice dynamic GPU capability
 * intersection and safe fallback (plugin/hm_gpu_caps.h, SYS-18).
 */
#include <stdio.h>
#include <string.h>

#include "hm_gpu_caps.h"

static int g_fails = 0;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		g_fails++; \
	} \
} while (0)

int
main(void)
{
	const struct hm_gpu_caps drv = hm_gpu_driver_caps();
	struct hm_gpu_caps hw, eff;

	/* 1. Pixel 5 (Adreno 620) baseline: exact parity with previous hardcoded limits, ASTC stripped by driver ceiling */
	memset(&hw, 0, sizeof(hw));
	hw.present_mask = HM_GPU_FIELD_ALL;
	hw.chip_id = 0x06020000u;
	snprintf(hw.gpu_name, sizeof(hw.gpu_name), "%s", "Adreno 620");
	hw.max_threads_per_threadgroup = 1024u;
	hw.max_threadgroup_memory = 32768u;
	hw.min_linear_texture_alignment = 64u;
	hw.sample_count_mask = HM_GPU_SAMPLE_MASK_1_2_4;
	hw.max_buffer_length = 256ull << 20;
	hw.max_viewport_count = 16u;
	hw.feature_flags = HM_GPU_CAP_UBWC | HM_GPU_CAP_XR10 | HM_GPU_CAP_ASTC |
	                   HM_GPU_CAP_NONUNIFORM_TG | HM_GPU_CAP_3D;

	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(eff.feature_profile == 1u);
	CHECK(eff.chip_id == 0x06020000u);
	CHECK(strcmp(eff.gpu_name, "Adreno 620") == 0);
	CHECK(eff.max_threads_per_threadgroup == 1024u);
	CHECK(eff.max_threadgroup_memory == 32768u);
	CHECK(eff.min_linear_texture_alignment == 64u);
	CHECK(eff.sample_count_mask == HM_GPU_SAMPLE_MASK_1_2_4);
	CHECK(hm_gpu_caps_supports_sample_count(&eff, 1u));
	CHECK(hm_gpu_caps_supports_sample_count(&eff, 2u));
	CHECK(hm_gpu_caps_supports_sample_count(&eff, 4u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 8u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 0u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 32u));
	CHECK(eff.max_buffer_length == (256ull << 20));
	CHECK(eff.max_viewport_count == 16u);
	CHECK(eff.gpu_core_count == 2u); /* Adreno 620 has 2 SP cores */
	CHECK((eff.feature_flags & HM_GPU_CAP_UBWC) != 0u);
	CHECK((eff.feature_flags & HM_GPU_CAP_XR10) != 0u);
	CHECK((eff.feature_flags & HM_GPU_CAP_NONUNIFORM_TG) != 0u);
	CHECK((eff.feature_flags & HM_GPU_CAP_3D) != 0u);
	CHECK((eff.feature_flags & HM_GPU_CAP_ASTC) == 0u); /* driver ceiling strips ASTC */

	/* 2. Absent NamiGPUCaps (NULL or empty present_mask): conservative safe fallback */
	hm_gpu_caps_intersect(NULL, &drv, &eff);
	CHECK(eff.feature_profile == 1u);
	CHECK(eff.chip_id == 0u);
	CHECK(strcmp(eff.gpu_name, "Adreno") == 0);
	CHECK(eff.max_threads_per_threadgroup == 512u);
	CHECK(eff.max_threadgroup_memory == 16384u);
	CHECK(eff.min_linear_texture_alignment == 64u);
	CHECK(eff.sample_count_mask == HM_GPU_SAMPLE_MASK_1);
	CHECK(hm_gpu_caps_supports_sample_count(&eff, 1u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 2u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 4u));
	CHECK(eff.max_buffer_length == (256ull << 20));
	CHECK(eff.max_viewport_count == 1u);
	CHECK(eff.gpu_core_count == 1u);
	CHECK(eff.feature_flags == 0u);

	memset(&hw, 0, sizeof(hw));
	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(eff.max_threads_per_threadgroup == 512u);
	CHECK(eff.max_threadgroup_memory == 16384u);
	CHECK(eff.feature_flags == 0u);

	/* 3. Lower-limit GPU: effective drops down to hardware limits & stricter alignment */
	memset(&hw, 0, sizeof(hw));
	hw.present_mask = HM_GPU_FIELD_ALL;
	hw.chip_id = 0x06010000u;
	snprintf(hw.gpu_name, sizeof(hw.gpu_name), "%s", "Adreno 610");
	hw.max_threads_per_threadgroup = 256u;
	hw.max_threadgroup_memory = 8192u;
	hw.min_linear_texture_alignment = 256u; /* stricter than driver's 64 B */
	hw.sample_count_mask = (1u << 1) | (1u << 2);
	hw.max_buffer_length = 64ull << 20;
	hw.max_viewport_count = 4u;
	hw.feature_flags = HM_GPU_CAP_UBWC | HM_GPU_CAP_3D; /* no XR10, no NONUNIFORM_TG */

	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(eff.feature_profile == 1u);
	CHECK(strcmp(eff.gpu_name, "Adreno 610") == 0);
	CHECK(eff.max_threads_per_threadgroup == 256u);
	CHECK(eff.max_threadgroup_memory == 8192u);
	CHECK(eff.min_linear_texture_alignment == 256u);
	CHECK(eff.sample_count_mask == ((1u << 1) | (1u << 2)));
	CHECK(hm_gpu_caps_supports_sample_count(&eff, 2u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 4u));
	CHECK(eff.max_buffer_length == (64ull << 20));
	CHECK(eff.max_viewport_count == 4u);
	CHECK(eff.feature_flags == (HM_GPU_CAP_UBWC | HM_GPU_CAP_3D));

	/* 4. Higher-limit GPU: driver ceiling clamps everything; featureProfile never rises above 1 */
	memset(&hw, 0, sizeof(hw));
	hw.present_mask = HM_GPU_FIELD_ALL;
	hw.chip_id = 0x07040000u;
	snprintf(hw.gpu_name, sizeof(hw.gpu_name), "%s", "Adreno 740");
	hw.feature_profile = 9u; /* must be ignored: driver owns featureProfile */
	hw.max_threads_per_threadgroup = 2048u;
	hw.max_threadgroup_memory = 65536u;
	hw.min_linear_texture_alignment = 16u; /* looser than driver's 64 B -> driver's 64 B wins */
	hw.sample_count_mask = (1u << 1) | (1u << 2) | (1u << 4) | (1u << 8) | (1u << 16);
	hw.max_buffer_length = 1024ull << 20;
	hw.max_viewport_count = 32u;
	hw.feature_flags = 0xffffffffu;

	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(eff.feature_profile == 1u);
	CHECK(strcmp(eff.gpu_name, "Adreno 740") == 0);
	CHECK(eff.max_threads_per_threadgroup == 1024u);
	CHECK(eff.max_threadgroup_memory == 32768u);
	CHECK(eff.min_linear_texture_alignment == 64u);
	CHECK(eff.sample_count_mask == HM_GPU_SAMPLE_MASK_1_2_4);
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 8u));
	CHECK(!hm_gpu_caps_supports_sample_count(&eff, 16u));
	CHECK(eff.max_buffer_length == (256ull << 20));
	CHECK(eff.max_viewport_count == 16u);
	CHECK(eff.gpu_core_count == 2u); /* clamped to driver ceiling (2) */
	CHECK(eff.feature_flags == drv.feature_flags);

	/* 4b. Explicit gpu_core_count in hw: clamped by driver ceiling, 0 falls back */
	memset(&hw, 0, sizeof(hw));
	hw.present_mask = HM_GPU_FIELD_GPU_CORES;
	hw.gpu_core_count = 8u;
	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(eff.gpu_core_count == 2u);
	hw.gpu_core_count = 1u;
	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(eff.gpu_core_count == 1u);

	/* 5. Partial NamiGPUCaps & 3D-disabled viewport clamp & disjoint sample-count safety */
	memset(&hw, 0, sizeof(hw));
	hw.present_mask = HM_GPU_FIELD_GPU_NAME | HM_GPU_FIELD_MAX_THREADS |
	                  HM_GPU_FIELD_MAX_VIEWPORTS | HM_GPU_FIELD_HW_FLAGS | HM_GPU_FIELD_SAMPLE_MASK;
	snprintf(hw.gpu_name, sizeof(hw.gpu_name), "%s", "CustomGPU");
	hw.max_threads_per_threadgroup = 768u;
	hw.max_viewport_count = 16u;
	hw.feature_flags = HM_GPU_CAP_NONUNIFORM_TG; /* 3D bit clear -> max_viewport_count must clamp to 1 */
	hw.sample_count_mask = (1u << 8);            /* disjoint from driver -> 1x still guaranteed */

	hm_gpu_caps_intersect(&hw, &drv, &eff);
	CHECK(strcmp(eff.gpu_name, "CustomGPU") == 0);
	CHECK(eff.max_threads_per_threadgroup == 768u);
	CHECK(eff.max_threadgroup_memory == 16384u); /* missing -> conservative fallback */
	CHECK(eff.max_viewport_count == 1u);         /* 3D off -> 1 */
	CHECK(eff.sample_count_mask == HM_GPU_SAMPLE_MASK_1);
	CHECK(eff.feature_flags == HM_GPU_CAP_NONUNIFORM_TG);

	/* 6. Flag string formatter */
	char fl[96];
	hm_gpu_caps_flags_str(0u, fl, sizeof(fl));
	CHECK(strcmp(fl, "none") == 0);
	hm_gpu_caps_flags_str(HM_GPU_CAP_UBWC | HM_GPU_CAP_3D, fl, sizeof(fl));
	CHECK(strcmp(fl, "ubwc,3d") == 0);

	printf("hm_caps_test: %s (%d failures)\n", g_fails ? "FAILED" : "ok", g_fails);
	return g_fails != 0;
}
