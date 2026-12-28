# SYS-52: Portability polish: A/B backend config, zero layer-audit.allow, external SDK CI guard, and KPI v2 prep

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-52` (worktree `~/wt27/SYS-52`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (finishes the small portability loose ends from SYS-42..48 and KRN-22 so external device porters hit a clean, zero-exception SDK and layer boundary) / 2/5 |
| Phone use | light (host-only audits/CI/unit tests + 1 Pixel 5 `pa27 cycle` RAM-boot confirming the 5 retired `layer-audit.allow` entries and `ab_backend` config work cleanly) |
| Owner needed | no |
| Depends on | nothing (`SYS-42..48` and `KRN-22` merged) |
| Related | SYS-42, SYS-43, SYS-46, SYS-48, KRN-22 |
| Learnings | `kernel`, `build`, `boot`, `tooling` |
| Visual check | no |
| Kernel changes | small commits on `task/SYS-52` in `xnu/src` (retire 5 `layer-audit.allow` literals, gate `KRN-22` A/B backend on board config, optional Apple-file trims), plus `.github/workflows/`, `devices/*/device.toml`, `tools/` |

## Problem

After the overnight multi-SoC refactoring (`SYS-42`–`SYS-48` + `KRN-22`), five small portability loose ends remain:

1. **Device-driven A/B slot backend (`KRN-22`):** `core/nami_blkdev.c` currently assumes Qualcomm ABL GPT partition attributes on LUN 0 (4 KiB sectors). Non-Qualcomm phones often store A/B state in the AOSP `misc` partition (`bootloader_control` struct) or on 512 B eMMC / another LUN. Without a `device.toml` selector (`ab_backend = "qcom_gpt"` vs `"none"`), enabling `nami_slot_mark=1` on another phone could probe the wrong structure.
2. **5 remaining entries in `tools/layer-audit.allow`:** Only 5 legacy `hw` literals remain in the entire repo (`periph/nami_cs35l41.c` `CS_DSP1_CTRL_BASE` & `CS_DSP1_MPU_BASE`, `qcom/nami_qcom_gpu.c` `WIN_BASE`, `qcom/nami_vmmu.c` `MDP_IOVA_BASE`, `qcom/nami_wlan.c` `CE_PA`).
3. **External `!in_tree` kext SDK CI guard:** `SYS-48` made the exported kext SDK self-contained, but GitHub Actions CI does not yet compile and prelink-verify a sample `!in_tree` peripheral kext against the exported SDK tarball on every push/PR.
4. **4 Apple XNU files slightly over the 100-line advisory budget:** `xnu-diff-audit.py --check` passes cleanly, with 4 files left slightly above 100 lines (`bsd/conf/files` 126, `osfmk/arm64/machine_routines.c` 120, `osfmk/arm64/start.s` 162, `osfmk/kern/sched_clutch.c` 136).
5. **`NAMI_KPI_ABI_VERSION = 2` cutover readiness:** `SYS-43` already proved `-DNAMI_KPI_ABI_V1_COMPAT=0` compiles with `0` deprecated imports across all 17 kexts, leaving ~47 deprecated v1 symbols in `tools/nami-core.exports`. Keep `NAMI_KPI_ABI_VERSION = 1u` for now (owner wants the breaking v2 cutover done intentionally later), but add a CI build check with `-DNAMI_KPI_ABI_V1_COMPAT=0` so zero new deprecated v1 uses can ever creep back in, and document the 1-step v2 flip checklist.

## Goal

Close all five portability polish items cleanly without breaking `NAMI_KPI_ABI_VERSION = 1u` or regressing Pixel 5.

## Steps

1. **Gate `KRN-22` A/B slot marking on `device.toml` (`ab_backend`):**
   - Add an optional `[storage]` / `ab_backend` key in `devices/*/device.toml` (`"qcom_gpt"` for `redfin`/`bramble`/`barbet`/`sunfish`/`flame`, default `"none"` for unknown devices), packed into `/chosen/nami-board` by `tools/mkadt.py`.
   - Have `core/nami_blkdev.c` check `ab_backend` (defaulting safely to disabled if unrecognized) and log one clear line when unsupported. Add host unit test coverage in `tools/test_nami_blkdev.c`.
2. **Zero out `tools/layer-audit.allow`:**
   - Replace or properly categorize the last 5 `hw` entries (`nami_cs35l41.c` DSP register offsets inside the CS35L41 register map, `nami_qcom_gpu.c` `WIN_BASE` GPU IOVA window, `nami_vmmu.c` `MDP_IOVA_BASE`, `nami_wlan.c` `CE_PA` from `nami_soc_pa()`). Run `python3 tools/layer-audit.py --prune` and verify `layer-audit.allow` has **0** entries.
3. **CI guard for exported kext SDK + `-DNAMI_KPI_ABI_V1_COMPAT=0`:**
   - Add a fast CI check (in `.github/workflows/` and runnable locally via `tools/tests/`) that exports the SDK (or uses existing SDK fixture test), builds a minimal standalone `!in_tree` peripheral kext using `nami_bus` + `nami_kpi` with `-DNAMI_KPI_ABI_V1_COMPAT=0` and **zero** `QcomSoC` dependency, and verifies `0` deprecated v1 imports across all 17 in-tree kexts.
   - Add a short `docs/building-and-releasing-kexts.md` note documenting the planned 1-step `NAMI_KPI_ABI_VERSION = 2` cutover.
4. **Optional low-risk Apple XNU diff trims:**
   - Extract any self-contained NamiOS helper blocks out of `osfmk/arm64/machine_routines.c` (120 lines) and `osfmk/kern/sched_clutch.c` (136 lines) into `osfmk/platform/nami/` / `core/` where trivial and zero-risk, bringing them under the 100-line advisory budget (skip `start.s` / `bsd/conf/files` if extraction adds fragility).
5. **Verify:**
   - Run full host tests (`tools/tests/`, `tools/test_nami_blkdev.c`, `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `xnu-diff-audit.py --check`).
   - RAM-boot Pixel 5 (`pa27 cycle`, `NAMI_NO_DRIVERS=1` + 17 kexts) verifying audio amp (`NamiAmpCS35L41`), GPU, display/M2Scaler, Wi-Fi, and `nami.storage.slot_info` all work cleanly.

