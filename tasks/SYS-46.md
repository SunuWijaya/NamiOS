# SYS-46: Data-driven QcomSoC sweep: FDT/device.toml-derived TLMM tiles, QUPv3 GENI clocks/pinmux, full-duplex SPI, and sibling Snapdragon tables (SM7150/SM8150)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-46` (worktree `~/wt27/SYS-46`) |
| Priority | P2 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | light (one live Pixel 5 regression RAM-boot pass at the end with `ufsroot=userdata` + rebuilt 17-kext bundle) |
| Owner needed | no |
| Depends on | SYS-45 |
| Related | SYS-32, SYS-44, SYS-45 |
| Learnings | `kernel`, `build`, `display`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-46` in `xnu/src/bsd/dev/nami/qcom/`, `tools/mkadt.py`, `devices/{bramble,barbet,sunfish,flame}/`, `tools/tests/` (stays `NAMI_KPI_ABI_VERSION = 1`; eliminates SM7250-only hardcoding in `QcomSoC` by deriving bus/pinctrl/carveout data from FDT/`device.toml` + compact per-SoC silicon tables) |

## Problem

Our PC-only audit of the 4 sibling Qualcomm device packs (`devices/bramble`, `devices/barbet`, `devices/sunfish`, `devices/flame`) exposed concrete SM7250-only hardcoding in `QcomSoC` and starter-pack discrepancies that block clean drop-in bring-up on sibling Snapdragon devices:

1. **FDT-derivable facts are still hardcoded to SM7250 (`lito`):**
   - `xnu/src/bsd/dev/nami/qcom/nami_tlmm.c` hardcodes SM7250 tile offsets (`+0x100000` / `+0x500000` / `+0x900000`) instead of reading multi-region `reg` + `reg-names = "west","east","north","south"` directly from the live FDT pinctrl node.
   - `xnu/src/bsd/dev/nami/qcom/nami_geni.c` (`nami_geni_i2c_open_pa()` / `nami_geni_spi_open_pa()`) hardcodes `is_sm7250` pin numbers (`pin_sda = 46/47`, `6/7`, SPI `42..45`) and SE matching (`NAMI_PA_HAPTICS_SE`, `NAMI_PA_MIC_SE`, `NAMI_PA_TOUCH_SE`) instead of parsing `pinctrl-0` (`pins` + `function`) and `clocks` directly from the live FDT SE node.
   - `xnu/src/bsd/dev/nami/qcom/nami_qcom_fdt.c` only matches `"sec,sec_ts"` for `NAMI_PA_TOUCH_SE` (missing `"st,fts"` used by `bramble`, `barbet`, `sunfish`, and `flame`) and misses `"cirrus,cs40l25a"` for `NAMI_PA_HAPTICS_SE`.
   - `tools/mkadt.py` never writes `[display].panel` as `display-panel` into `/chosen/nami-board` (even though `NamiFramebuffer.cpp` reads it), and non-`redfin` packs lack automatic derivation of `/reserved-memory` carve-outs (`dsi_pkt_mem` from `cont_splash_region`, `mdss_carve`, `rmtfs_mem`).
2. **Silicon register-layout constants not present in FDT lack a clean data-driven table + `device.toml` override:**
   - Qualcomm's FDT does **not** carry two small silicon-constant maps (Linux keeps them in `drivers/pinctrl/qcom/pinctrl-*.c` and `drivers/clk/qcom/gcc-*.c`):
     - **TLMM pin-to-tile assignment** (~40 bytes per SoC: 2 bits per pin for `WEST`/`EAST`/`NORTH`/`SOUTH`). Currently only `lito_pin_tile()` exists; non-SM7250 falls back to `TILE_FLAT`, breaking SM7150 (`sunfish`) and SM8150 (`flame`).
     - **GCC QUPv3 clock-ID → register-offset table** (`vote_off`, `vote_bits`, `rcg_off`, `branches[]`) for SEs whose clocks aren't left warm by ABL.
   - Both should be stored as compact, table-driven per-SoC descriptors in `qcom/` (covering `sm7250`, `sm7150`, `sm8150`) **AND** accept optional overrides via `SYS-44`'s dynamic `/chosen/nami-board` string properties so a brand-new Snapdragon chip can bring up without even recompiling `QcomSoC.kext`!
3. **Device pack hardware mismatches caught in `devices/{bramble,barbet,sunfish,flame}/`:**
   - Panels: `sunfish`, `bramble`, and `barbet` all use Samsung `sofef01` (`barbet` height `2400`), not `s6e3fa9`/`s6e3fc3`; `flame` uses `nt37280`.
   - `kexts.toml`: `bramble`/`barbet` mis-list `NamiTouchSecTS` (they use STMicro FTM5); `flame` mis-lists `NamiHapticDRV2624` and `NamiAmpCS35L41` (it uses `CS40L25A` + `CS35L36`); `barbet` mis-lists `NamiAmpCS35L41` (it uses `TAS2562`); `bramble`/`barbet`/`sunfish` omit `NamiRT5514`; `flame`/`sunfish` `device.conf` notes still say Adreno A618/A640 and IPA v4.1/v4.2 catalog entries are missing (already added in `SYS-32`).

## Goal

Sweep `QcomSoC` and the sibling Snapdragon device packs so `QcomSoC` derives everything possible from the live FDT / `/chosen/nami-board` at boot, keeps unavoidable silicon constants in tiny declarative tables (with `device.toml` override hooks), and leaves `devices/{bramble,barbet,sunfish,flame}/` accurate and ready for community testers.

## Steps

1. **Wait for `SYS-45` to merge to `main` first** (do not start before `SYS-45` is on `main`).
2. **Audit every hardcoded SM7250 assumption across `xnu/src/bsd/dev/nami/qcom/`:**
   - Sweep `nami_tlmm.c`, `nami_geni.c`, `nami_qcom_fdt.c`, `nami_spmi.c`, `nami_ufs.c`, `nami_usb.c`, `nami_mpss.c`, `nami_adsp.c`, `nami_ipa.c`, and `nami_a6xx_catalog.h` for `sm7250` / `lito` conditionals and static register tables.
   - Classify each item into: (a) readable directly from live FDT, (b) readable from `/chosen/nami-board` (`device.toml`), or (c) compact silicon table keyed by `soc` / FDT compatible.
3. **Make `qcom/nami_tlmm.c` FDT + table + board-override driven:**
   - Parse `reg` + `reg-names` (`west`, `east`, `north`, `south`, or single flat region) and summary IRQ directly from the live FDT pinctrl node (`qcom,*-pinctrl` / `gpio-controller`).
   - Replace `lito_pin_tile()` with a compact 2-bit-per-pin tile lookup table keyed by FDT compatible (`qcom,lito-pinctrl`, `qcom,sm7150-pinctrl` / `qcom,sdmmagpie-pinctrl`, `qcom,sm8150-pinctrl` — sourced from mainline Linux `drivers/pinctrl/qcom/pinctrl-*.c`, GPL-2.0 compatible / hardware facts only), PLUS an optional dynamic `/chosen/nami-board` override (`tlmm-pin-tiles` byte array) so future Snapdragon SoCs can supply pin-to-tile maps via `device.toml` without recompiling `QcomSoC.kext`.
4. **Make `qcom/nami_geni.c` & `qcom/nami_qcom_fdt.c` FDT + table + board-override driven:**
   - Parse `pinctrl-0` phandle chains on the GENI SE FDT node to discover exact TLMM pin numbers (`pins = "gpioN"`) and mux function dynamically from the device's FDT instead of hardcoding SM7250 pins!
   - Parse the SE's `clocks` property (GCC clock ID) and look up `(vote_off, vote_bits, rcg_off, branches[])` from compact per-SoC GCC QUP tables (`sm7250`, `sm7150`, `sm8150`) — with graceful fallback when ABL left the SE clock already enabled and optional `/chosen/nami-board` override!
   - Ensure full-duplex SPI (`GENI_SPI_TX_AND_RX`, op `3u` from `SYS-45`) is exercised cleanly in host/driver checks.
   - Update `qcom/nami_qcom_fdt.c` to match `"st,fts"` alongside `"sec,sec_ts"` for `NAMI_PA_TOUCH_SE` and `"cirrus,cs40l25a"` alongside `"ti,drv2624"` for `NAMI_PA_HAPTICS_SE`.
5. **Improve `tools/mkadt.py` & fix sibling `devices/{bramble,barbet,sunfish,flame}/` packs:**
   - Emit `[display].panel` into `/chosen/nami-board` (`display-panel`) in `tools/mkadt.py` so `NamiFramebuffer.cpp` honors `device.toml` overrides.
   - Add `/reserved-memory` FDT helper in `tools/mkadt.py` / `pull-soc.sh` to auto-derive `dsi_pkt_mem` (`cont_splash_region` end - `0x1000`) when a real device FDT is supplied.
   - Fix the verified hardware discrepancies in `devices/{bramble,barbet,sunfish,flame}/{device.toml,kexts.toml,device.conf}` (accurate panel names/heights, remove mismatched kexts like `NamiTouchSecTS` on `bramble`/`barbet`, `DRV2624`/`CS35L41` on `flame`, `CS35L41` on `barbet`; add `NamiRT5514` where present; update stale A618/A640/IPA notes in `device.conf`). Keep `build-device-kexts.py --all-devices --check-sync` green!
6. **Host unit tests, audits, QEMU `virt`, and live Pixel 5 regression RAM-boot (`ufsroot=userdata`):**
   - Add host unit tests covering:
     - TLMM FDT `reg-names` + pin-to-tile lookups across SM7250, SM7150, SM8150, and a synthetic `/chosen/nami-board` `tlmm-pin-tiles` override.
     - GENI FDT `pinctrl-0` pin/function resolution and per-SoC GCC clock lookup across SM7250 (`redfin`/`bramble`/`barbet`), SM7150 (`sunfish` SE7), and SM8150 (`flame` SE4).
     - `mkadt.py` emitting `display-panel` and validating all 5 device packs (`redfin`, `bramble`, `barbet`, `sunfish`, `flame`).
   - Run full kext build (`pa27 kexts`), `build-device-kexts.py --all-devices --check-sync`, `layer-audit.py --check`, `check-nami-abi.py --check`, `xnu-diff-audit.py --check`, QEMU `virt` smoke, and Python unit tests.
   - Check `pa27 holder`; RAM-boot `NAMI_NO_DRIVERS=1` + all 17 rebuilt `.kext`s on Pixel 5 (`ufsroot=userdata`) and verify TLMM (`lito` via FDT `reg-names` + pinmux), GENI I²C/SPI (touch, haptics, NFC, RT5514), display, and all 17 kexts work identically with 0 panics.
   - Run `pa27 merge-check SYS-46` and record full audit results in the Result log. Do **not** flash, push, or release.

## Done when

- **host-only:** `qcom/nami_tlmm.c` reads tile bases from FDT `reg-names`, supports compact per-SoC pin-to-tile tables for `sm7250`/`sm7150`/`sm8150` plus `/chosen/nami-board` override; `qcom/nami_geni.c` resolves pins/func from FDT `pinctrl-0` and supports `sm7250`/`sm7150`/`sm8150` GCC QUP clock tables; `tools/mkadt.py` emits `display-panel`; all 5 `devices/*/` packs are factually accurate and pass `build-device-kexts.py --all-devices --check-sync`; new host unit tests + all audits + QEMU `virt` pass.
- **verified (userland):** Pixel 5 (`redfin`, `ufsroot=userdata`) RAM-boots `NAMI_NO_DRIVERS=1` + all 17 rebuilt `.kext`s to SpringBoard/SSH with FDT-resolved TLMM & GENI I²C/SPI buses driving touch, haptics, NFC, and RT5514 cleanly (0 panics or regressions).

## Stop and report if

- `SYS-45` has not yet merged to `main`.
- Parsing live Pixel 5 FDT `pinctrl-0` reveals any Android DTB quirk (e.g. split mux/config child nodes) that needs a fallback — keep the FDT parser resilient to both single-node and child-node Qualcomm pinctrl bindings and log what was found.

## Result log
- 2026-12-28 05:33 SYS-46/gemini [r27-sys46-2 (0E1C6067)]: ready for review/merge on task/SYS-46 (6ae3f925): read learnings kernel L7-L9,L12-L16,L28, build L12,L16, display L41, tooling L71,L80,L91; data-driven TLMM/GENI FDT+tables (SM7250/SM7150/SM8150) + /chosen/nami-board overrides + mkadt display-panel/reserved-memory + accurate bramble/barbet/sunfish/flame packs; host 76/76 unit tests + all audits + QEMU virt pass; verified (userland) live on Pixel 5 r27-sys46-2 (NAMI_NO_DRIVERS=1 + 17/17 kexts, ufsroot=userdata, SpringBoard/touch/haptics/NFC/RT5514/display up, 0 panics, left running on phone; undo via pa27 boot r27-sys45-2); merge-check ok
- **2026-12-28 (SYS-46/gemini, branch `task/SYS-46`, commit `6ae3f925`):**
  - **Implemented:**
    - `xnu/src/bsd/dev/nami/qcom/nami_tlmm.{c,h}`: FDT multi-region `reg` + `reg-names` (`south`, `west`, `east`, `north`) and summary IRQ discovery (excluding `lpi-pinctrl`/`cdc-pinctrl`/`spmi-gpio`); compact 2-bit-per-pin tile tables for SM7250 (`lito`, 146 pins 0..145 — fixing 28 latent pin-to-tile mismatches vs old `lito_pin_tile()`), SM7150 (`sdmmagpie`, 119 pins), and SM8150 (`msmnile`, 175 pins) with single-region fallback offsets and flat fallback; per-SoC non-1 QUP pinmux exception lookup (`nami_tlmm_resolve_func()`); dynamic `/chosen/nami-board` `tlmm-pin-tiles` override via `nami_board_prop_str()` (supporting both char-per-pin `"SWEN..."` and `"hex:..."` formats).
    - `xnu/src/bsd/dev/nami/qcom/nami_geni.{c,h}`: eliminated all SM7250-only hardcoding; resolves enabled FDT SE nodes by `reg` + protocol (`qcom,i2c-geni`/`qcom,geni-i2c`, `qcom,spi-geni`/`qcom,geni-spi`), parses `pinctrl-0` phandle chains across both single-node and Qualcomm child `mux`/`config` subnodes (supporting multi-phandle chains and per-pin asymmetric mux funcs), looks up FDT `clocks` GCC IDs across compact 7-wrapper tables for SM7250, SM7150 (both downstream `qcom,gcc-sdmmagpie` and upstream `qcom,sm7150-gcc`), and SM8150, supports `/chosen/nami-board` `geni-clk-<pa>` / `geni-clk-override` overrides with graceful warm-clock fallback, and programs `NAMI_GENI_RX_WORD_LEN`/`NAMI_GENI_RX_TRANS_CFG` alongside TX for full-duplex SPI.
    - `xnu/src/bsd/dev/nami/qcom/nami_qcom_fdt.c` & `tools/soc-args.py`: added `"st,fts"` for `NAMI_PA_TOUCH_SE`, `"cirrus,cs40l25a"` for `NAMI_PA_HAPTICS_SE`, upstream `"qcom,*-tlmm"` / `"-gcc"` / `"qcom,geni-se-qup"` / `"qcom,geni-i2c"` matching, and auto-derived `dsi_pkt_mem` in `--emit-toml`.
    - `tools/mkadt.py`: emits `[display].panel` as `display-panel` (plus optional `tlmm-pin-tiles` / `geni-clk-override`) into `/chosen/nami-board`, and adds `derive_reserved_memory_carveouts()` to auto-derive `dsi_pkt_mem` (`cont_splash_region` end - `0x1000`).
    - `devices/{bramble,barbet,sunfish,flame}/{device.toml,kexts.toml,device.conf}`: fixed panels (`sofef01` on `bramble`/`barbet`/`sunfish` with `barbet` height `2400`, `nt37280` on `flame`), corrected kext sets (removed `NamiTouchSecTS` on `bramble`/`barbet`, `NamiAmpCS35L41` on `barbet`/`flame`, `NamiHapticDRV2624` on `flame`; added `NamiRT5514` on `bramble`/`barbet`/`sunfish`), and updated stale A618/A640/IPA notes.
    - `tools/tests/test_sys46_qcom_datadriven.py` & `tools/tests/test_nami_kext.py`: added C11 unit tests exercising real `nami_tlmm.c` + `nami_geni.c` + `nami_qcom_fdt.c` across SM7250, SM7150 (AOSP + upstream), SM8150, and synthetic future SoC overrides, plus `mkadt.py` / `soc-args.py` / all 5 device pack checks.
  - **Verification (host-only):**
    - `python3 -m unittest -v tools/tests/test_sys46_qcom_datadriven.py`: 5/5 PASS (C11 `-Wall -Wextra -Werror` + Python).
    - `python3 -m unittest discover -s tools/tests -p "test_*.py"`: 76/76 PASS (including `sunfish` 14-kext and `flame` 10-kext build+prelink verification and `SYS-39` provenance/dirty check).
    - `python3 tools/build-device-kexts.py --all-devices --check-sync`: PASS (17 registry kexts, 5 devices: redfin 17, bramble 15, barbet 14, sunfish 14, flame 10).
    - `python3 tools/check-nami-abi.py --check`: PASS (`46/46` ops structs, `NAMI_KPI_ABI_VERSION=1`).
    - `python3 tools/layer-audit.py --check` (against full-driver `xnu-slot-0` `task_SYS-46-6ae3f925a4`): PASS (`call: 0`, `deprecated: 0`, `hw: 5/5`, `kpi: 0`).
    - `python3 tools/xnu-diff-audit.py --check`: PASS.
    - `python3 tools/qemu-smoke.py`: PASS driverless (`2.44s`, 11/11 milestones, 0 panics) AND PASS with `NamiCoreCrypto.kext` + `QcomSoC.kext` (`2.29s`, 11/11 milestones, 0 panics).
  - **Verification (verified (userland), live Pixel 5 `redfin`, `ufsroot=userdata`):**
    - Built `NAMI_NO_DRIVERS=1` base kernel (`task_SYS-46-6ae3f925a4-nodrivers`) + all 17 clean `.kext`s (`pa27 kexts`), packed `r27-sys46-2` onto `r27-sys45-2` (`MKPAYLOAD_DIR=~/wt27/SYS-46/tools`), RAM-booted via `pa27 boot r27-sys46-2` (`verified`, USB RTT 1.3 ms + Wi-Fi up, 0 panics).
    - Confirmed in live klog: `NAMI KEXT: summary loaded=17 rejected=0`, `SWEET FB: panel 's6e3hc2' ... bound`, `NAMI TLMM: base=0xf000000 layout=sm7250 src=fdt-single summary_irq=240 (S=0xf100000 W=0xf500000 E=0xf900000 N=0)`, `NAMI GENI (i2c@984000): FDT/table resolve clk=fdt-clocks pins=fdt-pinctrl(2)` (`pins=6/7 func=1/1`, NFC ST54J probe 1 ok + RT5514 registered), `NAMI GENI (i2c@98c000): FDT/table resolve clk=fdt-clocks pins=fdt-pinctrl(2)` (`pins=46/47 func=1/1`, DRV2624 id `0x3` + userland haptic drive ok), `NAMI GENI (spi@880000): FDT/table resolve clk=fdt-clocks pins=fdt-pinctrl(4)` (SecTS id `ac 37 91`, `1080x2340`, `sense on`), and `SpringBoard` / `backboardd` / `wifid` / `nfcd` running.
    - `pa27 merge-check SYS-46`: `ok: r27-sys46-2 (base 6ae3f925, kexts: QcomSoC@6ae3f925) booted verified 2026-12-28 05:31`. Ready for review/merge.
- 2026-12-28 05:34 coordinator/antigravity [r27-sys46-2 (0E1C6067)]: merged: task/SYS-46 (12b2e312) verified (userland) live on Pixel 5 (r27-sys46-2, 17/17 kexts, FDT TLMM+GENI clocks/pinctrl-0 driving SecTS/DRV2624/ST54J/RT5514, 0 panics) + 76/76 tests + 5 device packs synced; merged into local main
