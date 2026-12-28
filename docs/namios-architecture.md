# NamiOS architecture

NamiOS runs iOS 27.3 on Android phones with **one boot shim and one kernel for every phone**. Everything specific to a phone is data,
and everything specific to a chip is a driver that can be left out.

It grew out of `ios27-redfin`, the Pixel 5 port, and was renamed in place on 26 December 2026, with its history and attributions
([CREDITS.md](../CREDITS.md)). The iOS 16 port, `ios-redfin`, is a separate project.

## 1. From power-on to Home Screen

```text
Android bootloader ──► shim/            finds RAM and screen in the Linux device tree (FDT), draws the bootfish,
                         │              then hands over: FDT, Apple device tree (ADT), kernel, kexts
                         ▼
                       XNU base kernel  reads /chosen/nami-board (device.toml) and the FDT,
                         │              checks the kexts, runs their entry points
                         ▼
                       drivers          register with core/ and publish the services iOS looks for
                         ▼
                       iOS 27.3         launchd, backboardd, SpringBoard; draws through NamiMetal.bundle
```

## 2. Layers

| Layer | Where | Knows about |
|---|---|---|
| **Core** | `xnu/src/bsd/dev/nami/core/`, `osfmk/platform/nami/`, general `iokit/Kernel/arm/nami/` | iOS and XNU: compatibility with iOS 27, read/write APFS, scheduling, the interfaces drivers plug into. No chip, no phone |
| **SoC drivers** | `bsd/dev/nami/qcom/`, `iokit/Kernel/arm/nami/qcom/` | Blocks of a Qualcomm chip. Tables hold what differs between SoCs |
| **Peripheral drivers** | `bsd/dev/nami/periph/` | One separate chip each: panel, touch, amplifier, haptics, NFC, fingerprint, charger |
| **Device packs** | `devices/<codename>/` | One phone, as data: memory, screen, boot image format, features, kexts |
| **Metal driver** | `metal/` | Adreno 6xx. Asks the kernel what the GPU can do (`nami.gpu.caps`) |

**Where hardware facts come from.** The kernel has no board facts built in. `devices/<codename>/device.toml` is packed into
`/chosen/nami-board` of the Apple device tree and always wins. The live FDT fills every address, interrupt and SMMU stream ID that is
missing there. Drivers ask with `nami_soc_{pa,irq,stream}()` and `nami_fdt_*`. `sysctl nami.board` shows the sources, what is
missing (`nami.board.missing`) and where the two disagree (`nami.board.fdt_diff`). `tools/soc-args.py` applies the same rules on a PC.

**Which SoCs.** The Qualcomm drivers have tables for SM7250, SM7150 and SM8150, and pins and serial clocks can be overridden from
`device.toml`. The core is ready for other vendors: up to 16 CPUs in four clusters, GICv3 and v4, entry at EL2, boot header v4,
detection of pointer authentication, hardware-coherent DMA, and the buffer formats of other GPUs. Only SM7250 has run on a phone. The
rest is checked on a PC and in QEMU.

### 2.1 Who may call whom

