# SYS-43: Standardize drivers on consolidated multi-SoC nami_kpi & surface ABI (v1-compatible, v2-ready)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-43` (worktree `~/wt27/SYS-43`) |
| Priority | P2 |
| Value / complexity | 5/5 / 3/5 |
| Phone use | light (one live RAM-boot pass at the end with rebuilt 17-kext bundle) |
| Owner needed | no |
| Depends on | SYS-42 |
| Related | SYS-23, SYS-29, SYS-33, SYS-34, SYS-38, SYS-39, SYS-42 |
| Learnings | `kernel`, `build`, `surface`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-43` in `xnu/src`, `tools/`, `docs/` (stays `NAMI_KPI_ABI_VERSION = 1`; adds multi-SoC v2-standard KPIs, migrates all 17 kexts, isolates legacy v1 shims behind `#if NAMI_KPI_ABI_V1_COMPAT`) |

## Problem

Our modular kext boundary (`core/nami_kpi.{h,c}`, `tools/nami-core.exports`) grew organically across `SYS-12` through `SYS-34`. Live audits on `main` (`01c34826`) — including a dedicated multi-SoC compatibility review against **Samsung Exynos**, **Google Tensor**, and **MediaTek Dimensity/Helio** — identified both unnecessary surface area and subtle Qualcomm-isms that must be fixed **before** we ever lock in `NAMI_KPI_ABI_VERSION = 2`:

1. **Unused symbols (0 callers across all 17 `.kext`s):**
   - `nami_kpi_kernel_uuid_string()` in `core/nami_kpi.{h,c}` (0 callers).
   - `_sweet_files_start` and `_sweet_poke_run` in `tools/nami-core.exports` (0 kext imports across all 17 kexts).
2. **Wrappers duplicating Apple's already-exported kext KPIs (`xnu/src/config/*.exports`):**
   - `nami_kpi_kmem_alloc` (1 caller: `qcom/nami_adsp.c`) and `nami_kpi_kmem_free` (8 callers) — Apple already exports `_kmem_alloc` / `_kmem_free` (and `IOMallocData` / `IOFreeData` in `IOKit.exports`).
   - `nami_kpi_vnode_size` (1 caller: `qcom/nami_efs.c`) and `nami_kpi_vnode_setsize` (4 callers) — Apple already exports `vnode_getattr()` / `vnode_setattr()` in `BSDKernel.exports`.
   - `nami_kpi_cpu_broadcast_xcall_simple` (1 caller: `qcom/nami_qcom_pmu.c`) — Apple already exports `cpu_broadcast_xcall()`.
   - *(Note: `nami_kpi_hwclock()` is distinct from `mach_absolute_time()` because `mach_absolute_time()` freezes across sleep while `ml_get_hwclock()` keeps ticking; check `mach_continuous_time()` for `periph/nami_keys.c`, or keep `nami_kpi_hwclock` if raw `CNTVCT_EL0` is required. Keep `nami_kpi_kmem_alloc_contig` in the active v2 surface — SYSMMU/M4U/Mali/PCIe all need aligned contiguous pages.)*
3. **Mutually redundant & under-generalized wrappers in `core/nami_kpi.h`:**
   - **4 dcache wrappers** (`clean_dcache`, `clean_dcache64`, `clean_poc_dcache`, `flush_poc_dcache`) → unify behind **1** multi-SoC `nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags)` supporting `CLEAN`, `FLUSH`, `INVALIDATE`, `ICACHE_INV`, `POC`/`POU`, `PHYS`, `DMA_COHERENT` (ACE-Lite/CCI/CMN `DMB ISH`-only skip for Mali/Tensor/Dimensity), and `FORCE` — with bounded chunking so XNU's `unsigned count` never truncates `size_t len`.
   - **2 MMIO map wrappers** (`io_map_unmappable`, `io_map_wcomb`) → unify behind **1** multi-SoC `nami_kpi_io_map(uint64_t phys_addr, vm_size_t size, uint32_t flags)` supporting `DEVICE` (`VM_WIMG_IO`, Device-nGnRnE), `WCOMB` (`VM_WIMG_WCOMB`, Normal NC), `POSTED` (`VM_WIMG_POSTED`, Device-nGnRE for PCIe BARs/doorbells), `CACHED` (`VM_WIMG_DEFAULT`, coherent DMA/rings — already used by `nami_cam.c`/`nami_pmem.c`), `GRE`, plus `READONLY` and `PERMANENT` modifiers.
