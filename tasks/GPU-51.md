# GPU-51: Cut Metal CPU/transport/kernel submit overhead and compute serialization (Perf #5, #7-#10, G1.5)

| | |
|---|---|
| State | done |
| Owner | GPU-51/gemini |
| Branch | `task/GPU-51` (worktree `~/wt27/GPU-51`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (eliminates 256 KiB WC slab `memset`, `tb24` EL1 clock traps, per-CB/BO IOKit round-trips, 5x kernel IOSurface lock churn, full-surface flushes, and unconditional compute WFI serialization) / 3/5 |
| Phone use | heavy (1–2 `pa27 cycle` RAM boots for kernel submit/transport ABI changes, `NamiMetal.bundle` deploy, same-boot A/B `transition-bench.py` / `realuse-bench.py` + Vision/CoreImage/RenderBox microbenchmarks) |
| Owner needed | no |
| Depends on | `GPU-48` (touches `SweetAccelerator.cpp`, `SweetSurfaceCoh.cpp`, `native_adreno_transport.cpp`), `GPU-49` (touches `compute.cpp`, `command.cpp`) |
| Related | `docs/gpu-driver-audit-2026-12.md`, `GPU-48`, `GPU-49`, `GPU-46`, `GPU-32` |
| Learnings | `hmetal`, `perf`, `surface` |
| Visual check | no (enable UBWC-off `pa27 shot --panel` if dirty-range `coh_flush` is implemented) |
| Kernel changes | commits on `task/GPU-51` in `xnu/src` (`iokit/Kernel/arm/nami/SweetAccelerator.cpp`, `SweetGPUABI.h`, `SweetSurfaceCoh.cpp`) plus `metal/` |

## Problem

NamiMetal and the defer thread account for ~28% of `backboardd`'s display-thread CPU time (`16%` NamiMetal + `12%` waiting on defer, `hmetal` L28), while compute-heavy apps (RenderBox, CoreImage, MPS, Vision) serialize every dispatch. The 2026-12-25 audit (`docs/gpu-driver-audit-2026-12.md`) pinpointed 5 high-leverage CPU, transport, kernel-submit, and compute-serialization bottlenecks:

1. **Recycled 256 KiB command slabs `memset(0)`'d in Write-Combined memory (`Perf #7`):**
   - `metal/include/hakios-metal/command.hpp:1108` declares `takeSlab(..., bool zero = true)`. `CommandBuffer::piece()` (`command.cpp:303`) calls `queue_.takeSlab(kSlabBytes, why)` with default `zero = true`, so `CommandQueue::takeBuffer` (`command.cpp:499, 514`) runs `memset(b->contents(), 0, 262144)` on uncached WC memory on every slab reuse—even when a CB only uses 4–16 KiB.
2. **Remaining `steady_clock::now()` / `mach_continuous_time()` EL1 traps under `tb24=1` (`Perf #8`):**
   - Under `tb24=1`, `steady_clock::now()` and `mach_continuous_time()` trap to EL1 (~361 ns vs ~63 ns fast `mach_absolute_time()` after KRN-14, `perf` L35/L46), yet remain on hot paths:
     - `metal/core/c_api.cpp:23, 133, 259, 283` (`Deferrer::run` 150 us spin loop + `drain()`).
     - `metal/core/gpu.cpp:91, 272, 367` (`cacheGive`, `newBo` called twice per BO).
     - `metal/core/command.cpp:94, 241, 376, 405, 502, 521, 1236` (`poolNowNs()`) and `:1346, 1348, 1352, 1401, 1635, 1637, 1884, 1901` (`transport().nowNs()`).
     - `metal/transport/native_adreno_transport.cpp:410` (`nowNs()` calls `mach_continuous_time()`).
3. **Redundant IOKit/Mach round-trips on BO lifecycle, every CB completion, and `gpuStampsOn()` (`Perf #9`):**
   - `CommandQueue::waiter()` (`command.cpp:1854, 1912`) calls `gpu_.faults()` (`NativeAdrenoMethodGetStatus`) after *every* `gpu_.wait()`, even on `e == 0` (needed today because GPU resets complete fences with `e == 0`).
   - `gpuStampsOn()` (`command.cpp:1317, 1513`) defaults ON, issuing `GetTimestamp` IOKit calibration every 500 ms + allocating a slab piece + 2x `CP_REG_TO_MEM` per CB even when no profiler/consumer reads `gpuTimes()`.
   - `native_adreno_transport.cpp:486-520, 725-730`: BO alloc takes 4 kernel calls (`BoAlloc` + `BoMap` + `BoCpuMap` + `IOConnectMapMemory64`) and free takes 3, serialized under `lock_`; `surface()`/`surfaceUbwc()` (`:594, 615`) linearly scan `bos_`; `Gpu::submit` (`gpu.cpp:456-515`) heap-allocates `std::vector`s per submit.
4. **Kernel submit-path 5x IOSurface lock/lookup churn & full-surface cache flushes (`Perf #10`):**
   - `xnu/src/iokit/Kernel/arm/nami/SweetAccelerator.cpp:1330-1365` iterates the collected surface ID array across 5+ helpers (`gpu_hold(PENDING)`, `coh_before`, `scan_wait`, `xring_wait`, `coh_after`, `gpu_hold(fence)`), repeatedly calling `sweet_surface_copy(ids[i])` + `release()` under the global IOSurface lock.
   - `xnu/src/iokit/Kernel/arm/nami/SweetSurfaceCoh.cpp:41-57` (`coh_flush`) flushes/invalidates the entire surface even when CPU dirtied 1 byte (e.g., glyph/tile uploads).
5. **Compute encoder serialization & per-dispatch CPU churn (`Perf #5` + `G1.5`):**
   - `metal/core/compute.cpp:695` emits `stream.waitForIdle()` after *every* `CP_EXEC_CS` even under `HM_CS_BATCH=1`, and `:818-889` allocates a fresh `kTableBytes` piece, zero-fills 2560 B, heap-allocates vectors, encodes into a temporary `pm4::Stream added`, then re-decodes every packet back into `stream_`.
   - `HMPluginCommandBuffer.m:578-598, 750-776` and `HMPluginEncoders.m:965` lack AGX-style back-to-back compute encoder coalescing (`tryCoalescingPreviousComputeCommandEncoderWithConfig:`).

## Goal

Cut NamiMetal CPU encoding, transport/IOKit round-trip, kernel submit-path, and compute-serialization overhead measurably across UI transitions and compute workloads (Vision/CoreImage/RenderBox) with zero regressions.

## Steps

1. **WC slab zeroing (`Perf #7`) & `mach_absolute_time()` clocks (`Perf #8`):**
   - Pass `zero = false` at `command.cpp:303` and audit every `piece()` caller so only callers requiring zeroed memory zero their exact sub-allocated range.
   - Switch internal timing/spin/trim clocks in `c_api.cpp`, `gpu.cpp`, `command.cpp`, and `native_adreno_transport.cpp:410` to `mach_absolute_time()` (matching `HMPluginTelemetry.m:314-322` `hm_now()`). Keep kernel `WaitFence` timeout units consistent with `NamiAccelerator`.
2. **IOKit/transport & `gpuStampsOn()` overhead (`Perf #9`):**
   - Extend `WaitFence` response (`SweetGPUABI.h` / `NativeAdrenoABI.h`, versioned/backward-compatible) to return the fault counter inline so `waiter()` (`command.cpp:1912`) skips the per-CB `GetStatus` call while still detecting GPU resets.
   - Gate `gpuStampsOn()` (`command.cpp:1317, 1513`) so timestamps only run when needed (`tuning_`, `HM_PROF`, `HM_UBWC_STANDIN` trial, `HM_FRAMECAP`, or a client reads `gpuTimes()`).
   - Add a combined `BoAllocMap` selector (or fold `BoMap`/`BoCpuMap` into `BoAlloc`), index `bos_` by surface ID in `native_adreno_transport.cpp:594, 615`, and reuse vectors/stack arrays in `Gpu::submit` (`gpu.cpp:456-515`).
3. **Kernel submit single-retain surface array & dirty-range `coh_flush` (`Perf #10`):**
   - Retain `SweetSurface*` pointers once in `v2CollectSurfaces` (`SweetAccelerator.cpp:1330-1365`), pass the pointer array through all submit phases, and release once at the end.
   - Prototype optional dirty page/byte range tracking for `coh_flush()` (`SweetSurfaceCoh.cpp:41-57`), gated by a `nami.*` sysctl for clean A/B and safety.
4. **Compute encoder coalescing & hazard-driven WFI (`Perf #5` + `G1.5`):**
   - Track open compute encoders in `NamiMetalCommandBuffer` (`HMPluginCommandBuffer.m:750-776`) to coalesce back-to-back compatible compute encoders.
   - In `compute.cpp:695, 818-889`, track per-buffer/texture read/write hazards across consecutive dispatches (preserving `HM_HEAP_ALIAS` safety, `hmetal` L82) so `waitForIdle()` + cache invalidate is emitted only on true RAW/WAW/WAR hazards; encode directly into `stream_` without the temporary `pm4::Stream` round-trip and reuse descriptor scratch buffers.
5. **Benchmark & verify:**
   - Run host suites (`transport_test`, `e2e`, upstream) and `python3 tools/xnu-diff-audit.py --check`.
   - Build kernel + `NamiMetal.bundle`, RAM-boot via `pa27 cycle`, and run same-boot interleaved A/B with `transition-bench.py` / `realuse-bench.py`, `tsample` on `backboardd`, and `visiontest` / CoreImage compute microbenchmarks.

## Done when

- **host tests:** Upstream, `transport_test`, and `e2e` host suites pass with 0 failures (including new compute hazard-barrier and transport tests); `python3 tools/xnu-diff-audit.py --check` passes.
- **verified (driver):** `hm3dtest` passes all cases; per-CB `GetStatus` calls drop to 0 on normal completions; `NamiAccelerator` submit path holds each `SweetSurface*` once per submit; `visiontest` results remain bit-identical under hazard-driven compute WFI.
- **verified (userland):** Same-boot A/B shows measurable reduction in `backboardd` NamiMetal/defer CPU share (`tsample` / `pa27 trace`) and/or `visiontest`/compute wall time, with equal-or-better `transition-bench.py` / `realuse-bench.py` pacing; >=5 min uptime with 0 panics or new CRASHes.

## Stop and report if

- Passing `zero = false` to `takeSlab()` exposes an uninitialized descriptor/constant slot (identify the caller and zero only its slice).
- Hazard-driven compute WFI causes non-bit-identical output on `visiontest` or CoreImage under `HM_HEAP_ALIAS=1` (keep a conservative alias barrier on heap-backed textures/buffers and report).

## Result log

- 2026-12-25 (audit): Created from `docs/gpu-driver-audit-2026-12.md` (Perf #5, #7–#10; Gap `G1.5`; line citations corrected per `#18`).
- 2026-12-28 07:15 GPU-51/gemini [r27-usr18-1 (4F42FF28)]: Started GPU-51 on task/GPU-51 (from main 33f9298f, phone on r27-usr18-1). Read learnings: hmetal L28, L66, L82, L85-L87, L99-L107; perf L35, L46, L48, L51, L53, L66-L68; surface L1-L10. Next: inspect Metal core/transport/plugin and kernel NamiAccelerator/NamiSurfaceCoh/nami_surface code.
- 2026-12-28 08:05 GPU-51/gemini [r27-gpu51-1 (5F3F5777)]: Ready for review/merge on task/GPU-51 (122251b0): Perf #5/#7-#10/G1.5 implemented and verified (host: 527+23+261 tests 0 fail, 17/17 kexts + QEMU virt PASS, layer-audit/abi/xnu-diff-audit PASS; driver: hm3dtest 75/75, visiontest 4/4 bit-identical, hmbench W2-W12 bit-identical & -7..-27% enc / -6..-17% commit, faultsDone 23-26us -> 0.3us -98.6%, gpuSubmit-ioSubmit -60..-66%, csmicro -4.5..-7.1% enc; userland: same-boot ABAB realuse-bench display CPU -3.2..-4.8%, home-flicks 1v +3.0pp / judder -62%, switcher hitch3+ 0.0%; 22+ min uptime panic 0 CRASH 0; merge-check GPU-51 ok). Phone left awake in iOS on r27-gpu51-1 + new NamiMetal (46bf3178). Next: review and merge task/GPU-51 into main.
- 2026-12-28 (`task/GPU-51`, commits `ca94b94a` + `15de69c8`): Implemented all 4 optimization pillars (Perf #5, #7–#10, G1.5):
  1. **WC slab zeroing (`Perf #7`) & `mach_absolute_time()` clocks (`Perf #8`):** `CommandBuffer::piece()` passes `zero = false` to `takeSlab`/`takeBuffer` (with explicit 32 B visibility-table zeroing in `render_encode.cpp`); switched internal timing/spin/trim clocks in `c_api.cpp`, `gpu.cpp`, `command.cpp`, `prof.hpp`, `trace.hpp`, `native_adreno_transport.cpp`, `HMPluginTelemetry.m`, `HMPluginCommandBuffer.m` to `mach_absolute_time()` (`tb24=1` 63 ns locore fast-path) and guarded `trace::nowNs()` in `gpu.cpp`.
  2. **IOKit/transport round-trips & gated `gpuStampsOn()` (`Perf #9`):** Added backward-compatible `NativeAdrenoParamsWaitFenceStatus` (`WaitFence` inline `faults`/`suspends` reply) and `NativeAdrenoMethodBoAllocMap` (`NativeAdrenoParamsBoAllocMap`, 1-call alloc + SMMU map + CPU map token); added O(1) `surfaceToHandle_` index in `native_adreno_transport.cpp`; replaced per-submit heap `std::vector`s in `Gpu::submit()` with stack arrays; gated auto-mode `gpuStampsOn()` to profiling/tuning/framecap/standin/explicit-request paths only (`hakios_metal_cb_set_gpu_stamps()`).
  3. **Kernel submit single-retain surface array & optional dirty-page `coh_flush` (`Perf #10`):** Added handle-batch ops (`retain_batch`, `release_batch`, `gpu_hold_handles`, `coh_before_handles`, `coh_after_handles`, `xqueue_wait_handles`) to `core/nami_surface.{h,c}` (`NAMI_KPI_ABI_VERSION = 1u`, `deprecated: 0`); `NamiAccelerator` retains each `NamiSurface*` once per submit under a single lock; prototyped pmap dirty-page `coh_flush` gated by `nami.gpu.coh_dirty` (default `0`) and `nami.gpu.coh_dirty_min_kb` (default `64`).
  4. **Compute encoder coalescing & hazard-driven WFI (`Perf #5` + `G1.5`):** Coalesces back-to-back compute encoders in `HMPluginCommandBuffer.m`/`HMPluginEncoders.m`; tracks per-resource GPU VA `[lo, hi)` RAW/WAW/WAR hazards across compute dispatches in `compute.cpp` (using `t->buffer()` intervals to preserve `HM_HEAP_ALIAS` safety, plus `closeCompute()` flush for CP-read UBO/indirect buffers); packs compact descriptor tables via `TableTaker` and encodes directly into `stream_` (or `scratch_[0]`); wires `memoryBarrierWithScope:`/`memoryBarrierWithResources:count:`/`waitForFence:` to `hakios_metal_cb_compute_barrier()`.
  - **Host-only verification:**
    - `metal` upstream/core (`MESA=1`, `CHIP=a620`): **527 tests, 0 failed** (incl. `gpu51_compute_hazard_wfi_and_compact_table`, `gpu51_gated_stamps_and_dirty_slab_recycle`).
    - `transport_test` (`CHIP=a620`): **23 tests, 0 failed** (incl. `transport_gpu51_fast_abi_and_fallback` verifying 0 `GetStatus` calls + `BoAllocMap` + old-kernel fallback).
    - `e2e` (`CHIP=a620`): **261 tests, 0 failed, 21 skipped**.
    - Audits & builds: `check-nami-abi.py --check` (46/46 structs, 47/47 checks), `build-device-kexts.py --all-devices --check-sync` (17 kexts, 5 devices), `xnu-diff-audit.py --check`, `NAMI_NO_DRIVERS=1` (`LB_SUFFIX=-nodrivers`) + `pa27 kexts` (17/17 VERIFIED `abi=1`) + `tools/qemu-smoke.py` (PASS, 0 panics), full-driver `xnu-slot-0` (`task_GPU-51-15de69c84c`), `layer-audit.py --check` (`call: 0`, `deprecated: 0`, `hw: 5/5`, `kpi: 0`), `metal-mesa` (`task_GPU-51-ca94b94ad5`).
  - **Verified (driver) on Pixel 5 (`r27-gpu51-1`, `kern.uuid 5F3F5777-6E15-3D31-A635-B37A18341C9E`, `NamiMetal` `46bf317857f06604`):**
    - `hm3dtest`: **75 tests, 0 failed** (incl. `batch`, `scenekit`, `scenekit-omni`, `nocopy`, `lrz`, `scissor-cull`, `p010-*`).
    - `HM_PROF=30` on `hmbench` (`W3`, `W4`): `faultsDone` dropped **23.2–26.1 us/buffer -> 0.3–0.4 us/buffer** (**-98.6%**, 0 per-CB `GetStatus` calls); userspace `Gpu::submit` (`gpuSubmit - ioSubmit`) dropped **26.7–31.5 us -> 10.6 us** (**-60% to -66%**).
    - `visiontest 2` (4 Vision networks): **100% bit-identical FNV hashes** (`63e124ad31912f1a`, `586eb474e73047a0`, `c9ef85ff7ccc2f3d`, `a983f54fa409ffe4`) across baseline bundle, GPU-51 `HM_CS_HAZARD=1`, GPU-51 `HM_CS_HAZARD=0`, and `nami.gpu.coh_dirty=1`.
    - `hmbench` (`W2`–`W12`, 30 frames): **100% bit-identical pixel checksums** across all 11 workloads; encode **-7% to -27%** (e.g., W2 `148.7 -> 122.2 us` -17.8%, W5 `410.6 -> 371.3 us` -9.6%, W6 `568.9 -> 414.5 us` -27.1%, W8 `447.1 -> 392.7 us` -12.2%), commit **-6% to -17%** (W2 `105.7 -> 87.4 us` -17.3%, W3 `166.7 -> 139.5 us` -16.3%, W4 `440.9 -> 405.2 us` -8.1%).
    - Compute microbench (`csmicro`, 64 dispatches x 4096 elems x 256 FMA iters, all outputs `ok=1`): `disjoint-1enc` enc `1.236 -> 1.149 ms` (-7.0%) / tot `6.847 -> 6.627 ms` (-3.2%); `disjoint-64enc` (back-to-back coalesced encoders) enc `1.648 -> 1.574 ms` (-4.5%) / tot `7.231 -> 7.063 ms` (-2.3%); `raw-chain-64` enc `1.190 -> 1.105 ms` (-7.1%) / tot `6.793 -> 6.556 ms` (-3.5%).
    - `nami.gpu.coh_dirty=1` tested across UI swipes, `visiontest`, `hmbench`, and Settings scrolling (`100.0% 1v`, `0.0% judder`, `max 11.2 ms`); under `nami.gpu.surf_coh=2` ~99.7% of submits already skip `coh_flush` (`412` cleans vs `144,283` skips), so `nami.gpu.coh_dirty` remains `0` by default.
  - **Verified (userland) on Pixel 5 — same-boot interleaved A1 -> B1 -> A2 -> B2 (`realuse-bench.py`, baseline `NamiMetal` `4703684602` vs GPU-51 `ca94b94a` on `r27-gpu51-1`):**
    - `home-flicks`: display CPU (`SWEET UI: bigcore2 5s`) `1767.5 / 1567.7` (avg `1668 ms/5s`) -> `1731.0 / 1500.0` (avg `1616 ms/5s`, **-3.2%**); `1v` `96.8% / 94.7%` (avg `95.8%`) -> `98.9% / 98.5%` (avg `98.7%`, **+3.0 pp**); judder `5.5% / 8.3%` -> `2.3% / 2.9%` (**-62%**).
    - `home-full`: display CPU `1980.3 / 1963.7` (avg `1972 ms/5s`) -> `1910.3 / 1895.0` (avg `1903 ms/5s`, **-3.5%** on both pairs); `1v` `99.3% / 99.6%` -> `99.3% / 99.6%`.
    - `switcher`: display CPU `891.0 / 876.3` (avg `884 ms/5s`) -> `853.0 / 830.3` (avg `842 ms/5s`, **-4.8%** on both pairs); `hitch3+` `0.6% / 0.0%` -> `0.0% / 0.0%`.
    - `cc` (GPU-bound): display CPU `3694.3 / 3703.0` -> `3708.0 / 3722.3 ms/5s`; `1v` `47.5% / 51.7%` (avg `49.6%`) -> `54.8% / 47.6%` (avg `51.2%`).
    - Stability: **22+ min clean uptime** (`1339.5 s`), `panic 0`, `CRASH 0`, `metal: all on hm`, `pa27 merge-check GPU-51: ok`.
- 2026-12-28 08:08 coordinator/antigravity [r27-gpu51-1 (5F3F5777)]: merged: task/GPU-51 (122251b0) verified (userland) live on Pixel 5 (r27-gpu51-1, 22+ min 0 panics, hm3dtest 75/75, visiontest bit-identical, faultsDone -98.6%, Gpu::submit -60%, realuse A1/B1/A2/B2 CPU -3.2%..-4.8%, home-flicks 1v 95.8->98.7%) + 811 host tests; merged into local main [no new learnings: GPU-51 already recorded hmetal & surface learnings in ded154d1, 5623088c, and 5923462b; this close-out is the coordinator merge only]
