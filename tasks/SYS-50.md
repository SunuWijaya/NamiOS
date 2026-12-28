# SYS-50: Vendor-neutral PCIe root-complex and GICv3 ITS/MSI bus broker in core/

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-50` (worktree `~/wt27/SYS-50`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (unlocks PCIe Wi-Fi and PCIe modems on Exynos, Tensor, MediaTek, and SM8250+ Snapdragons via clean kext boundaries) / 4/5 |
| Phone use | light (host unit tests + QEMU `virt` PCIe ECAM + GICv3 ITS verification + 1 Pixel 5 `pa27 cycle` regression boot confirming zero regression with no PCIe controller registered) |
| Owner needed | no |
| Depends on | nothing (`SYS-43`, `SYS-44`, `SYS-45` merged) |
| Related | SYS-43, SYS-44, SYS-45, SYS-48 |
| Learnings | `kernel`, `boot`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-50` in `xnu/src` (`bsd/dev/nami/core/nami_pcie.{h,c}`, `osfmk/platform/nami/nami_gic_its.{h,c}`, `core/nami_kpi.{h,c}`, `tools/nami-core.exports`) |

## Problem

`SYS-44` and `SYS-45` made NamiOS boot-ready for Exynos/Tensor/MediaTek and added vendor-neutral southbound bus brokers for I²C, SPI, and GPIO (`core/nami_bus.{h,c}`). The largest remaining kernel interconnect gap (deferred in `SYS-44`) is **PCIe + MSI/MSI-X (GICv3 ITS)**:

- Google Tensor / Samsung Exynos use **PCIe** for Broadcom Wi-Fi and Shannon modems.
- MediaTek Dimensity and newer Qualcomm SoCs (SM8250+) use **PCIe** for Wi-Fi (QCA6390/WCN6855/MT792x) and external 5G modems.
- Today there is no `core/` PCIe controller/endpoint broker and no GICv3 ITS (Interrupt Translation Service) LPI allocator, so a PCIe Wi-Fi or modem kext has no vendor-neutral API to enumerate BARs, configure DMA/IOMMU streams, or receive MSI/MSI-X interrupts.

## Goal

Provide a clean, vendor-neutral **PCIe + GICv3 ITS/MSI** layer in `core/` + `osfmk/platform/nami/` following the exact `NAMI_ABI_HEADER` broker pattern of `SYS-45` (`core/nami_bus.h`), verified in QEMU `virt` (which has both PCIe ECAM and GICv3 ITS!) and regression-booted on Pixel 5 with zero PCIe hardware attached.

## Steps

1. **GICv3 ITS & LPI support (`osfmk/platform/nami/` + `core/nami_kpi.{h,c}`):**
   - Parse `arm,gic-v3-its` nodes from FDT (`reg`, `msi-controller`, `#msi-cells`, `msi-map` on PCIe host bridges).
   - Implement clean ITS initialization (device table, collection table, command queue, LPI property/pending tables allocated via `nami_kpi_dma_*` coherent DMA, `GICR_PROPBASER`/`GICR_PENDBASER`, `GICR_CTLR.EnableLPIs`) — cleanly no-op when no ITS node exists (Pixel 5 / SM7250).
   - Expose LPI/MSI allocation & doorbell target address/data helpers via `core/nami_kpi.{h,c}` (and `tools/nami-core.exports`) without breaking `NAMI_KPI_ABI_VERSION = 1`.
2. **Vendor-neutral PCIe broker (`xnu/src/bsd/dev/nami/core/nami_pcie.{h,c}`):**
   - Define versioned `NAMI_ABI_HEADER` controller ops (`struct nami_pcie_rc_ops`: `cfg_read`, `cfg_write`, `link_up`, `set_power_state`, `map_irq`/`alloc_msi`, `dma_map`/`dma_unmap` hook) so SoC root-complex kexts (`QcomPCIe`, `ExynosPCIe`, `MtkPCIe`, or built-in generic ECAM) register into `core/`.
   - Provide standard endpoint APIs for client driver kexts: bus/device/function enumeration, vendor/device ID matching (`nami_pcie_register_driver`), config-space read/write (`8/16/32`), BAR mapping (`nami_kpi_io_map`), bus-master enable, INTx + MSI/MSI-X interrupt attach/detach, and power/reset hooks.
   - Include a small generic `pci-host-ecam-generic` controller backend usable directly on QEMU `virt` (and standard ECAM platforms) to prove the full stack end-to-end.