4. **Qualcomm-specific core exports that break non-Qualcomm SoCs if left as the standard:**
   - **`_sweet_smc` (`core/nami_pmem.c`):** hardcodes Qualcomm's `QCOM_SCM_INTERRUPTED == 1` infinite retry loop, `x6` resume quirk, PAS logging, and `smc #0` only. On Exynos/Tensor/MediaTek ATF/SiP/pKVM/GenieZone, any SMC returning `1` hangs forever! Add generic `nami_kpi_smccc_call(a0..a7, flags, *res)` (auto SMC/HVC conduit, full `a0..a7` return) and move Qualcomm's SCM retry wrapper into `qcom/`.
   - **`_sweet_spi_{attach,mask,route_any}`:** lacks `detach`, `set_affinity`, `WAKE_SOURCE` registration (causing hardcoded QCOM wake IRQs in `sweet_gic_sleep.c`), and headroom for GICv3 Extended SPIs (`4096..5119`) and ITS/LPIs (`>=8192` for PCIe MSI/MSI-X). Add generic `nami_kpi_irq_{attach,detach,set_mask,set_affinity}`.
   - **18 C++-mangled `sweet_surface_*` exports + `_sweet_vmmu_*` / `_sweet_venus_surf_*`:** Do **not** freeze Adreno's UBWC layout, 2-ring bit-31 fence packing, or forced non-coherent PoC flush into the v2 standard. Introduce vendor-neutral `nami_surface_ops` (generic `nami_surface_mod_layout` with `NAMI_DISP_MOD_ARM_AFRC` / `NAMI_DISP_MOD_AMD_DCC` alongside `ARM_AFBC` / `QCOM_UBWC`, multi-queue 64-bit fences, `NAMI_SURF_COH_HW_COHERENT` flag) and promote the already vendor-neutral `NamiVideoMMU.cpp` `IOMemoryDescriptor` pinners into clean `nami_kpi_dma_*` (including a scatter-gather segment iterator `nami_kpi_dma_get_segment`).

The owner wants to **defer the actual `NAMI_KPI_ABI_VERSION` break (`1 → 2`) until later** so existing `v1` kexts (such as `v27.3-alpha2` releases and external ports) remain binary-compatible for now, while ensuring **all in-tree drivers and all future work adopt the multi-SoC v2-ready standard immediately** so that flipping to `NAMI_KPI_ABI_VERSION = 2` later is a trivial single-commit deletion of the isolated v1 compat shim block.

## Goal

Standardize the entire repo on the leaner, multi-SoC v2-ready KPI & surface ABI **without breaking `NAMI_KPI_ABI_VERSION = 1`**:
- **Add** the consolidated multi-SoC v2-standard APIs (`nami_kpi_dcache_op`, `nami_kpi_io_map`, `nami_kpi_smccc_call`, `nami_kpi_irq_*`, vendor-neutral `nami_surface_ops` + `nami_kpi_dma_*`).
- **Migrate 100% of in-tree drivers (all 17 `.kext`s)** off every deprecated wrapper (`sweet_smc`, `sweet_spi_*`, `sweet_surface_*`, `sweet_vmmu_*`, `sweet_venus_surf_*`, legacy dcache/io_map/vnode/kmem/xcall wrappers) onto Apple's exported KPIs or the new multi-SoC v2-standard APIs.
- **Keep `NAMI_KPI_ABI_VERSION = 1u` intact:** isolate every superseded v1 wrapper in a single clearly-delimited `#if NAMI_KPI_ABI_V1_COMPAT` section of `core/nami_kpi.{h,c}` (annotated with `__attribute__((deprecated("use ...; removed in NAMI_KPI_ABI_VERSION 2")))`) and a dedicated `# --- DEPRECATED v1 compat (drop on ABI v2) ---` section of `tools/nami-core.exports`, so existing prebuilt v1 kexts keep prelinking and booting cleanly today while retiring them later takes one tiny commit with zero driver edits.
- **Enforce the standard for all future work:** zero in-tree kexts may import any deprecated v1 symbol (enforced automatically by `tools/check-nami-abi.py` or `tools/layer-audit.py`), and prove via a host build with `-DNAMI_KPI_ABI_V1_COMPAT=0` that cutting over to ABI v2 builds cleanly with zero driver changes.

