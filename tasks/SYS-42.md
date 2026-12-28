# SYS-42: Extract inline NamiOS logic out of 5 large Apple XNU files to shrink base diff

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-42` (worktree `~/wt27/SYS-42`) |
| Priority | P2 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | light (one live RAM-boot pass at the end to verify both 17-kext and monolithic boots) |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-33, SYS-34, SYS-39, SYS-43 |
| Learnings | `kernel`, `build`, `power`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-42` in `xnu/src` (new files in `bsd/dev/nami/core/`, `osfmk/platform/nami/`, `iokit/Kernel/arm/nami/`; zero new `kern.*` sysctls, zero ABI changes) |

## Problem

After `SYS-33` zeroed out Apple crypto diffs (`0 files, +0/-0`), `python3 tools/xnu-diff-audit.py --summary` on `main` (`01c34826`) reports **107 modified stock Apple XNU files** totaling **+3,093 / -122 lines**. Nearly a quarter of that entire base-kernel diff lives as large inline NamiOS blocks pasted directly into just **5 stock Apple files**:

1. `xnu/src/bsd/vfs/vfs_syscalls.c` (**+225 / -22**, 247 changed lines) — inline dyld-cache redirect (`dsc_redirect`), MobileGestalt stale-cache handling (`mg_stale`), and `fchflags` emulation blocks.
2. `xnu/src/iokit/Kernel/IOPMrootDomain.cpp` (**+191 / -5**, 196 changed lines) — inline sleep/wake demand timers, AC-sleep policy, and wake staging logic.
3. `xnu/src/pexpert/arm/pe_fiq.c` (**+180 / -0**, 180 changed lines) — entire GICv3 SPI dispatch table, IRQ-save spinlock, `sweet_spi_attach()` / `sweet_spi_route_any()` / `sweet_spi_mask()` / `sweet_spi_dispatch()` / `sweet_gic_cpu_resume()`, and `sweet_gic_*` helpers.
4. `xnu/src/pexpert/arm/pe_serial.c` (**+159 / -2**, 161 changed lines) — entire 154-line early framebuffer console (`fbcon_*`, `iso_font` rendering, scrolling, transmit hooks).
5. `xnu/src/iokit/KernelConfigTables.cpp` (**+100 / -0**, 100 changed lines) — inline NamiOS IOKit matching/config table entries.

`AGENTS.md` ("Keep layers separable") states: *"Keep changes to Apple's files to a small hook, with the logic in our own files."* Extracting these 5 inline blocks cuts ~700–750 lines out of modified Apple files (~23% of the total XNU patch surface) without changing runtime behavior or breaking `NAMI_KPI_ABI_VERSION` (`1`), making future XNU rebases cleaner and setting up `SYS-43` (Stage 2: modular KPI & export consolidation).

## Goal

Move the inline NamiOS implementations out of the 5 stock Apple XNU files above into NamiOS-owned files (`core/nami_vfs_compat.c`, `core/nami_sleep.c`, `osfmk/platform/nami/nami_gic_spi.c`, `osfmk/platform/nami/nami_fbcon.c`, and `iokit/Kernel/arm/nami/NamiConfigTables.cpp` — or equivalent clean NamiOS-owned compilation units), leaving only minimal `#if defined(ARM64_BOARD_CONFIG_NAMI)` hook calls in Apple's files, with:
- **Zero ABI change** (`NAMI_KPI_ABI_VERSION` remains `1`; existing exported symbol signatures referenced by `tools/nami-core.exports` and the 17 `.kext`s stay 100% compatible).
- **Zero functional regression** on QEMU `virt` (`NAMI_NO_DRIVERS=1`) and live Pixel 5 (`redfin`) for both the 17-kext drop-in boot and the full-driver monolithic boot (including early framebuffer console output, GICv3 SPI interrupts, VFS redirects, IOKit matching, and AP sleep/wake).

## Steps

