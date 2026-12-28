# SYS-51: Boot shim multi-SoC generalization (FDT reserved-memory ramlog and vendor-neutral restart)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-51` (worktree `~/wt27/SYS-51`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (eliminates remaining Pixel 5 / Qualcomm assumptions in `shim/` so Exynos, Tensor, and MediaTek devices don't clobber top-of-RAM carveouts or touch Qcom IMEM/PMIC) / 2/5 |
| Phone use | light (host unit tests + QEMU `virt` EL1/EL2 boot tests + 1 Pixel 5 `pa27 cycle` regression boot verifying shimlog/ramlog and restart paths) |
| Owner needed | no |
| Depends on | nothing (`SYS-44` merged) |
| Related | SYS-44, INS-03, KRN-22 |
| Learnings | `boot`, `build`, `kernel` |
| Visual check | no |
| Kernel changes | none or minimal (primarily `shim/`, plus matching ADT/board keys in `tools/mkadt.py` and `core/nami_ramlog` if needed) |

## Problem

`SYS-44` added EL2→EL1 drop, `TGran16` checking, dynamic `IPS` (>64 GiB), and `boot.img` v4 `bootconfig` slack to `shim/`, **but** two Qualcomm / Pixel 5 assumptions remain in `shim/`:

1. **Qualcomm restart & PMIC hardcoding (`shim/shim.c`):** `shim/shim.c` hardcodes `RESTART_BOOTLOADER = 0x77665500U` (Qualcomm IMEM restart cookie) and writes Pixel 5 PMIC `PON_SOFT_RB_SPARE` (`0x88f`) before jumping to XNU — which is meaningless (or dangerous if an address collides) on non-Qualcomm SoCs.
2. **Fixed top-of-RAM `ramlog` placement (`shim/ramlog.c`):** `TOP_MIRROR_BACK = 0x0e00000`, `TOP_MAILBOX_BACK = 0x0800000`, `TOP_GUARD_BYTES = 0x0400000` carve fixed offsets directly below top-of-DRAM. Many Exynos, Tensor, and MediaTek devices place TrustZone, modem, or secure-display `/reserved-memory` carveouts right at the top of DRAM; writing ramlog there triggers an SError / XPU violation during early boot.
3. **Diagnostics/debug helpers (`shim/smmuprobe.c`, `shim/loader.c`):** Audit remaining hardcoded SM7250 addresses (`0x15000000` SMMU) so production shim paths never touch Qualcomm MMIO unless explicitly configured via FDT or `/chosen/nami-board`.

## Goal

Make `shim/` strictly vendor-neutral by default: no Qualcomm IMEM/PMIC/SMMU register accesses unless declared by FDT or `/chosen/nami-board`, and `ramlog` placement that respects FDT `/reserved-memory` (and falls back cleanly to disabled if no safe carveout fits), with zero regressions on Pixel 5.

## Steps

1. **Vendor-neutral restart & PMIC handling (`shim/shim.c`):**
   - Gate IMEM restart cookie writes and PMIC `PON_SOFT_RB_SPARE` pokes strictly on explicit `/chosen/nami-board` / FDT properties (e.g. `qcom,imem-restart` / `pmic-pon-spare`) instead of running unconditionally.
   - Use standard PSCI `SYSTEM_RESET` / `SYSTEM_RESET2` (respecting `HVC` vs `SMC` from FDT `/psci`) as the vendor-neutral fallback when shim encounters a fatal boot error.
