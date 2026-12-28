# SYS-53: Generic core/nami_profile data-kext registry and first data-profile kexts (Adreno A6xx, PMIC)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-53` (worktree `~/wt27/SYS-53`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (decouples chip-generation and IC-family register/sequence tables from driver logic so new SoCs, GPUs, PMICs, cameras, and panels can ship as tiny standalone data-profile kexts without editing or recompiling logic drivers) / 3/5 |
| Phone use | light (host unit tests + standalone `!in_tree` data-profile kext SDK test + 1 Pixel 5 `pa27 cycle` RAM-boot confirming `QcomAdrenoA6xx` and `NamiPMICQcom` load their SM7250/PM8150+PM7250B profiles via `core/nami_profile`) |
| Owner needed | no |
| Depends on | nothing (`SYS-43`, `SYS-45`, `SYS-46`, `SYS-48` merged) |
| Related | SYS-32, SYS-38, SYS-43, SYS-45, SYS-46, SYS-48, SYS-52 |
| Learnings | `kernel`, `build`, `gpu`, `tooling` |
| Visual check | no (UBWC-off `pa27 shot` optional smoke check on Pixel 5 GPU boot) |
| Kernel changes | commits on `task/SYS-53` in `xnu/src` (`bsd/dev/nami/core/nami_profile.{h,c}`, `core/nami_kpi.{h,c}`, `tools/nami-core.exports`, `qcom/nami_a6xx.c`, `qcom/nami_spmi.c`, `periph/nami_pmic_qcom.c`) + `kexts/` + `devices/*/kexts.toml` |

## Problem

Today NamiOS separates **board-level numbers** (MMIO addresses, IRQs, SMMU stream IDs, GPIO pins) cleanly into FDT + `devices/<codename>/device.toml`, **but** rich SoC-generation and IC-family tables (GMU RSC micro-sequences, Adreno A6xx protected-register tables, OPP/UBWC parameters, PMIC SPMI SID/peripheral maps, camera CSIPHY/PLL/VCM tables) are still compiled directly inside logic driver kexts (`QcomAdrenoA6xx.kext`, `NamiPMICQcom.kext`, `QcomCameraVenus.kext`).

That means supporting a sibling SoC (SM7150 / SM8150 / SM8250) or a new PMIC/sensor/panel currently requires editing and rebuilding the shared logic kext rather than dropping in a small, pure-data chip-profile kext alongside `devices/<codename>/kexts.toml`.

## Goal

Introduce a small, vendor-neutral **`core/nami_profile.{h,c}`** registry in the base kernel so **any** driver kext (Qualcomm, Exynos, Tensor, MediaTek, or peripheral IC) can look up versioned hardware data tables registered by separate **data-profile kexts** — and prove the pattern end-to-end on Pixel 5 by migrating `QcomAdrenoA6xx` (SM7250/A620 GPU/GMU tables) and `NamiPMICQcom` (PM8150/PM7250B SPMI layout) as the first consumers, plus documenting the schema for camera/panel/non-Qualcomm follow-ups.

## Steps

1. **Generic `core/nami_profile.{h,c}` registry (vendor-neutral, `NAMI_KPI_ABI_VERSION = 1` compatible):**
   - Define a minimal versioned descriptor header (`struct nami_profile_desc` using `NAMI_ABI_HEADER` or explicit `abi_version` + `struct_size` + `domain` + `key`/`compatible` + `priority` + `const void *data`).
   - Provide thread-safe KPI functions exported via `core/nami_kpi.{h,c}` and `tools/nami-core.exports`:
     - `nami_profile_register(const struct nami_profile_desc *desc)` (callable at early `NAMI_STARTUP` priority before driver probes; supports multiple keys/compatibles and highest-priority override).
     - `nami_profile_find(const char *domain, const char *key, uint32_t expected_abi, size_t min_size)` (exact match + optional wildcard/fallback lookup; returns `NULL` cleanly when no matching profile kext is loaded).
     - `nami_profile_list` / read-only `nami.board.profiles` sysctl listing registered `(domain, key, abi_version, owner_kext)` entries for easy bring-up debugging.
   - Ensure early startup ordering in `core/nami_kext.c` / `NAMI_STARTUP_ENTRY` so data-profile kexts always register **before** logic drivers probe (even regardless of link order in `kexts.toml`).