1. Inspect the full `git diff xnu-12377.121.6-base --` hunks for each of the 5 target Apple files and their existing NamiOS counterpart files (`bsd/dev/nami/core/nami_vfs_compat.c`, `bsd/dev/nami/core/nami_sleep.c`, `osfmk/platform/nami/`, `iokit/Kernel/arm/nami/`). Confirm no symbol exported in `tools/nami-core.exports` changes signature or visibility (if `sweet_spi_*` or `sweet_gic_*` are exported to kexts, keep their exact ABI names here — renaming/pruning exports is `SYS-43`'s job).
2. **`bsd/vfs/vfs_syscalls.c` → `bsd/dev/nami/core/nami_vfs_compat.c`**:
   - Extract the inline NamiOS `dsc_redirect`, `mg_stale`, `fchflags`, and related VFS compat helper logic into `core/nami_vfs_compat.c` (with declarations in a clean `core/` header).
   - Leave thin hook calls under `#if defined(ARM64_BOARD_CONFIG_NAMI)` in `vfs_syscalls.c`. Target reducing `vfs_syscalls.c` from 247 changed lines to <= ~60 lines.
3. **`iokit/Kernel/IOPMrootDomain.cpp` → `bsd/dev/nami/core/nami_sleep.c` (and/or a small C++ shim in `iokit/Kernel/arm/nami/` if `IOPMrootDomain` private fields are touched)**:
   - Extract the inline NamiOS sleep/wake demand timers, AC-sleep policy, and wake staging logic out of `IOPMrootDomain.cpp`, keeping only minimal hook calls inside `IOPMrootDomain.cpp`. Target reducing `IOPMrootDomain.cpp` from 196 changed lines to <= ~50 lines.
4. **`pexpert/arm/pe_fiq.c` → `osfmk/platform/nami/nami_gic_spi.c`**:
   - Move the GICv3 SPI dispatch table, spinlock, `sweet_spi_*` / `sweet_gic_*` functions, and `sweet_vtimer_intid` support into `osfmk/platform/nami/nami_gic_spi.c` (registered in `osfmk/conf/files.arm64` under `config_nami` — check `pexpert/arm/pe_fiq.c` accessors for `gicd_base` / `gicr_base` / `find_gicr_pe_base()` so `pe_fiq.c` only exposes tiny accessors + init/dispatch hooks). Target reducing `pe_fiq.c` from 180 changed lines to <= ~35 lines.
5. **`pexpert/arm/pe_serial.c` → `osfmk/platform/nami/nami_fbcon.c`**:
   - Move the 154-line early framebuffer console (`fbcon_*`) into `osfmk/platform/nami/nami_fbcon.c` (registered in `osfmk/conf/files.arm64` under `config_nami`), leaving only the small serial-driver registration hook in `pe_serial.c`. Target reducing `pe_serial.c` from 161 changed lines to <= ~15 lines.
6. **`iokit/KernelConfigTables.cpp` → `iokit/Kernel/arm/nami/NamiConfigTables.cpp` (or `.inc`/table helper)**:
   - Extract the inline NamiOS matching/config table entries out of `KernelConfigTables.cpp` so Apple's file only carries a 1–5 line hook/include. Target reducing `KernelConfigTables.cpp` from 100 changed lines to <= ~10 lines.
7. **Host builds, audits, and QEMU `virt` verification:**
   - Before invoking any XNU build, check `pgrep -af build.sh` so you do not collide with another session using `xnu-slot-0`.
   - Build `NAMI_NO_DRIVERS=1` kernel (`LB_SUFFIX=-nodrivers`) and verify QEMU `virt` smoke test (`python3 tools/qemu-smoke.py ...`).
   - Run `python3 tools/build-device-kexts.py --device redfin` and `--all-devices --check-sync` to verify all 17 `.kext`s compile and prelink cleanly against the updated `NAMI_NO_DRIVERS=1` base kernel with zero ABI break.
   - Build the full-driver monolithic kernel into `xnu-slot-0` (so `layer-audit.py --check` has a fresh full-driver `kernel.development.nami` with `config_nami_drivers`).
   - Run all host audits:
     - `python3 tools/xnu-diff-audit.py --check` and `--summary` (record exact before/after total Apple-file lines and per-file counts for all 5 files).
     - `python3 tools/layer-audit.py --check` (`call: 0`, `kpi: 0`, `hw: <=5` allowlisted).
     - `python3 tools/check-nami-abi.py --check`.
     - `python3 tools/build-device-kexts.py --all-devices --check-sync`.
     - `python3 tools/agent/nami_names.py --check` on all new/edited NamiOS files.
8. **Live Pixel 5 RAM-boot verification (`ufsroot=userdata`):**
   - Check `pa27 holder` before touching the phone; if another task (e.g. `SYS-40`) holds an active lease, wait or stop cleanly until free.
   - Pack a RAM-boot image using a **post-SYS-13 `userdata` base** (e.g. `r27-sys34-1`, NEVER a pre-SYS-13 `ios27` base) with `MKIMAGE_KEXTS=<dir>` onto the new `NAMI_NO_DRIVERS=1` kernel + all 17 rebuilt kexts, RAM-boot via `pa27 boot`, and confirm:
     - Boot completes to iOS userland (SpringBoard up, SSH/exec responsive, all 17 kexts activated in `NAMI KEXT: summary`, GICv3 SPI interrupts firing, VFS dyld-cache/MG compat intact, no kernel panics).
     - Quick AP sleep/wake or `IOPMrootDomain` sanity check (confirm `nami_sleep` hooks and `IOPMrootDomain` power state transitions work cleanly with no regression).
   - Optionally RAM-boot the full-driver monolithic kernel as well if any driver-init path differed, or confirm the full-driver build passes `layer-audit.py --check` cleanly.
   - Do **not** flash the boot slot, do **not** push to GitHub, do **not** publish a release.
9. Run `pa27 merge-check SYS-42` (or verify worktree readiness) and record the complete before/after `xnu-diff-audit.py` table, audit outputs, and live boot evidence in the Result log.

## Done when

- **host-only:** `python3 tools/xnu-diff-audit.py --summary` shows the 5 target Apple files reduced by **>= 650 lines** combined (total modified Apple XNU lines down from `+3,093 / -122` to <= ~`+2,400`), and `xnu-diff-audit.py --check`, `layer-audit.py --check`, `check-nami-abi.py --check`, and `build-device-kexts.py --all-devices --check-sync` all pass cleanly.
- **host-only:** `NAMI_NO_DRIVERS=1` boots cleanly on QEMU `virt` (`tools/qemu-smoke.py`), and all 17 `.kext`s compile and prelink cleanly against it with `NAMI_KPI_ABI_VERSION = 1` unchanged.
- **verified (userland):** Pixel 5 (`redfin`, `ufsroot=userdata`) RAM-boots the updated `NAMI_NO_DRIVERS=1` kernel + 17 prelinked `.kext`s to SpringBoard/SSH with all 17 kexts active, GICv3 SPIs working, VFS compat working, and `IOPMrootDomain` sleep/wake hooks healthy (zero panics or regressions).

## Stop and report if

- Any of the 5 extractions would require changing a `NAMI_KPI_ABI_VERSION` signature or removing a `tools/nami-core.exports` symbol (defer that to `SYS-43`).
- Moving `pe_fiq.c` or `pe_serial.c` logic into `osfmk/platform/nami/` runs into an XNU link-order, early-boot-mapping (`__TEXT_EXEC` / `SECURITY_READ_ONLY_LATE`), or `pexpert` header cycle that cannot be solved cleanly with tiny accessors.
- Pixel 5 is continuously held by another active session (`SYS-40`) when you reach Step 8 — complete all host/QEMU verification and pause cleanly rather than stealing the phone lease.

## Result log
- 2026-12-28 01:18 SYS-42/antigravity [r27-sys40-1 (517243E1)]: read kernel L23-L25, build L16-L18, power L32-L34, tooling L85-L87; extracted inline NamiOS logic from all 5 Apple XNU files on task/SYS-42 (8d26df24): vfs_syscalls.c 247->54 (+39/-15), IOPMrootDomain.cpp 196->45 (+40/-5), pe_fiq.c 180->17 (+17/-0), pe_serial.c 161->23 (+21/-2), KernelConfigTables.cpp 100->3 (+3/-0) (5-file diff 884->142, -742 lines; total modified Apple XNU 107 files +3093/-122=3215 -> +2363/-115=2478, -737 net lines); host-only verified: NAMI_NO_DRIVERS=1 build ok (16s), QEMU virt smoke PASS (all 11 milestones, 0 panics, 2.48s), all 17 redfin kexts built & prelink-VERIFIED (abi=1), full-driver xnu-slot-0 build ok (26s), layer-audit.py --check PASS (call:0, kpi:0, hw:5 allowlisted), xnu-diff-audit.py --check PASS, check-nami-abi.py --check PASS, build-device-kexts.py --all-devices --check-sync PASS; packed RAM-boot image r27-sys42-1 (NAMI_NO_DRIVERS=1 8d26df2429 + 17 kexts onto r27-sys34-1, ufsroot=userdata, sha256 6231a1bc); paused before Step 8 because SYS-40 continuously holds exclusive Pixel 5 lease (renewed to 535s) / next: once SYS-40 releases Pixel 5, run pa27 start SYS-42, pa27 boot r27-sys42-1, verify SpringBoard+SSH+17 kexts+GICv3 SPIs+VFS compat+IOPMrootDomain sleep/wake hooks, then pa27 merge-check SYS-42
- 2026-12-28 03:10 coordinator/antigravity [r27-sys42-1 (2B5751E3)]: merged: task/SYS-42 (8d26df24 -> 94647d23) verified live on Pixel 5 (r27-sys42-1, 17/17 kexts, SpringBoard+backboardd up, 0 panics) and merged into main (-742 lines across 5 Apple files, -737 net across 107 Apple files) [no new learnings: SYS-42 already recorded its build learning in 61ae32dd; this close-out was live Pixel 5 RAM-boot verification and merge only]