The kernel splits into **general code** (`bsd/dev/nami/core/`, `osfmk/platform/nami/`, general `iokit/Kernel/arm/nami/`, and Apple's files) and **hardware drivers** (`bsd/dev/nami/qcom/`, `bsd/dev/nami/periph/`, and `iokit/Kernel/arm/nami/qcom/`).

#### Allowed call directions

| Caller | May call | Must NOT call |
|---|---|---|
| `core/`, `osfmk/platform/nami/`, general `iokit/`, Apple files | `core/`, `osfmk/platform/nami/`, general `iokit/`, XNU | `qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/` |
| `qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/` | `core/`, general `iokit/`, `osfmk/platform/nami/`, exported XNU KPIs (`config/*.exports`), `core/nami_kpi.{h,c}`, and each other | Unexported Apple internals directly (unless allow-listed with `# why` for a measured hot path) |

#### Self-registration sections (no central driver call lists)

- **`NAMI_STARTUP_ENTRY(rank, name, fn)`** (`core/nami_startup.{h,c}`, section `__DATA_CONST,__nami_init`): drivers declare their startup entry with a numeric rank; `nami_startup_run()` invokes all entries in ascending rank order once after root storage init.
- **`NAMI_IOKIT_PUBLISH_ENTRY(name, fn)`** (`core/nami_startup.{h,c}`, section `__DATA_CONST,__nami_iokit_pub`): IOKit hardware drivers register their publish callbacks so general `NamiKeyStore` starts them without naming them.
- **`NAMI_ROOTDEV_ENTRY(name, fn)`** (`core/nami_startup.{h,c}`, section `__DATA_CONST,__nami_rootdev`): storage drivers register root-device resolvers invoked by `IOFindBSDRoot`.
- **`NAMI_FDT_RESOLVER_ENTRY(name, fn)`** (`core/nami_fdt.h`, section `__DATA_CONST,__nami_fdt`): a vendor registers how to read its device tree, before virtual memory is up.

#### How to add an interface between general code and a driver

1. **Shape by caller need, not by driver:** add `bsd/dev/nami/core/nami_<area>.{h,c}` with a small `struct nami_<area>_ops` that starts with `NAMI_ABI_HEADER` (aim for a handful of functions; never expose driver-private structs). Add `bsd/dev/nami/core/nami_<area>.c` to `xnu/src/bsd/conf/files` (`standard`).
2. **Publish once, default safely:** store the ops pointer with release semantics (`os_atomic_store` / `__atomic_store_n(..., __ATOMIC_RELEASE)`) and read with acquire. When no driver is registered, every helper must return a safe "not present" result (`0`, `ENODEV`, or no-op) and never panic.
3. **Hot, panic, and sleep paths:** hot paths (`pcb.c`, `nami_clpc.c`, `NamiSurface{,Coh}.cpp`) must not lock or search — gate behind a plain volatile flag if normally off and do one acquire load of the ops pointer. Panic and sleep hooks (`nami_log`, `nami_sleep`) must not allocate or lock.
4. **Register from the driver:** call `nami_<area>_register(&my_ops)` from the driver's `NAMI_STARTUP_ENTRY` (at a rank earlier than any caller that runs during startup) or from its `IOService::start()`.
5. **XNU KPIs from drivers:** prefer Apple's public kext exports (`xnu/src/config/*.exports`, e.g. `IOSleep`, `crc32`, `IOMallocData`, `ether_frameout`). When no exported twin exists, add a real (non-inline) wrapper function to `core/nami_kpi.{h,c}` with a comment explaining why and export it in `tools/nami-core.exports`.
6. **Verify:** run `python3 tools/layer-audit.py --check`, `python3 tools/check-nami-abi.py --check`, and `python3 tools/build-device-kexts.py --all-devices --check-sync`, and rebuild the kexts you changed.

### 2.2 Drop-in kexts

A base kernel built with `NAMI_NO_DRIVERS=1` contains no driver, no cryptography and no code-signing policy. **18 `.kext` bundles** on Pixel 5 add
them: 2 general ones, 1 pure-data SoC profile (`QcomSM7250Profile`), 7 for Qualcomm logic blocks and 8 for single chips. They are linked onto the kernel when the boot image is packed, so
nothing is loaded from disk at boot and storage and display drivers are there from the start. The kernel checks each kext's ABI number and
maps its code read-only and its data non-executable.

The same sources can also be built into one kernel with all drivers, which is what the audits check.

- List and dependencies: [kexts/README.md](../kexts/README.md). Building and packing:
  [building-and-releasing-kexts.md](building-and-releasing-kexts.md).
- **Upwards,** a driver registers a versioned ops table with `core/`. **Downwards,** a chip driver reaches I²C, SPI, pins and regulators
  through [`core/nami_bus.h`](../xnu/src/bsd/dev/nami/core/nami_bus.h), and the PMIC through
  [`core/nami_pmic.h`](../xnu/src/bsd/dev/nami/core/nami_pmic.h). It calls no Qualcomm function, so the same panel or touch kext
  can work on another vendor's SoC once that has a bus driver. Two exceptions need `QcomSoC`: `NamiFPC` (TrustZone) and
  `NamiPMICQcom` (Qualcomm's own power chip).
- `qcom/` does not call `periph/` directly either. `tools/check-nami-abi.py` and `tools/layer-audit.py` check all of this.

#### Board config vs. Data-profile kext vs. Logic driver kext (`core/nami_profile`)

NamiOS keeps hardware facts cleanly separated across three layers so supporting a new phone, chip generation, or IC does not force editing shared driver code:

| Layer | Where | What belongs here | Examples |
|---|---|---|---|
| **Board config** | `devices/<codename>/device.toml` + live ABL FDT (`/chosen/nami-board`) | Per-phone physical addresses, IRQs, SMMU stream IDs, memory map, panel/battery parameters, boot-args | MMIO bases, GIC INTIDs, GPU/GMU SIDs, `gpu_chip_id` |
| **Data-profile kext** | `kexts/data/<vendor>/<Name>/` via [`core/nami_profile.h`](../xnu/src/bsd/dev/nami/core/nami_profile.h) | Chip-generation and IC-family register/sequence tables shared across boards using that chip (zero driver logic, zero vendor kext dependencies) | `QcomSM7250Profile` (`gpu.a6xx` GMU RSC/PDC/HWCG/CP_PROTECT tables + `pmic.qcom` PM8150/PM7250B/PM8150L SPMI SID map), `QcomSM7150Profile`, `QcomSM8150Profile` |
| **Logic driver kext** | `kexts/soc/<vendor>/` and `kexts/periph/<type>/` | Hardware state machines, queues, IRQ/DMA paths, IOKit services that look up profiles via `nami_profile_find()` and refuse start cleanly when none is loaded | `QcomAdrenoA6xx`, `QcomSoC`, `NamiPMICQcom`, future `QcomCameraVenus` / panel / Exynos / Tensor / MediaTek drivers |

- **Deterministic early ordering:** data-profile kexts register with `NAMI_PROFILE_INIT_ENTRY(name, fn)` (`NAMI_STARTUP_RANK_PROFILE = 1`), which `nami_startup_run_early()` runs at `STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND)` — after post-VM FDT rebase and **before** `InitIOKit()` or any post-root driver probes, in both monolithic and `NAMI_NO_DRIVERS=1` prelinked kext boots regardless of link order in `kexts.toml`.
- **Inspecting loaded profiles:** `sysctl nami.board.profiles` prints every registered `domain/key@v<ABI>:<owner>` entry.
- **Adopting `core/nami_profile` in other subsystems:** any vendor-neutral or vendor-specific logic kext (`QcomCameraVenus` sensor/CSIPHY/PLL/VCM tables under `"cam.sensor"`, DSI panel command tables under `"panel.dsi"`, or Exynos/Tensor/MediaTek GPU/PMIC/clock tables under `"gpu.mali"`, `"pmic.s2mpg"`, etc.) can define a versioned payload struct and call `nami_profile_find()` with zero changes to `core/`.

### 2.3 iOS build profiles

A few features need a function in iOS userland to answer differently (radio type, GNSS, battery health). The kernel does
that in memory, one process at a time. **What** to change is code (`core/nami_abp.c`, through `core/nami_ios_profile.c`);
**where** is data for one iOS build, in [`profiles/`](../profiles/README.md), packed into `/chosen/nami-ios` when the boot
image is made. These patches never take an address from the kernel source, and a build or cache without a profile entry
leaves the feature off (`sysctl nami.board.ios_profile`, klog `NAMI IOS:`).

Still tied to `24C69` in code: the FairPlayIOKit layout (`NamiFPKext.cpp`, `nami_fp_{imports,fixups}.h`) and the struct
sizes of a few user clients.

## 3. Names

| What | Name |
|---|---|
| Kernel configuration | `MACHINE_CONFIG=NAMI`, `kernel.development.nami` |
| Switches | `nami.<sub>.<leaf>`, for example `nami.gpu.caps` |
| IOKit classes | `Nami*`, except where iOS looks for an Apple name (`AppleCLCD`, `IOAcceleratorES`) |
| Driver files | `nami_*.c`, `Nami*.cpp` |
| Metal driver | `NamiMetal.bundle` |
| Phone programs | `namictl`, `namifpcd`, `NamiFPS.dylib`, `NamiHaptics.dylib`, `NamiCamera.dylib` |

Rules for new code are in [AGENTS.md](../AGENTS.md), "NamiOS names and architecture". `python3 tools/agent/nami_names.py NAME` translates an
old name.

Many C symbols, log tags and comments still say `sweet`. They are not an interface and change when someone works on the file. Two old
names **are** an interface: the sysctls `kern.sweet_venus_{on,kernel,hevc,hevc10}` and the class `SweetVenus`. The video plug-ins on the
phone look for them and turn hardware video off without them, so they may only change together with `phone/video/` and `phone/camera/`.

## 4. How it got here

| When (2026) | What |
|---|---|
| 26 December | Dead code removed, `metal/` split out, `nami.*` names, first NamiOS image in the Pixel 5's boot slot, repository renamed (`SYS-10`) |
| 27 December | No board facts in the kernel, live FDT, one-way layers, versioned interfaces, boot without drivers in QEMU (`SYS-11` to `SYS-28`) |
| 27–28 December | Drop-in kexts, release packs, central registry, iOS build profiles, fast kext loop (`SYS-29` to `SYS-39`) |
| 28 December | Device-pack generator, smaller changes to Apple's files, interfaces and boot path for other SoC vendors, bus interface, table-driven pins and clocks (`SYS-41` to `SYS-46`) |