2. **First consumers & data-profile kexts (proof-of-concept + Pixel 5 live verification):**
   - **Adreno A6xx (`domain = "gpu.a6xx"`):** Define a versioned `struct nami_a6xx_profile` (GMU RSC sequences, protected-register ranges, GMEM/UBWC/chip params). Extract SM7250/A620 tables into a pure-data kext (e.g. `kexts/data/qcom/QcomSM7250Profile` or `QcomAdrenoA620Data`), with stub/reference entries or schema support for A618 (SM7150) and A640 (SM8150). Have `QcomAdrenoA6xx` query `nami_profile_find("gpu.a6xx", compat)` and log one clear line + refuse start cleanly (no panic) if no profile is loaded.
   - **Qualcomm PMIC (`domain = "pmic.qcom"`):** Define a versioned `struct nami_qcom_pmic_profile` (SPMI SID map for primary/charger/RTC/PON/ADC peripherals). Extract Pixel 5's PM8150 (SID 0) + PM7250B (SID 2) layout into the SM7250/redfin data-profile kext (and verify `NamiPMICQcom` + `nami_spmi` consume it via `nami_profile_find`).
   - Keep `devices/redfin/kexts.toml`, `devices/{bramble,barbet,sunfish,flame}/kexts.toml`, and `xnu/src/.../conf/files*` in 100% sync (`build-device-kexts.py --all-devices --check-sync`).
3. **Host tests, standalone SDK `!in_tree` data-kext test, and docs:**
   - Add host C unit tests for `core/nami_profile.c` (registration, ABI version & size mismatch refusal, priority override, missing-profile graceful `NULL`, multi-domain lookup).
   - Add a standalone `!in_tree` test kext built against the exported `nami-kext-sdk` that registers a synthetic profile (e.g. `domain = "gpu.a6xx"` or `"cam.sensor"`) with **zero** `QcomSoC` dependency, proving third-party porters can ship pure-data chip/sensor/panel kexts without touching logic drivers.
   - Document the **Board config (`device.toml`) vs. Data-profile kext (`core/nami_profile`) vs. Logic driver kext** split in `docs/namios-architecture.md` and `docs/building-and-releasing-kexts.md` (including how `QcomCameraVenus`, panels, and Exynos/Tensor/MediaTek drivers can adopt the same registry next).
4. **Audits & Pixel 5 live verification:**
   - Run `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `xnu-diff-audit.py --check`, and `tools/tests/`.
   - Build & RAM-boot Pixel 5 (`pa27 cycle`, `NAMI_NO_DRIVERS=1` + drop-in kexts including the data-profile kext) confirming `nami.board.profiles` shows registered GPU & PMIC profiles, GPU/Metal renders SpringBoard at 90 Hz, battery/RTC/PMIC readings match baseline, and a negative test (or dry-run) with missing profile fails gracefully with 0 panics.

## Done when

- **host-only:** `core/nami_profile` unit tests, standalone `!in_tree` data-profile SDK kext compile, and all layer/ABI/kext/diff audits pass.
- **verified (userland):** Pixel 5 RAM-boot (`NAMI_NO_DRIVERS=1` + kexts) loads SM7250 GPU & PMIC profiles from the data-profile kext via `core/nami_profile`, with SpringBoard 90 Hz Metal, battery/charging, and RTC all working cleanly.

## Stop and report if

- Startup ordering between data-profile kexts and logic kexts cannot be guaranteed deterministically across both monolithic and `NAMI_NO_DRIVERS=1` prelinked kext boots.
- Any change breaks `NAMI_KPI_ABI_VERSION = 1u`.

## Result log
