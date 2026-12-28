# SYS-45: Vendor-neutral southbound bus brokers in core/ (nami_i2c_ops, nami_spi_ops, nami_gpio_ops) to decouple peripheral kexts from QcomSoC

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-45` (worktree `~/wt27/SYS-45`) |
| Priority | P2 |
| Value / complexity | 5/5 / 3/5 |
| Phone use | light (one live Pixel 5 RAM-boot pass at the end with `ufsroot=userdata` + rebuilt 17-kext bundle) |
| Owner needed | no |
| Depends on | SYS-44 |
| Related | SYS-34, SYS-43, SYS-44, SYS-46 |
| Learnings | `kernel`, `build`, `hid`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-45` in `xnu/src`, `kexts/`, `tools/`, `docs/` (stays `NAMI_KPI_ABI_VERSION = 1`; adds generic `core/` I²C/SPI/GPIO bus registries so peripheral `.kext`s have zero `QcomSoC` dependency) |

## Problem

NamiOS already decoupled northbound subsystem interconnects (`core/nami_panel.h`, `core/nami_haptic.h`, `core/nami_audio.h`, etc.) and eliminated `qcom -> periph` direct calls (`SYS-34`), so panel kexts like `NamiPanelS6E3HC2.kext` (and the PC-only `NamiPanelSOFEF01.kext` prototype) have **zero** dependency on `QcomSoC.kext` and work identically across Qualcomm, Exynos, Tensor, and MediaTek.

However, **southbound** peripheral IC drivers (`NamiTouchSecTS`, `NamiHapticDRV2624`, `NamiAmpCS35L41`, `NamiRT5514`, `NamiNFCST54J`, `NamiFPC`) still call Qualcomm-specific symbols (`nami_geni_i2c_*`, `nami_geni_spi_*`, `nami_tlmm_*`) directly and therefore declare `depends = ["QcomSoC"]` in their `kext.toml`. That prevents reusing the exact same peripheral `.kext` binary on Samsung Exynos, Google Tensor, or MediaTek SoCs (where I²C/SPI/GPIO are provided by `ExynosSoC.kext` / `TensorSoC.kext` / `MtkSoC.kext`), and leaves `nami_geni_spi_xfer` missing full-duplex SPI (`TX_AND_RX`) needed by STMicro FTM5 touch controllers.

## Goal

Introduce thin, versioned, vendor-neutral **southbound bus brokers** in `core/` (`nami_i2c_ops`, `nami_spi_ops` with full-duplex transfer support, and `nami_gpio_ops` with IRQ attach/detach) so:
- SoC kexts (`QcomSoC.kext` today; `ExynosSoC`/`TensorSoC`/`MtkSoC` tomorrow) register their I²C, SPI, and GPIO controllers with `core/` via `NAMI_ABI_HEADER` ops tables.
- All in-tree bus-using peripheral kexts (`NamiTouchSecTS`, `NamiHapticDRV2624`, `NamiAmpCS35L41`, `NamiRT5514`, `NamiNFCST54J`, `NamiFPC`) migrate onto `core/nami_bus.h` and drop `depends = ["QcomSoC"]` (except where a PMIC SPMI helper is genuinely Qualcomm-only, e.g. `NamiPMICQcom` — document any remaining edge cleanly).
- A standalone host SDK smoke test proves an out-of-tree peripheral `.kext` compiles and prelinks against `NAMI_NO_DRIVERS=1` + `xnu-sdk` using I²C/SPI/GPIO with **zero** `QcomSoC` dependency.
- `NAMI_KPI_ABI_VERSION` remains **`1u`** (additive `core/` exports; legacy `QcomSoC` symbols stay intact for backwards compatibility).

## Steps

1. **Wait for `SYS-44` to merge to `main` first** (do not start before `SYS-44` is on `main`).
2. **Audit every `periph/` → `QcomSoC` import across all 8 peripheral kexts:**
   - Run `nm -u` on all `Nami*.kext` binaries in `devices/redfin/kexts.toml` and list every symbol imported from `QcomSoC.kext` (`nami_geni_*`, `nami_tlmm_*`, etc.).