## Done when

- **host-only:** `tools/layer-audit.allow` has `0` entries; `ab_backend` tests pass; CI guards both standalone `!in_tree` SDK kext compilation and `-DNAMI_KPI_ABI_V1_COMPAT=0` with `0` deprecated imports; all audits pass.
- **verified (userland):** Pixel 5 RAM-boot confirms amp, GPU, display, Wi-Fi, and `nami.storage.slot_info` unaffected.

## Stop and report if

- Moving any of the 5 `layer-audit.allow` constants alters hardware behavior on Pixel 5.
- Any change breaks `NAMI_KPI_ABI_VERSION = 1u`.

## Result log
- 2026-12-28 13:25 SYS-52/antigravity [r27-sys52-3 (A98E20A7)]: SYS-52 complete on task/SYS-52 (daa6a665) ready for review/merge. Learnings read: kernel L32, build L13/L21/L23, boot L6, tooling L71/L74/L75/L80/L91/L92/L93. Host/CI: layer-audit --check & --kexts 0/0/0/0 (layer-audit.allow has 0 entries), check-nami-abi 49/49, build-device-kexts --all-devices --check-sync 20 kexts/5 devices, xnu-diff-audit PASS (machine_routines.c 97, sched_clutch.c 80), test_nami_blkdev 6/6, installer/tests 70/70, tools/tests 112/112 (incl. test_sys52_sdk_v2_guard: standalone !in_tree SDK + -DNAMI_KPI_ABI_V1_COMPAT=0 across all 18 redfin kexts with 0 deprecated imports). Pixel 5 verified (userland) on RAM-only r27-sys52-3 (NAMI_NO_DRIVERS=1 + 18 kexts, uuid A98E20A7-8257-3794-9244-CFB89421CBC1, merge-check ok): 18/18 kexts loaded, NamiAmpCS35L41 0x40+0x41 ON/OFF OK, Adreno 620 Metal 90Hz frames moving, MDPMMU CB2 + dynamic IOVA 0x50000000 OK, Wi-Fi en0 active 192.168.1.90 100Mbps, nami.board.profiles 3 entries, nami.storage.slot_info ab_backend=qcom_gpt err=0 auto=skipped:ram-boot (0 GPT writes; r27-sys52-1 also confirmed ab_backend=none fail-closed), 0 panics/CRASH. Left r27-sys52-3 RAM-running awake in iOS (no temp overrides touched; undo: reboot or pa27 boot r27-sys53-1).
- 2026-12-28 13:26 coordinator/antigravity [r27-sys52-3 (A98E20A7)]: merged: task/SYS-52 (daa6a665) verified (userland) on Pixel 5 r27-sys52-3 (NAMI_NO_DRIVERS=1 + 18/18 kexts, CS35L41 amps, Adreno 620 90Hz, MDPMMU, Wi-Fi en0, ab_backend=qcom_gpt + fail-closed ab_backend=none on r27-sys52-1, 0 panics) + zero tools/layer-audit.allow entries + 112/112 tools/tests + 70/70 installer/tests + CI SDK & -DNAMI_KPI_ABI_V1_COMPAT=0 guard + sched_clutch.c/machine_routines.c under 100 lines [no new learnings: SYS-52 already recorded storage learning c4ac842a and tooling confirmation dbee9412]
