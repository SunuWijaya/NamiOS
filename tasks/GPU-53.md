# GPU-53: iPhone Metal capability parity, BC1-BC7/texture formats, and MSAA/PrimID fragment shader wiring (G1.8, G2.1, G3.1, G3.2, G3.6)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-53` (worktree `~/wt27/GPU-53`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (unlocks faster MPS/CoreImage/WebGPU/libANGLE/CoreRE codepaths via accurate device caps & alignment getters, adds HW-native BC1–BC7 + missing texture formats, and wires already-lowered MSAA/PrimID fragment shader features in `render_encode.cpp`) / 3/5 |
| Phone use | medium (host tests + `ir3sweep` + `hm3dtest` new cases + `NamiMetal.bundle` deploy + UI/Maps/Safari/Vision regression check + UBWC-off `pa27 shot`) |
| Owner needed | no |
| Depends on | `GPU-50` (shader/compiler stability; cache-seed rebuild if shader lowering changes) |
| Related | `docs/gpu-driver-audit-2026-12.md`, `GPU-44`, `GPU-50`, `GPU-52`, `GPU-55` |
| Learnings | `hmetal`, `perf` |
| Visual check | yes (UBWC-off `pa27 shot --panel` of UI, Maps, and Safari WebGL/WebGPU demos + `hm3dtest` MSAA/BC cases; restore UBWC afterward) |
| Kernel changes | none |

## Problem

Comparing `NamiMetal` against iOS 27.3 (`24C69`) Apple A13 `AGXMetalA13` and consumer frameworks (`MPSCore`, `CoreImage`, `WebGPU`, `libANGLE`, `CoreRE`, `VFX`, `QuartzCore`) in `docs/gpu-driver-audit-2026-12.md` surfaced three high-ROI, hardware-native Adreno 620 parity gaps:

1. **Conservative device capability profile & missing alignment/MPS getters (`G2.1`, `G1.8`, `G5.3`):**
   - `metal/plugin/HMPluginDevice.m:751` returns `featureProfile == 1` (Apple2/Common1 vs A13's `7` Apple6/Common3), and `:1007-1035` omits overrides for `gpuCoreCount`, `supportsSIMDReduction`, `supportsSIMDShufflesAndBroadcast`, `supportsSIMDShuffleAndFill`, `supportsQuadShufflesAndBroadcast`, `supportsWritableArrayOfTextures`, `supportsArrayOfTextures`, `supports32BitFloatFiltering`, `supportsReadWriteTextureArgumentsTier2`, `readWriteTextureSupport`, `maxComputeTextures`, `maxFragmentTextures`, `supportsMemorylessRenderTargets`, `supportsBufferWithIOSurface` / `newBufferWithIOSurface:`, and `supportsProgrammableBlending` / `maxFramebufferStorageBits` (`G5.3`). This pushes `MPSCore`/`Vision`/`CoreImage`/`WebGPU`/`libANGLE`/`CoreRE`/`MetalFX` onto conservative fallback paths.
   - `HMPluginDevice.m:2898-2928` also leaves `deviceLinearReadOnlyTextureAlignmentBytes` and `iosurfaceTextureAlignmentBytes` unoverridden (A620 requires 64B pitch/offset alignment), causing unaligned surfaces to fall into CPU shadow-copy + diff write-back at `HMPluginResources.m:978-1002, 1353-1415`.
2. **Missing HW-native BC1–BC7 & texture formats/types (`G3.1`, `G3.6`):**
   - `metal/core/texture.cpp:146-310` (`kFormats`) and `texture.hpp:78-170` contain ASTC/ETC2/EAC/PVRTC but **zero BC1–BC7 formats** (`MTLPixelFormatBC1_RGBA`..`BC7_RGBAUnorm_sRGB`, 130–143) despite native Adreno 620 TP support (`FMT6_DXT1/3/5`, `FMT6_RGTC1/2`, `FMT6_BPTC_*` in Mesa `fd6_format_table.c`), and `supportsBCTextureCompression` returns base `NO` (24 call sites in `libANGLE`/`WebGPU`).
   - Also missing: `RGB9E5Float` (`FMT6_9_9_9_E5_FLOAT`), `RGB10A2Uint` (`FMT6_10_10_10_2_UINT`), `R8Unorm_sRGB`/`RG8Unorm_sRGB`, `ABGR4Unorm`/`A1BGR5Unorm`, `MTLTextureType2DMultisampleArray` (`HMPluginDevice.m:2185-2189` refuses `type > 3D`; 17 queries in `CoreRE`), and `MTLTextureTypeTextureBuffer` (`air_intrinsics.c:2389`, `A6XX_TEX_BUFFER`).
3. **MSAA & Primitive-ID fragment shader features already lowered in AIR but refused in backend (`G3.2`):**
   - `air_to_nir.c` already lowers `sample_id`, `sample_mask_in`, `sample_mask`, `centroid`, and `patch_id`, yet `metal/core/render_encode.cpp:1877-1896` (and `compiler.cpp:1137-1152, 2733-2752`) refuses stencil-ref output, sample-mask out, sample-id/sample-mask in, centroid/per-sample barycentrics, per-sample shading, and `readsPrimid`; `air_intrinsics.c:1680` refuses `get_sample_position` (`get_num_samples` also missing). All are HW-native on Adreno 620.

## Goal

Expose accurate Adreno 620 Metal capability and alignment getters, add HW-native BC1–BC7 and missing texture formats/types, and wire MSAA/Primitive-ID/stencil-ref fragment shader features through `render_encode.cpp` with full test coverage.

## Steps

1. **Accurate capability & alignment overrides (`G2.1`, `G1.8`):**
   - Override `deviceLinearReadOnlyTextureAlignmentBytes` and `iosurfaceTextureAlignmentBytes` (64B) in `HMPluginDevice.m:2898-2928` and verify reduced shadow-copy hits on QuartzCore/CoreImage surfaces.
   - Override A620-supported getters in `HMPluginDevice.m:1007-1035`: `gpuCoreCount` (verify A620 SP count vs MPS expectations), `supports32BitFloatFiltering`, `supportsSIMDReduction`, `supportsSIMDShufflesAndBroadcast`, `supportsSIMDShuffleAndFill`, `supportsQuadShufflesAndBroadcast`, `supportsWritableArrayOfTextures`, `supportsArrayOfTextures`, `readWriteTextureSupport`, `maxComputeTextures`/`maxFragmentTextures`, `supportsMemorylessRenderTargets`, and implement `supportsBufferWithIOSurface` / `newBufferWithIOSurface:` (via `BoImport`).
   - Audit bumping `featureProfile` (`HMPluginDevice.m:751`) behind an A/B env knob (e.g., `HM_FEATURE_PROFILE`), verifying no framework assumes unsupported tile shaders (`G5.2`), mesh shaders (`G5.4`), or fixed wave32 (`G2.2`). Only expose `supportsProgrammableBlending` (`G5.3`) once 4x MSAA GMEM `fbRead` (`GPU-52`) is verified or gated cleanly.
2. **BC1–BC7 & missing texture formats/types (`G3.1`, `G3.6`):**
   - Add BC1–BC7 formats to `texture.cpp` `kFormats` / `texture.hpp`, clean up the dead range check at `HMPluginEncoders.m:426`, and return `YES` for `supportsBCTextureCompression`.
   - Add `RGB9E5Float`, `RGB10A2Uint`, `R8Unorm_sRGB`/`RG8Unorm_sRGB`, `ABGR4Unorm`/`A1BGR5Unorm`, `MTLTextureType2DMultisampleArray` (`HMPluginDevice.m:2185-2189` + `texture.cpp` slice/array layout), and `MTLTextureTypeTextureBuffer` (`A6XX_TEX_BUFFER` + `air_intrinsics.c:2389`).
3. **Wire MSAA / Primitive-ID / stencil-ref fragment shader features (`G3.2`):**
   - Wire `render_encode.cpp:1877-1896` and `compiler.cpp:1137-1152, 2733-2752` for `sample_id`, `sample_mask` in/out, centroid & per-sample barycentrics (`RB_INTERP_CNTL` / `GRAS_CL_INTERP_CNTL` / `SP_PS_IN_REG` per Turnip), per-sample shading, `stencil_ref` export, and `readsPrimid` (`PC_PRIMITIVE_CNTL_0` / `VPC_CNTL_0`).
   - Implement `get_sample_position` (`air_intrinsics.c:1680`) and `get_num_samples` for A620's fixed MSAA sample patterns.
4. **Test, sweep, and verify on device:**
   - Add host unit tests (`texture` BC1–BC7 & new formats, `render_encode` MSAA/PrimID/stencil-ref, `caps` getters) and new `hm3dtest` cases (BC1–BC7 sampling, `sample_id`/`sample_mask`/centroid/per-sample shading, `primitive_id`, `stencil_ref`, `RGB9E5`/`RGB10A2Uint`, `TextureBuffer`, `2DMultisampleArray`).
   - Run `ir3sweep`, rebuild `NamiMetal.bundle` (and cache seed if AIR/NIR codegen changed), deploy via `pa27`, run `hm3dtest`, `visiontest`, Safari WebGL/WebGPU checks, and UI/Maps UBWC-off `pa27 shot --panel`.

## Done when

- **host tests:** Upstream, `transport_test`, and `e2e` host suites pass with new tests for BC1–BC7, new formats/types, MSAA/PrimID/stencil-ref, and capability/alignment getters; `ir3sweep` passes with 0 unexpected regressions.
- **verified (driver):** `hm3dtest` passes all new BC1–BC7, MSAA/PrimID/stencil-ref, `TextureBuffer`, `2DMultisampleArray`, and capability tests on Adreno 620 hardware.
- **verified (userland):** Home, Control Center, Maps, `visiontest` (equal or faster, bit-identical), and Safari WebGL/WebGPU pages render cleanly with 0 new Metal refusals; UBWC-off `pa27 shot --panel` is clean (UBWC restored afterward); >=5 min uptime with 0 panics or new CRASHes.

## Stop and report if

- Raising `featureProfile` causes any Apple framework (`QuartzCore`, `CoreImage`, `MPSCore`, `VFX`, `CoreRE`, `libANGLE`) to select a wave32-hardcoded shader or unsupported tile/imageblock path (keep `featureProfile` conservative and rely on individual capability overrides).
- Any BC format swizzle or sRGB decoding differs on Adreno 620 silicon from Mesa's `fd6_format_table.c` (verify against `hm3dtest` known-color block fixtures).

## Result log

- 2026-12-25 (audit): Created from `docs/gpu-driver-audit-2026-12.md` (Gaps `G1.8`, `G2.1` [line `HMPluginDevice.m:751` per `#20`], `G3.1`, `G3.2`, `G3.6`, `G5.3`).
- 2026-12-28 08:14 GPU-53/antigravity [r27-gpu51-1 (5F3F5777)]: Audited caps/formats/MSAA-PrimID paths (read hmetal L41/L47/L49/L70-L77/L84/L94-L109, metal L1, gpu L4, audit doc, Mesa fd6/tu/ir3). Next: implement Pillar 1 caps/alignment overrides.
- 2026-12-28 09:05 GPU-53/antigravity [r27-gpu51-1 (5F3F5777)]: Implemented & verified GPU-53 (zero kernel changes): capability/64B-alignment overrides + newBufferWithIOSurface:, all 14 BC1-BC7 + RGB9E5/RGB10A2Uint/R8-RG8sRGB/ABGR4/A1BGR5 + 2DMultisampleArray + TextureBuffer, and fragment MSAA/PrimID/stencil-ref/get_sample_position/get_num_samples wiring. Host tests green (531/531 upstream MESA=1, 23/23 transport, 262/262 e2e, hm_caps_test, hm_env_test), ir3sweep 7100/8310 (0 regressions), hm3dtest 81/81 on Pixel 5 Adreno 620, warm visiontest 4/4 bit-identical & equal/faster, UBWC-off --panel shots clean (Home/CC/Safari WebGL + Maps, UBWC restored), 5m22s clean uptime (0 panics/CRASHes/new refusals). Ready for review/merge.
- 2026-12-28 (implementation & verification on `task/GPU-53`, zero kernel changes):
  - **Pillar 1 — Capability & 64 B alignment overrides (`G1.8`, `G2.1`, `G5.3`):** Added `gpu_core_count` (`2` for Adreno 620, fallback `1`) to `metal/plugin/hm_gpu_caps.h`; added `hakios_metal_buffer_new_iosurface` (wrapping `surfaceBuffer()` / `BoImport`) and `NamiMetalBuffer` IOSurface init/getters; overrode `gpuCoreCount`, `supports32BitFloatFiltering`, `supportsSIMDReduction`, `supportsSIMDShufflesAndBroadcast`, `supportsQuadShufflesAndBroadcast`, `supportsQuadGroup`, `supportsSIMDGroup`, `supportsArrayOfTextures`, `supportsWritableArrayOfTextures`, `supportsReadWriteTextureArguments`, `supportsReadWriteTextureArgumentsTier2`, `readWriteTextureSupport` (`MTLReadWriteTextureTier2`), `maxComputeTextures`/`maxFragmentTextures` (31), `supportsMemorylessRenderTargets`, `supportsBCTextureCompression`/`isBCTextureCompressionSupported`, `supportsTexture2DMultisampleArray`, `supportsBufferWithIOSurface`/`newBufferWithIOSurface:`, and all 64 B linear/IOSurface texture alignment getters (`deviceLinearReadOnlyTextureAlignmentBytes`, `iosurfaceTextureAlignmentBytes`, `iosurfaceReadOnlyTextureAlignmentBytes`, `linearTextureAlignmentBytes`, `linearTextureArrayAlignmentBytes`, `minConstantBufferAlignmentBytes`, plus 4096 B slice/nocopy alignment) behind `HM_PARITY_CAPS` (default `1`). Kept `supportsSIMDShuffleAndFill = NO` (blocked on `GPU-55`), kept `featureProfile = 1` default behind `HM_FEATURE_PROFILE` A/B knob (audit showed `HM_FEATURE_PROFILE=4` causes Apple3 shader cache misses in Vision), and kept `supportsProgrammableBlending` at `_MTLDevice` Apple2 baseline (`YES` for framebuffer fetch) with `maxFramebufferStorageBits` gated behind `HM_PROG_BLEND_CAP` (default `0`, until `GPU-52`).
  - **Pillar 2 — BC1–BC7 & missing formats/types (`G3.1`, `G3.6`):** Added all 14 BC1–BC7 formats (`130..153`: `FMT6_DXT1/3/5`, `FMT6_RGTC1/2`, `FMT6_BPTC_*`), `R8Unorm_sRGB` (11), `RG8Unorm_sRGB` (31), `A1BGR5Unorm` (41, with TP `FMT6_1_5_5_5_UNORM`/`WXYZ` vs RB `FMT6_5_5_5_1_UNORM`/`XYZW` split), `ABGR4Unorm` (42, `FMT6_4_4_4_4_UNORM`/`XYZW`), `RGB10A2Uint` (91, `FMT6_10_10_10_2_UINT`), `RGB9E5Float` (93, `FMT6_9_9_9_E5_FLOAT`, sampled-only), `MTLTextureType2DMultisampleArray` (type 8), and `MTLTextureTypeTextureBuffer` (type 9, `A6XX_TEX_BUFFER`, `texture_buffer_1d` `read`/`write`/`get_width` in `air_intrinsics.c` skipping trailing iOS 27 `i32 1` flag). Replaced hardcoded format range check at `HMPluginEncoders.m:426` with `hakios_metal_format_block()`.
  - **Pillar 3 — MSAA / PrimID / Stencil-ref fragment shader wiring (`G3.2`):** Lowered `air.primitive_id` (fragment `VARYING_SLOT_PRIMITIVE_ID = 21`, flat, zero VS outputs), `air.get_sample_position` (`rgetpos + (0.5, 0.5)`), and `air.get_num_samples` (derived from `rgetpos(0)` -> 1/2/4 dynamically); set `nir->info.fs.uses_sample_shading = true` in `air_to_nir.c` on `air.sample_id` and `air.sample` inputs; wired `VFD_CONTROL_6.PRIMID4PSEN` (and `vfdSame` cache key), `PC_PS_CNTL.PRIMITIVEIDEN`, `VPC_CNTL_0.PRIMIDLOC`, `RB/GRAS_SAMPLE_CNTL.PER_SAMP_MODE`, `GRAS_LRZ_PS_INPUT_CNTL`, `RB_RENDER_CONTROL1`, `SP/RB_FS_OUTPUT_CNTL0` (`SAMPMASK` + `STENCILREF`), `sbKey` bits 31–33, `A6XX_LATE_Z`, and LRZ guards in `render_encode.cpp` / `link.cpp` / `compiler.cpp`.
  - **Host tests (`host-only`):** `metal/tests` (`MESA=1 CHIP=a620`): **531/531 pass**; `transport_test` (a620): **23/23 pass**; `e2e` (a620): **262/262 pass** (21 skipped); `hm_caps_test`: **0 failures**; `hm_env_test`: **0 failures**; `ir3sweep` across all 29 iOS 27.3 system metallibs: **7100/8310 compiled**, 0 crashes, 0 regressions, 0 refusals for `primitive_id`/`get_sample_position`/`get_num_samples`/`texture_buffer`.
  - **Driver verification (`verified (driver)` on Pixel 5 Adreno 620, `r27-gpu51-1`):** `hm3dtest` **81/81 passed, 0 failed**, including all 6 new GPU-53 suites:
    - `gpu53caps`: `cores=2 bc=1 msarr=1 iosurfBuf=1(rt=1) align=64/64 progBlend=1 simdFill=0`
    - `bc1-7`: `14 formats, 0 bad` (all 14 BC1–BC7 formats decode bit-exact on Adreno 620 matching `fd6_format_table.c`)
    - `newfmts`: `e5=ff4080ff(1) u10=ff3e7df9(1) r8s=ff000080 rg8s=ff003780(1) abgr4=ff0088ff(raw=f80f,1) a1bgr5=ff0084ff(raw=fc01,1)`
    - `texbuf`: `width=256 out[17]=(18.0,36.0,3.5,5.0) ok`
    - `msarray`: `s0=ff0000ff s1=ff00ff00 s2=ffff0000 ok`
    - `msaa_frag`: `primid=(ff0000ff,ff00ff00,1) ms1x(n=1 p0=0.50,0.50 ok=1) ms2x(n=2 p0=0.75,0.75 ok=1) ms4x(n=4 p0=0.38,0.12 ok=1) smask=(ff7f7f7f,ff00ffff,diag=ff00ff7f,1) bary=ff807d80(1) stref=(ff00ff00,ff000000,1)`
  - **Userland & visual verification (`verified (userland)` on Pixel 5 `r27-gpu51-1`):**
    - Rebuilt shader cache seed for `hm-stage-format 10 mesa 25.0.7+b898dd2c69e5` (`6014 stages, 15 masks, 1440 fns`, `36.91 MiB`) and deployed alongside `NamiMetal.bundle` (`sha d686ddd819897ec5`).
    - Warm `visiontest 1`: **4/4 bit-identical hashes**, equal or faster than `main` baseline (`ClassifyImageRequest` 1909 -> **1824 ms** `63e124ad31912f1a`, `GenerateImageFeaturePrintRequest` 363 -> **363 ms** `586eb474e73047a0`, `GenerateForegroundInstanceMaskRequest` 1737 -> **1629 ms** `c9ef85ff7ccc2f3d`, `GenerateAttentionBasedSaliencyImageRequest` 532 -> **528 ms** `a983f54fa409ffe4`).
    - UBWC-off `pa27 shot --panel` verified clean on Home (`gpu53-home-1228-090100.png`), Control Center (`gpu53-cc-1228-090141.png`), and Safari WebGL (`gpu53-safari-1228-090223.png`, spinning WebGL cube rendering cleanly), plus Maps (`gpu53-maps-ios-ios-1228-090311.png`); UBWC scanout restored (`nami.display.ubwc_disp: 0 -> 1`, 90 Hz, 0 UBWC errors, 0 dropped frames).
    - Live uptime `5m 22s` (`08:59:01` -> `09:04:23`) with **0 panics, 0 CRASHes, 0 watchdogs, 0 new Metal refusals**. Ready for review/merge.
- 2026-12-28 09:06 coordinator/antigravity [r27-gpu51-1 (5F3F5777)]: merged: task/GPU-53 verified (userland) live on Pixel 5 (r27-gpu51-1 + NamiMetal d686ddd8: hm3dtest 81/81 incl. 14/14 BC1-BC7 & MSAA/PrimID/stencil-ref/TexBuf/2DMSArray, ir3sweep 7100/8310 0 regressions, visiontest 4/4 bit-identical & faster, UBWC-off shots clean, 5m22s 0 panics) + 816+ host tests; merged into local main [no new learnings: GPU-53 already recorded hmetal learnings in 2c33c09e and fd134b5f; this close-out is the coordinator merge only]