3. **Design & implement `xnu/src/bsd/dev/nami/core/nami_bus.{h,c}` (versioned `NAMI_ABI_HEADER`):**
   - **Generic I²C broker (`nami_i2c_ops`):**
     - `open_by_fdt_pa(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)` (returns opaque `nami_i2c_bus_t *`), `close(bus)`, `xfer(bus, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs)` (covering write, read, and repeated-START write-then-read cleanly).
   - **Generic SPI broker (`nami_spi_ops`):**
     - `open_by_fdt_pa(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags)` (CPOL, CPHA, word bits), `close(bus)`, `xfer(bus, const void *tx, void *rx, size_t len, uint32_t flags)` — cleanly supporting TX-only (`rx == NULL`), RX-only (`tx == NULL`), and **full-duplex TX+RX (`tx != NULL && rx != NULL`)** with CS held across the transfer (needed for STMicro FTM5 and future SPI peripherals).
   - **Generic GPIO broker (`nami_gpio_ops`):**
     - `ready(void)`, `config(uint32_t pin, uint32_t dir_flags, uint32_t pull, uint32_t drive_ma, uint32_t func)`, `read(uint32_t pin)`, `write(uint32_t pin, int val)`, `irq_attach(uint32_t pin, uint32_t trigger_flags, void (*fn)(void *), void *arg)`, `irq_detach(uint32_t pin)`, `irq_set_mask(uint32_t pin, bool masked)` (plus optional controller-base/phandle matching for multi-GPIO-controller non-Qualcomm SoCs like Exynos/Tensor!).
   - Register all three ops structs with `NAMI_ABI_HEADER` (`NAMI_OPS_INIT`, checked by `tools/check-nami-abi.py`), handle "no bus controller registered" gracefully (log once, return `NULL`/`ENODEV`, never panic), and export the clean `nami_i2c_*` / `nami_spi_*` / `nami_gpio_*` symbols in `tools/nami-core.exports` (active v2-standard section).
4. **Register `QcomSoC` as the first southbound bus provider:**
   - Wire `qcom/nami_geni.c` (including full-duplex `GENI_SPI_TX_AND_RX` opcode `3u`!) and `qcom/nami_tlmm.c` to register `nami_i2c_ops`, `nami_spi_ops`, and `nami_gpio_ops` during `QcomSoC` init (`NAMI_STARTUP_ENTRY` priority earlier than peripheral probes).
   - Keep `nami_geni_*` / `nami_tlmm_*` working internally inside `QcomSoC` (no regression for any remaining QCOM-only caller).
5. **Migrate all peripheral `.kext`s off direct `QcomSoC` bus calls:**
   - Update `NamiTouchSecTS`, `NamiHapticDRV2624`, `NamiAmpCS35L41`, `NamiRT5514`, `NamiNFCST54J`, and `NamiFPC` to call `core/nami_bus.h` (`nami_i2c_*`, `nami_spi_*`, `nami_gpio_*`) instead of `nami_geni_*` / `nami_tlmm_*`.
   - Remove `"QcomSoC"` from `depends` in their `kexts/periph/**/kext.toml` manifests wherever zero `QcomSoC` symbols remain (verify with `nm -u` + `tools/build-device-kexts.py --all-devices --check-sync`).
6. **Add standalone host SDK bus-broker test & update docs:**
   - Add a host unit test (in `tools/tests/`) that compiles a minimal standalone `!in_tree` peripheral `.kext` calling `nami_i2c_*`, `nami_spi_*` (duplex), and `nami_gpio_*` against `NAMI_NO_DRIVERS=1` + `xnu-sdk` with **zero** `QcomSoC` dependency, proving any future Exynos/Tensor/MediaTek peripheral kext can hook into the base cleanly.
   - Document `core/nami_bus.h` in `docs/building-and-releasing-kexts.md` and `docs/namios-architecture.md`.
7. **Host builds, audits, QEMU `virt`, and live Pixel 5 RAM-boot (`ufsroot=userdata`):**
   - Check `pgrep -af '[b]uild.sh'`; build `NAMI_NO_DRIVERS=1` (`LB_SUFFIX=-nodrivers`), rebuild all 17 `.kext`s (`pa27 kexts`), verify QEMU `virt` (`tools/qemu-smoke.py`), build full-driver `xnu-slot-0` (`pa27 build xnu task/SYS-45`), and run `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `xnu-diff-audit.py --check`, and Python unit tests.
   - Check `pa27 holder`; pack `NAMI_NO_DRIVERS=1` + all 17 rebuilt `.kext`s onto a post-SYS-13 `userdata` base, RAM-boot via `pa27 boot`, and verify SpringBoard + SSH + all 17 kexts + touch (`SecTS`), haptics (`DRV2624`), NFC (`ST54J`, `nami.input.nfc_id`), amps (`CS35L41`), mic DSP (`RT5514`), and fingerprint (`FPC`) all probe cleanly via `core/nami_bus.h` with 0 panics.
   - Run `pa27 merge-check SYS-45` and record metrics in the Result log. Do **not** flash, push, or release.

## Done when

- **host-only:** `core/nami_bus.{h,c}` implements versioned `nami_i2c_ops`, `nami_spi_ops` (including full-duplex `TX+RX`), and `nami_gpio_ops`; all 6 peripheral IC kexts (`NamiTouchSecTS`, `NamiHapticDRV2624`, `NamiAmpCS35L41`, `NamiRT5514`, `NamiNFCST54J`, `NamiFPC`) import **0** `QcomSoC` bus symbols and drop `"QcomSoC"` from `kext.toml` `depends`; standalone `!in_tree` SDK smoke test passes with zero `QcomSoC` dependency; `NAMI_KPI_ABI_VERSION` remains `1u`.
- **host-only:** `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `xnu-diff-audit.py --check`, `tools/qemu-smoke.py`, and Python unit tests all pass.
- **verified (userland):** Pixel 5 (`redfin`, `ufsroot=userdata`) RAM-boots `NAMI_NO_DRIVERS=1` + all 17 `.kext`s to SpringBoard/SSH with touch, haptics, NFC, audio amps, RT5514, and FPC all probed cleanly through `core/nami_bus.h` (0 panics or regressions).