3. **Host unit tests & QEMU `virt` verification:**
   - Add host C unit tests for PCIe config-space/BAR parsing, driver matching, multi-controller routing, and ITS command-queue ring / LPI ID allocation.
   - Boot the kernel on **QEMU `virt`** (`-machine virt,gic-version=3,its=on`) with a virtual PCIe device (e.g. `virtio-net-pci` or `edu`) and verify ECAM enumeration, BAR read, ITS LPI/MSI delivery, and clean shutdown.
   - Add a standalone `!in_tree` PCIe endpoint smoke kext test against the exported SDK (`zero` SoC kext dependencies).
4. **Pixel 5 regression & audits:**
   - Run `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, and `xnu-diff-audit.py --check`.
   - RAM-boot on Pixel 5 (`pa27 cycle`) confirming clean no-op when no ITS/PCIe controller is present and zero regressions.

## Done when

- **host-only:** Host unit tests, QEMU `virt` (GICv3 ITS + PCIe ECAM + live MSI delivery), standalone `!in_tree` PCIe client kext SDK compile, and all layer/ABI/kext/diff audits pass.
- **verified (userland):** Pixel 5 RAM-boot (`NAMI_NO_DRIVERS=1` + 17 kexts) reaches SpringBoard cleanly with zero panics and zero PCIe/ITS regressions.

## Stop and report if

- GICv3 ITS LPI wiring requires intrusive changes to Apple's `osfmk/arm64/` interrupt dispatch beyond a small hook.
- Any ABI change breaks `NAMI_KPI_ABI_VERSION = 1` compatibility.

## Result log
- 2026-12-28 12:26 SYS-50/antigravity [r27-sys50-1 (54D457B2)]: SYS-50 ready for review/merge on task/SYS-50 (c583cd86). Learnings read: kernel L28-L30, boot L5-L7, build L1/L9/L12/L16-L18/L23-L25. Implemented GICv3 ITS/LPI driver (osfmk/platform/nami/nami_gic_its.{h,c}), additive ITS/MSI KPIs under NAMI_KPI_ABI_VERSION=1 (core/nami_kpi.{h,c}, tools/nami-core.exports), and vendor-neutral PCIe RC/endpoint broker + pci-host-ecam-generic backend (core/nami_pcie.{h,c}), with only +5 lines in Apple stock files (+3 pe_fiq.c, +1 osfmk/conf/files.arm64, +1 bsd/conf/files). Verified host-only: tools/tests/ 103/103 PASS (including test_sys50_pcie_its.py C11/C++20/exported-SDK !in_tree compile + -DNAMI_KPI_ABI_V1_COMPAT=0 on both SDK kext and 4 kernel C units), QEMU virt (gic-version=3,its=on -device edu) live ITS LPI 8192 MSI delivery (NAMI ITS: ready @0x8080000, NAMI PCIE EDU: probe OK id=0x010000ed live=0xedcba987 msi_lpi=8192 msi_db=0x8090040 msi_hits=1 irq_status=0x5a, 0 panics in 4.49s), and all audits PASS (layer-audit, check-nami-abi, build-device-kexts --all-devices --check-sync, xnu-diff-audit, pa27 merge-check SYS-50). Verified (userland) on Pixel 5 RAM-boot r27-sys50-1 (NAMI_NO_DRIVERS=1 + 17/17 drop-in kexts, left running in RAM; undo via reboot to flashed r27-krn22-2): clean ITS/PCIe no-op (nami.board.its_ready=0, nami.board.pcie_devices=0), SpringBoard + backboardd + NamiMetal 90 Hz + USB Ethernet + Wi-Fi en0 active, 0 panics / 0 CRASH.
- 2026-12-28 12:27 coordinator/antigravity [r27-sys50-1 (54D457B2)]: merged: task/SYS-50 (c583cd86) verified (userland) on Pixel 5 r27-sys50-1 (NAMI_NO_DRIVERS=1 + 17/17 kexts, clean ITS/PCIe no-op, SpringBoard/90Hz/USB/Wi-Fi up, 0 panics) + QEMU virt gic-version=3,its=on live LPI 8192 MSI delivery via standalone SDK NamiExtPcieEdu.kext + 103/103 tools/tests + all audits [no new learnings: SYS-50 already recorded GICv3 ITS + PCIe learning 97fe8934]