## Steps

1. **Wait for `SYS-42` to merge to `main` first** (do not start before `SYS-42` is on `main`).
2. **Full symbol-usage audit on `main`:**
   - Compare every symbol in `core/nami_kpi.h` and `tools/nami-core.exports` against `nm -u` of all 17 `.kext` binaries (`build-device-kexts.py --device redfin`) and `xnu/src/config/*.exports`.
   - Confirm exact semantics for every Apple-KPI replacement (`kmem_alloc`/`kmem_free` flags & tags, `vnode_getattr`/`vnode_setattr` locking, `cpu_broadcast_xcall` completion semantics, `mach_continuous_time()` vs `nami_kpi_hwclock()`).
3. **Add the multi-SoC v2-standard KPIs in `core/nami_kpi.{h,c}` (additive, ABI v1 compatible):**
   - **`nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags)`:**
     - Ops (bits `0..3`): `NAMI_DCACHE_CLEAN`, `NAMI_DCACHE_FLUSH`, `NAMI_DCACHE_INVALIDATE` (initially backed by `FlushPoC_DcacheRegion` or safe aligned `DC IVAC` + edge `DC CIVAC`), `NAMI_DCACHE_ICACHE_INV` (`CleanPoU_DcacheRegion` + `InvalidatePoU_IcacheRegion`).
     - Modifiers (bits `4..11`): `NAMI_DCACHE_POC`, `NAMI_DCACHE_POU`, `NAMI_DCACHE_PHYS` (bounded `<= 256 MiB` chunk loop so XNU `unsigned count` never truncates), `NAMI_DCACHE_DMA_COHERENT` (`DMB ISH` only), `NAMI_DCACHE_FORCE`.
   - **`nami_kpi_io_map(uint64_t phys_addr, vm_size_t size, uint32_t flags)`:**
     - Attrs (bits `0..3`): `NAMI_IO_MAP_DEVICE` (`VM_WIMG_IO`), `NAMI_IO_MAP_WCOMB` (`VM_WIMG_WCOMB` — ensure `pmap.c`'s Normal-NC rule applies under `ARM64_BOARD_CONFIG_NAMI`), `NAMI_IO_MAP_POSTED` (`VM_WIMG_POSTED`), `NAMI_IO_MAP_CACHED` (`VM_WIMG_DEFAULT`), `NAMI_IO_MAP_GRE` (`VM_WIMG_POSTED_COMBINED_REORDERED`).
     - Modifiers (bits `4..7`): `NAMI_IO_MAP_READONLY`, `NAMI_IO_MAP_PERMANENT` (default `0` = unmappable). Keep `nami_kpi_io_unmap`.
   - **`nami_kpi_smccc_call(uint64_t a0..a7, uint32_t flags, struct nami_smccc_res *res)`:**
     - Conduit flags: `NAMI_SMCCC_CONDUIT_AUTO` (FDT `/psci` method), `NAMI_SMCCC_CONDUIT_SMC`, `NAMI_SMCCC_CONDUIT_HVC`. Returns full `a0..a7` with zero vendor retry loops.
     - Move Qualcomm's `QCOM_SCM_INTERRUPTED` retry loop + mutex + PAS logging into `qcom/` (built on `nami_kpi_smccc_call`), leaving `_sweet_smc` in the `DEPRECATED v1 compat` section.
   - **`nami_kpi_irq_{attach,detach,set_mask,set_affinity}`:**
     - Flags: `NAMI_IRQ_LEVEL_HIGH`, `NAMI_IRQ_EDGE_RISING`, `NAMI_IRQ_ROUTE_ANY`, `NAMI_IRQ_WAKE_SOURCE`.
     - Backed initially by the `SYS-42`-extracted `osfmk/platform/nami/nami_gic_spi.c` (SPIs `32..1019`), cleanly extensible to Extended SPIs and ITS/LPIs without ABI break. Keep `_sweet_spi_*` in `DEPRECATED v1 compat`.
   - **Vendor-neutral `nami_surface_ops` & `nami_kpi_dma_*`:**
     - Extend `NAMI_DISP_MOD_*` in `core/nami_display.h` with `NAMI_DISP_MOD_ARM_AFRC` (`1u << 4`) and `NAMI_DISP_MOD_AMD_DCC` (`1u << 5`).
     - Expose a clean, zero-overhead `nami_surface_ops` (versioned `NAMI_ABI_HEADER`, registered by `NamiSurface.cpp`, checked by `check-nami-abi.py`) with vendor-neutral `struct nami_surface_mod_layout`, multi-queue `uint32_t queue_id` + `uint64_t fence` + `NAMI_SURF_COH_HW_COHERENT` flag (keeping Adreno's 2-ring bit-31 packing strictly inside the v1 compat shim / `qcom/` caller).
     - Promote `NamiVideoMMU.cpp`'s already vendor-neutral `IOMemoryDescriptor` pinning into `nami_kpi_dma_*` (including `nami_kpi_dma_get_segment(pin, off, &pa_out, &len_out)`), isolating `_sweet_vmmu_*` and `_sweet_venus_surf_*` in `DEPRECATED v1 compat`.
4. **Migrate all 17 in-tree `.kext`s onto the new standard:**
   - Migrate callers of `nami_kpi_kmem_alloc` / `nami_kpi_kmem_free` (where Apple exports match cleanly), `nami_kpi_vnode_size` / `nami_kpi_vnode_setsize`, `nami_kpi_cpu_broadcast_xcall_simple`, and (if identical across sleep) `nami_kpi_hwclock` directly to Apple's exported kext KPIs. Document any retained wrapper with a comment explaining why Apple's export cannot substitute.
   - Migrate all dcache, MMIO map, SMC, SPI IRQ, surface, and DMA-pinning call sites across all 17 `.kext`s to `nami_kpi_dcache_op`, `nami_kpi_io_map`, `nami_kpi_smccc_call` (via `qcom` SCM helper), `nami_kpi_irq_*`, `nami_surface_ops`, and `nami_kpi_dma_*`.
5. **Isolate legacy v1 shims cleanly for effortless future ABI-v2 cutover:**
   - Define `#ifndef NAMI_KPI_ABI_V1_COMPAT` / `#define NAMI_KPI_ABI_V1_COMPAT 1` in `core/nami_kpi.h`.
   - Group all superseded v1 functions cleanly inside `#if NAMI_KPI_ABI_V1_COMPAT`, annotated with `__attribute__((deprecated(...)))` so any new driver code touching them immediately triggers a compiler warning (and all 17 in-tree kexts compile with **0** deprecation warnings).
   - Keep `NAMI_KPI_ABI_VERSION` at **`1u`**.
   - Split `tools/nami-core.exports` into two clearly labeled sections:
     - Active v2-standard exports (verified **0 unused** across the 17 newly built `.kext`s, **0 overlap** with `xnu/src/config/*.exports`, and zero Qualcomm-specific leaks).
     - `# --- DEPRECATED v1 compat (kept for NAMI_KPI_ABI_VERSION=1; drop together on v2 bump) ---` containing the legacy v1 shims (including `_sweet_smc`, `_sweet_spi_*`, C++-mangled `sweet_surface_*`, `_sweet_vmmu_*`, `_sweet_venus_surf_*`, legacy dcache/io_map/vnode/kmem/xcall wrappers; drop 0-caller dead symbols `_sweet_files_start`, `_sweet_poke_run`, `nami_kpi_kernel_uuid_string` if confirmed unreferenced by released v1 kexts, or isolate them in the compat block).
   - Add an automated check (in `tools/check-nami-abi.py` or `tools/layer-audit.py`) verifying that **none** of the 17 in-tree `.kext`s import any symbol from the `# --- DEPRECATED v1 compat ---` section.
   - Run a host-only build check with `-DNAMI_KPI_ABI_V1_COMPAT=0` to prove that flipping to ABI v2 later compiles cleanly with zero driver edits.
6. **Document the multi-SoC v2-ready KPI standard:**
   - Update `docs/building-and-releasing-kexts.md` to document the new consolidated multi-SoC KPI standard (`nami_kpi_dcache_op`, `nami_kpi_io_map`, `nami_kpi_smccc_call`, `nami_kpi_irq_*`, `nami_surface_ops`, `nami_kpi_dma_*`, Apple KPIs first, never use `NAMI_KPI_ABI_V1_COMPAT` in new/modified kexts) plus the exact 2-step checklist for flipping `NAMI_KPI_ABI_V1_COMPAT=0` + `NAMI_KPI_ABI_VERSION=2` when ready.
7. **Host builds, unit tests, audits, and QEMU `virt`:**
   - Check `pgrep -af build.sh` before compiling XNU.
   - Build `NAMI_NO_DRIVERS=1` (`LB_SUFFIX=-nodrivers`), verify QEMU `virt` smoke test (`tools/qemu-smoke.py`), rebuild all 17 `.kext`s (`pa27 kexts`), and verify backwards compatibility (`NAMI_KPI_ABI_VERSION = 1`).
   - Build full-driver `xnu-slot-0` so `layer-audit.py --check` runs cleanly.
   - Run all audits & tests:
     - `python3 tools/layer-audit.py --check` (`call: 0`, `kpi: 0`, `hw: <=5` allowlisted).
     - `python3 tools/check-nami-abi.py --check`.
     - `python3 tools/build-device-kexts.py --all-devices --check-sync`.
     - `python3 -m unittest` on `tools/tests/` and `installer/tests/`.
     - Verify 0 deprecated-v1 imports across all 17 newly built `.kext`s and 0 overlap with `xnu/src/config/*.exports`.
8. **Live Pixel 5 RAM-boot verification (`ufsroot=userdata`):**
   - Check `pa27 holder` first; pack `NAMI_NO_DRIVERS=1` + all 17 rebuilt `.kext`s onto a post-SYS-13 `userdata` base (e.g. `r27-sys34-1`), RAM-boot via `pa27 boot`, and verify:
     - SpringBoard up, SSH responsive, all 17 `.kext`s activated (`NAMI KEXT: summary`), display/GPU (`nami_surface_ops`), video/camera (`nami_kpi_dma_*`), UFS/EFS (`vnode` size ops), ADSP/modem/SCM (`nami_kpi_smccc_call` / `kmem` / `dcache_op` / `io_map`), GICv3 IRQs (`nami_kpi_irq_*`), PMU (`xcall`), and keys (`hwclock`) all functioning cleanly with zero panics.
   - Do **not** flash, do **not** push to GitHub, do **not** publish a release.
9. Record exact before/after metrics (active non-deprecated `nami_kpi.h` count vs v1-compat count, active `tools/nami-core.exports` count vs v1-compat count, `-DNAMI_KPI_ABI_V1_COMPAT=0` proof, audit/test results, live boot evidence) in the Result log.

## Done when

- **host-only:** `NAMI_KPI_ABI_VERSION` remains **`1u`** (zero ABI break for existing v1 kexts); active multi-SoC v2-standard KPI surface includes `nami_kpi_dcache_op`, `nami_kpi_io_map`, `nami_kpi_smccc_call`, `nami_kpi_irq_*`, vendor-neutral `nami_surface_ops`, and `nami_kpi_dma_*`; all superseded v1 shims isolated under `#if NAMI_KPI_ABI_V1_COMPAT` + clearly marked `tools/nami-core.exports` section; **0** of the 17 in-tree `.kext`s import any deprecated v1 symbol (enforced automatically); host check confirms compiling with `NAMI_KPI_ABI_V1_COMPAT=0` succeeds cleanly with zero driver edits.
- **host-only:** `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `tools/qemu-smoke.py`, and Python unit tests all pass.
- **verified (userland):** Pixel 5 (`redfin`, `ufsroot=userdata`) RAM-boots the `NAMI_NO_DRIVERS=1` kernel + all 17 rebuilt `.kext`s to SpringBoard/SSH with all 17 kexts active and GPU/display/video/ADSP/SCM/IRQs/storage/PMU/keys healthy (zero panics or regressions).

## Stop and report if

- `SYS-42` has not yet merged to `main`.
- Replacing an Apple-exported twin (`kmem_alloc`, `vnode_getattr/setattr`, `cpu_broadcast_xcall`, `mach_continuous_time`) uncovers a subtle XNU locking, tag, or header incompatibility — document it and keep that wrapper in the active v2-standard surface rather than hacking around it.
- Consolidating `sweet_surface_*` degrades display/GPU frame submission or creates awkward cross-language glue in `NamiSurface.cpp` — keep only the clean subset and report the trade-off.

## Result log
- 2026-12-28 03:17 SYS-43/antigravity [r27-sys42-1 (2B5751E3)]: audited baseline (33 nami_kpi_* decls, 198 nami-core.exports); read learnings kernel L23-L25, build L2/L6/L9/L11/L14-L19, surface L8-L10, tooling L88-L90; next: implement multi-SoC v2-standard KPIs (dcache_op, io_map, smccc_call, irq_*, surface_ops, dma_*)
- 2026-12-28 03:58 SYS-43/antigravity [r27-sys43-1 (1A315FFA)]: ready for review/merge on task/SYS-43 (f5b47471): kept NAMI_KPI_ABI_VERSION=1u (zero ABI break); added multi-SoC v2-standard KPIs (nami_kpi_dcache_op, nami_kpi_io_map, nami_kpi_smccc_call, nami_kpi_irq_{attach,detach,set_mask,set_affinity}, vendor-neutral nami_surface_ops + NAMI_DISP_MOD_ARM_AFRC/AMD_DCC, nami_kpi_dma_*) and moved QCOM SCM retry/mutex/nami.debug.tz into qcom/nami_qcom_scm.{h,c}; migrated 100% of all 17 in-tree kexts onto Apple KPIs (kmem_alloc_external/kmem_free_external, vnode_getattr/vnode_setattr, cpu_broadcast_xcall; retained nami_kpi_hwclock & nami_kpi_kmem_alloc_contig with rationale) + v2-standard KPIs; isolated 13 superseded v1 shims behind #if NAMI_KPI_ABI_V1_COMPAT + NAMI_KPI_DEPRECATED + DEPRECATED v1 compat section in tools/nami-core.exports. Metrics (before -> after): core/nami_kpi.h 33 active -> 34 active (+13 multi-SoC v2-standard) + 13 isolated v1-compat (0 kext imports); tools/nami-core.exports 198 active (2 dead) -> 151 active (-47 / -23.7%, 0 unused, 0 Apple overlap) + 45 isolated v1-compat (0 kext imports). Automated enforcement in tools/check-nami-abi.py & tools/layer-audit.py + docs/building-and-releasing-kexts.md updated. Host-only verified: NAMI_NO_DRIVERS=1 build ok (LB_SUFFIX=-nodrivers), QEMU virt smoke PASS (11/11 milestones, 0 panics, 2.48s), 17/17 redfin kexts built & prelink-verified (dirty:false), v1 backcompat PASS (17/17 prebuilt SYS-42 kexts prelink cleanly against SYS-43 kernel), -DNAMI_KPI_ABI_V1_COMPAT=0 PASS (17/17 kexts + core/IOKit base files compile cleanly with 0 driver edits), full-driver xnu-slot-0 build ok, layer-audit.py --check PASS (monolithic + --kexts: call:0, deprecated:0, kpi:0, hw:5 allowlisted), check-nami-abi.py --check --kexts PASS (38/38 structs, 17 kexts 0 deprecated), build-device-kexts.py --all-devices --check-sync PASS (17 kexts, 5 devices), xnu-diff-audit.py --check PASS, unit tests 132/132 PASS (tools 62/62 + installer 70/70). Verified (userland) on Pixel 5 r27-sys43-1 (ufsroot=userdata, kern.uuid 1A315FFA-3FE7-3884-98E1-932385284B28, up >11 min, 0 panics / 0 CRASH across 15374 klog lines): all 17/17 kexts loaded abi=1 rejected=0; SpringBoard, backboardd, audiomxd, cameracaptured, CommCenter, wifid, nfcd, biometrickitd, namifpcd, locationd running; SCM nami.debug.tz 44 calls / 297 resumes / 0 abandoned; display 90 Hz vsync_irq=1 UBWC + nami_surface_ops sysctls (surfkeep=2, surfpad_grew=9, surf_inuse=1, caps=linear,qcom_ubwc); GPU Adreno 620 xring_stats 2431 surface jobs (0 gave up); /dev/vmmu + Venus worker up; PMU cpu_broadcast_xcall live test (nami.power.pmu 0->1->0, real counters across CPUs, lost=0); UFS 108G RW, keys irq=live (INTID 513), PMIC chg=1, modem mqrtr_aux=1 qmux_pds=1; pa27 merge-check SYS-43 PASS.
- 2026-12-28 03:59 coordinator/antigravity [r27-sys43-1 (1A315FFA)]: merged: task/SYS-43 (f5b47471) verified (userland) live on Pixel 5 (r27-sys43-1, 17/17 kexts, 0 deprecated imports, v1 backcompat PASS, -DNAMI_KPI_ABI_V1_COMPAT=0 PASS) and merged into local main