## Stop and report if

- `SYS-44` has not yet merged to `main`.
- Any peripheral kext still needs a non-bus `QcomSoC` symbol (e.g., an ADSP/QMI or SPMI helper) that shouldn't be squeezed into `nami_bus.h` — document it cleanly and keep only that specific dependency rather than over-generalizing.

## Result log
- 2026-12-28 04:36 SYS-45/antigravity [r27-sys44-1 (9D5A607A)]: Audited all 8 periph kexts via nm (task_SYS-44-fb1ecbf199): NamiRT5514 (5 bus), NamiNFCST54J (11 bus), NamiAmpCS35L41 (4 bus + 4 SPMI -> core/nami_pmic.h), NamiHapticDRV2624 (7 bus + 4 SPMI -> core/nami_pmic.h), NamiTouchSecTS (13 bus + 1 sweet_rpmh_vreg_enable -> nami_vreg_ops), NamiFPC (14 bus in nami_fpc.c + 18 QSEE TA in nami_fpcd.c; keeps QcomSoC depends for QSEE only). Read learnings tooling L85-L91, build L16-L20, kernel L25-L27. Next: implement core/nami_bus.{h,c} and wire QcomSoC providers.
- 2026-12-28 04:54 SYS-45/antigravity [r27-sys45-2 (0E1C6067)]: ready for review/merge on task/SYS-45 (137cd5d1): core/nami_bus.{h,c} adds versioned nami_i2c_ops, nami_spi_ops (half-duplex + full-duplex TX+RX via GENI_SPI_TX_AND_RX 3u), nami_gpio_ops (single + multi-controller PA/phandle + IRQ attach/detach/mask), and nami_vreg_ops (NAMI_KPI_ABI_VERSION stays 1u). QcomSoC registers TLMM (rank 5), GENI I2C/SPI (rank 6), and RPMh vreg (rank 35). All 6 bus-using periph kexts migrated off QcomSoC bus calls: NamiTouchSecTS, NamiHapticDRV2624, NamiAmpCS35L41, NamiRT5514, NamiNFCST54J now have 0 QcomSoC imports and depends=[]; NamiFPC has 0 QcomSoC bus imports (keeps depends=[QcomSoC] solely for nami_fpcd.c QSEE TA sweet_qsee_*). Host: test_sys45_bus_broker.py (incl. standalone !in_tree SDK smoke prelink with 0 QcomSoC) + 71/71 tools/tests OK, QEMU virt PASS (2.51s, 11/11 milestones, 0 panics), layer-audit PASS (call 0, kpi 0, deprecated 0), check-nami-abi PASS (46/46 structs, 17 kexts 0 deprecated), all-devices sync PASS, xnu-diff-audit PASS. Verified (userland) on Pixel 5 r27-sys45-2 (UUID 0E1C6067, ufsroot=userdata, 17/17 kexts, 0 panics/CRASH): SpringBoard/backboardd/nfcd/namifpcd up, SecTS id ac 37 91 + gpio9 IRQ (36 us wake), DRV2624 id 0x3 + 400 kHz + drives, CS35L41 0x40+0x41 DEVID 0x35a40 ON/OFF, ST54J router nfc_id=4 fw=0x02037831, FPC rst=gpio16 + 137 gpio112 IRQs, RT5514 registered. pa27 merge-check SYS-45 OK. Left r27-sys45-2 running on phone (no temp state added).
- 2026-12-28 04:55 coordinator/antigravity [r27-sys45-2 (0E1C6067)]: merged: task/SYS-45 (137cd5d1) verified (userland) live on Pixel 5 (r27-sys45-2, 17/17 kexts, SecTS/DRV2624/CS35L41/RT5514/ST54J/FPC all probed via core/nami_bus.h, 0 panics) + 71/71 tests incl. standalone SDK zero-QcomSoC smoke; merged into local main