2. **`/reserved-memory`-aware `ramlog` allocator (`shim/ramlog.c`):**
   - Parse FDT `/memory` regions and `/reserved-memory` (plus FDT `/memreserve/` blocks) before placing the ramlog mirror and mailbox.
   - Pick the highest safe non-overlapping aligned region below RAM top (still landing on Pixel 5's exact `0x27f200000` / `0x27f800000` when nothing overlaps there, preserving compatibility with `pa27` log tools!).
   - Pass the chosen ramlog mirror/mailbox addresses cleanly into the ADT (`/chosen/nami-board` or `memory-map`) so XNU never has to re-guess them, and disable ramlog gracefully if no safe carveout exists.
3. **Audit remaining shim files (`shim/*.c`):**
   - Ensure `smmuprobe.c` / `disptest.c` / `showlog.c` are either gated out of default builds or read base addresses from FDT/board config; verify `0` `ABS64` relocations in the linked shim binary.
4. **Tests & verification:**
   - Add host unit tests for the FDT `/memory` + `/reserved-memory` + `/memreserve/` ramlog allocator (including Pixel 5 layout, top-of-DRAM TZ carveout layout like Exynos/MediaTek, fragmented RAM banks, and no-space graceful disable).
   - Run `tools/qemu-smoke.py` across EL1 and EL2 configs with synthetic top-of-RAM reserved carveouts.
   - Rebuild `shim` and RAM-boot Pixel 5 (`pa27 cycle`) confirming `ramlog` / `showlog` / `pa27 klog` / `namictl reboot` / `namictl reboot-fastboot` all behave identically.

## Done when

- **host-only:** Shim builds with `0` `ABS64` relocs; host ramlog allocator tests + QEMU `virt` tests with top-of-RAM `/reserved-memory` carveouts pass.
- **verified (userland):** Pixel 5 RAM-boot with the rebuilt shim reaches SpringBoard cleanly, `ramlog` / `pa27 klog` works, and reboot-normal + reboot-fastboot work identically.

## Stop and report if

- Changing `ramlog` placement alters Pixel 5's mirror/mailbox addresses unexpectedly or breaks `pa27 twrp-pull-log` / crashlog extraction.

## Result log
- 2026-12-28 12:01 SYS-51/antigravity [r27-sys51-1 (0CF33956)]: SYS-51 ready for review/merge on task/SYS-51 (7743fcf9). Learnings read: boot L1-L6 + ios16/boot L1-L4, build L12/L16/L20/L24, kernel L28-L30. Done: gated Qcom IMEM restart cookie (0x77665500) and PMIC PON (0x88f/0x85a/0x85b) strictly on explicit FDT (qcom,qpnp-power-on/qcom,pm*-pon, qcom,msm-imem-restart_reason) or /chosen/nami-board properties; added vendor-neutral PSCI SYSTEM_RESET/SYSTEM_RESET2 (HVC/SMC from FDT /psci); implemented /memory+/reserved-memory+/memreserve/-aware ramlog allocator (shim/ramlog.c) + unaligned-safe ADT handoff (shim/adt.c) patching /chosen/nami-board (klog_mirror, ramlog-mailbox) and /chosen/memory-map; gated smmuprobe/disptest/showlog/diag out of default production builds (0 ABS64 relocs). Verified: host-only (11/11 test_shim_ramlog.py, 5/5 test_shim_fdt.py, 17 tools/tests scripts, all 4 repo audits, QEMU virt EL1+EL2 default + 64M /reserved-memory + 64M /memreserve/ + no-ramlog-space + probe-only PSCI HVC/SMC reset); verified (userland) on Pixel 5 via RAM-boot r27-sys51-1 (builds/shim/task_SYS-51-7743fcf906/shim-Image.lz4 + builds/xnu/task_KRN-22-a890826fdf): SpringBoard/backboardd/Metal (90Hz)/USB/Wi-Fi up, shimlog confirms rsv=29, pon sid=0 base=800 ctl=85a/85b spare=88f, exact Pixel 5 ramlog 0x27f200000/0x27f800000, klog 0 panics/0 CRASH, namictl reboot-fastboot + 2nd RAM-boot verified. Left Pixel 5 awake in iOS on RAM-booted r27-sys51-1 (revertible by reboot or pa27 boot r27-krn22-2). Next: review and merge task/SYS-51 into main.
- 2026-12-28 12:01 coordinator/antigravity [r27-sys51-1 (0CF33956)]: merged: task/SYS-51 (7743fcf9) verified (userland) on Pixel 5 r27-sys51-1 (ramlog 27f200000/27f800000 excluding 29 reserved regions, reboot-fastboot & SpringBoard/90Hz/USB/Wi-Fi up, 0 panics) + 7/7 QEMU virt EL1/EL2/carveout/PSCI-reset + 11/11 test_shim_ramlog [no new learnings: SYS-51 already recorded boot learning 8eb68e14]
