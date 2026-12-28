<div align="center">

<img src="docs/assets/logo.svg" alt="NamiOS" width="440">

<h3>NamiOS — Generic, Kext-Based Native iOS 27.3 for Qualcomm Snapdragon</h3>

[Status](#status) · [Modular & kext design](#modular--kext-design) · [Porting to your device](#porting-to-your-device) · [Building & releasing kexts](#building-creating-and-releasing-kexts) · [Contributing](CONTRIBUTING.md) · [How it works](#how-it-works) · [Architecture](docs/namios-architecture.md) · [Tasks](tasks/INDEX.md) · [Layout](#layout)

<img src="docs/assets/hero.webp" alt="NamiOS running native iOS 27.3: App Library, Home Screen and Control Centre" width="900">

</div>

**NamiOS** is a **generic, kext-based** native port of iOS 27.3 (`24C69`) targeting **Qualcomm Snapdragon** (and
extensible to other ARM64 devices). It boots a single **board-agnostic ARM64 boot shim and device-agnostic XNU base
kernel** (`MACHINE_CONFIG=NAMI`, zero hardcoded board facts, proven booting with `0/52` hardware drivers on QEMU `virt`)
— discovering SoC hardware from the bootloader's live Linux FDT and declarative device packs
(`devices/<codename>/device.toml`) across strictly layered, versioned **`core/` ← `qcom/` / `periph/` kext
interconnects** and a standalone Adreno Metal driver (`NamiMetal.bundle`).

| | |
|---|---|
| **Target architecture** | Generic ARM64 / Qualcomm Snapdragon (Adreno A6xx, Hexagon ADSP, WCN399x, MPSS/IPA, UFS); current verified reference: Pixel 5 (`redfin` / SM7250); bring-up in progress: POCO F4 / Redmi K40S (`munch` / SM8250-AC) |
| **Kext architecture** | One-way `core/` ← `qcom/` / `periph/` layering (`call: 0, kpi: 0, qcom→periph: 0`), Apple kext-exported KPIs + `core/nami_kpi`, `36/36` versioned `NAMI_ABI_HEADER` ops tables, **17 modular drop-in `.kext` bundles** (2 generic `NamiCoreCrypto`/`NamiAMFI`, 7 `Qcom*` IP blocks, 8 optional `Nami*` peripheral ICs) prelinked onto a zero-driver `NAMI_NO_DRIVERS=1` base kernel (`SYS-29`/`SYS-31`/`SYS-33`/`SYS-34`) |
| **iOS build** | iOS 27.3 (`24C69`), declarative iOS persona & ADT hardware overrides (`devices/<codename>/device.toml` → `tools/mkadt.py`) |
| **Kernel** | Generic XNU `xnu-12377.121.6` + NamiOS (`MACHINE_CONFIG=NAMI`, `0` Apple `crypto` diffs, live FDT + `/chosen/nami-board`, `nami.*` sysctls, `Nami*` IOKit) |
| **GPU** | **NamiMetal** (`metal/` → `NamiMetal.bundle`, standalone Adreno Metal driver on Mesa 25.0.7) + Adreno A618/A620/A635/A640 catalog & dynamic `NamiGPUCaps` handshake |
| **Releases** | Zero-proprietary OSS prereleases on [GitHub Releases](https://github.com/DenialOfGravity/NamiOS/releases) (`namios-oss-*.tar.gz`, `namios-kexts-*.tar.gz`, `nami-kext-sdk-*.tar.gz`, `SHA256SUMS`) |

> [!WARNING]
> Work in progress, not a daily driver. No prebuilt images are provided; flashing the wrong partition can brick your
> device or wipe your data.

<div align="center">
<img src="docs/assets/gallery.webp" alt="NamiOS running Settings, Clock and Touch ID settings" width="900">
</div>

## Status

As of 28 December 2026 (verified on the `redfin` / SM7250 reference hardware). Live work and priorities live in
[tasks/INDEX.md](tasks/INDEX.md) and [docs/devices/redfin.md](docs/devices/redfin.md).

### Bring-up: POCO F4 / Redmi K40S (`munch`)

Experimental, RAM-only bring-up started 28 December 2026 on SM8250-AC / Snapdragon 870 / Adreno 650.

| Area | Status |
|---|---|
| **Device pack** | [`devices/munch/`](devices/munch/README.md) is an experimental FDT-first pack selecting 9 existing generic/Qcom kexts |
| **Boot path** | Boot header v1/gzip packaging and appended-DTB handoff added to the generic shim (host-tested); first `fastboot boot` probe was accepted by ABL, shim/FDT log not yet captured — not yet `verified (driver)` |
| **Kernel / iOS** | XNU/iOS not booted on munch yet; UFS/DSU rootfs (32 GiB DSU plan), L11R display, FT3658U touch, Adreno 650 Metal, audio, Wi-Fi/BT, modem, sensors and camera remain to be brought up |

### Working

| Subsystem | Details |
|---|---|
| **Boot & storage** | Boots from the device's boot slot (and RAM-boot via `fastboot`), multi-cluster AMP/SMP, R/W APFS rootfs (`core/nami_blkdev` + UFS), USB Ethernet |
| **UI & system apps** | Lock Screen, Home Screen, Control Centre, widgets, Settings, Safari, Photos, Maps, Notes, Clock, Calendar |
| **Display & touch** | 90 Hz OLED scanout (`core/nami_display` + pluggable `core/nami_panel`), touchscreen, brightness slider, Auto-Brightness |
| **Graphics** | Hardware-accelerated Metal on Adreno A6xx (`NamiMetal.bundle`), Liquid Glass, 3D wallpapers |
| **Wi-Fi** | WPA2 networks (`core/nami_wlan` + WCN399x) with automatic reconnect after reboot |
| **Cellular** | Physical SIM + PIN unlock, VoLTE and 3G voice calls, SMS, MMS, LTE mobile data (`core/nami_baseband` + MPSS/IPA) |
| **Touch ID** | Fingerprint sensor enrollment/unlock and passcode (`core/nami_touchid`) |
| **Audio & haptics** | Stereo speakers, microphone, system haptics (`core/nami_audio`, `core/nami_haptic`) |
| **Sensors & flashlight** | Accelerometer, gyroscope, compass, barometer, proximity, ALS, Control Centre torch |
| **Location** | Hardware GNSS/GPS (GPS, Galileo, GLONASS, BeiDou) and Wi-Fi positioning |
| **Power** | Charging, battery fuel gauge, auto-lock, CPU idle and Qualcomm AOSS system sleep |
| **HEIC images** | Single-tile and multi-tile (`>512 px`) HEIC decoding via software VideoToolbox and `AppleM2ScalerCSCDriver` |

### Partial

| Subsystem | Working | Missing / broken |
|---|---|---|
| **Apple Account & App Store** | Apple Account in Settings (with device list), App Store sign-in, search, downloading/installing apps (`STDRDL` redownloads and free `STDQ` Get), and running downloaded App Store apps via `sapd` + exec-time shim (no modified Apple binaries on disk) | iCloud sync/menus (requires FairPlay Absinthe/SEP) |
| **Bluetooth** | Pairing and A2DP audio playback | Audio was glitchy in the last hands-on test |
| **Camera** | Torch; preview, photos (HEIC) and 1080p video with sound from the back (0.5x, 1x, 2x) and front cameras in test builds | Faster preview (now 10-19 fps, processor-rendered) through the hardware image path; heat while filming; hands-on check ([SYS-04](tasks/SYS-04.md)) |
| **Hardware video** | H.264 and HEVC (8/10-bit) decoding and H.264/HEVC encoding through VideoToolbox, video in Safari, in test builds; source in `phone/video` | Hands-on check ([SYS-04](tasks/SYS-04.md)) |
| **NFC** | ST54J controller probes and initializes over I2C | `nfcd` / CoreNFC tag reading in iOS ([SYS-06](tasks/SYS-06.md)) |

### Open work

- **Camera frame rate (hardware NV12 path) and the hands-on check of camera and video** ([SYS-04](tasks/SYS-04.md))
- **NFC userland (`nfcd` / CoreNFC)** ([SYS-06](tasks/SYS-06.md))
- **Bluetooth A2DP glitch fixes & HFP/BLE polish** ([SYS-07](tasks/SYS-07.md))
- **Wi-Fi calling** ([TEL-07](tasks/TEL-07.md)) and **cellular IPv6 / Dual-SIM** ([TEL-09](tasks/TEL-09.md))
- **Standby battery life** — cutting Wi-Fi wakeups during AOSS sleep ([PWR-03](tasks/PWR-03.md), [PWR-24](tasks/PWR-24.md))
- **GPU stability, 4x MSAA, and Metal 3/4 gaps** ([GPU-47](tasks/GPU-47.md)–[GPU-55](tasks/GPU-55.md))
- **CoreAnimation frame pacing** with hardware presentation timestamps ([DSP-18](tasks/DSP-18.md))

## Modular & kext design

NamiOS is built around a **generic ARM64/Qualcomm base kernel and a kext-ready driver architecture** so one generic boot
shim, one generic XNU kernel binary, and pluggable hardware drivers can target many Snapdragon devices without forking
XNU or hardcoding per-phone constants (`SYS-11`–`SYS-30`):

- **Device-agnostic kernel & declarative board packs (`SYS-11`, `SYS-18`, `SYS-21`):** The default `--generic` build
  compiles **zero** board-specific hardware facts into the kernel (`tools/gen-board.py` emits only the generic key schema
  in `nami_board_gen.h`). SoC addresses, GIC INTIDs, SMMU stream IDs, 1/2/3-tier CPU topology (`core/nami_cpu_topo`),
  runtime `ID_AA64ISAR1_EL1` PAC detection, declarative iOS persona & ADT hardware overrides (`devices/<codename>/device.toml`
  → `tools/mkadt.py`), and GPU → Metal capability negotiation (`NamiGPUCaps` / `nami.gpu.caps`) are all resolved at boot.
- **Boot-time live Linux FDT discovery (`SYS-13`, `SYS-19`):** The generic boot shim hands the Android bootloader's live
  Linux FDT (`NAMIFDT`) to XNU alongside the Apple Device Tree (ADT). Vendor-neutral `core/nami_fdt` parses standard
  FDT properties while Qualcomm-specific resolvers (`qcom/nami_qcom_fdt.c`) self-register via `__DATA_CONST,__nami_fdt`
  (zero Qualcomm strings in `core/`), discovering SoC MMIO/IRQs/SMMU streams/OPPs directly from the device's own FDT.
- **Kext-based one-way layering, KPI hygiene & versioned ABIs (`SYS-12`, `SYS-23`, `SYS-29`, `SYS-31`, `SYS-33`, `SYS-34`):**
  Kernel code is split into `core/` (generic Darwin/iOS compat, ranked `__nami_init` startup, `nami_log`, `nami_fdt`,
  ops registries), `qcom/` (reusable Qualcomm IP blocks), and `periph/` (discrete board ICs). Calls go strictly one way
  (`qcom/`/`periph/` → `core/`, **`call: 0`, `kpi: 0`, `qcom -> periph: 0`** enforced by
  [`tools/layer-audit.py`](tools/layer-audit.py)). All **36/36** `core/nami_*.h` ops/registration structs embed
  `NAMI_ABI_HEADER` (`abi_version` + `struct_size`, plus `nami_kpi_abi_version()`), verified by
  [`tools/check-nami-abi.py`](tools/check-nami-abi.py). Even BearSSL/PRNG (`NamiCoreCrypto.kext`, erasing all 6 Apple
  `crypto` file diffs to `0`) and AMFI (`NamiAMFI.kext`) load as generic drop-in kexts alongside 7 `Qcom*` IP-block
  kexts and 8 independently optional `Nami*` peripheral-IC kexts.
- **Pluggable subsystem interconnects & reusable Qualcomm driver families (`SYS-14`–`SYS-17`, `SYS-20`, `SYS-22`, `SYS-25`–`SYS-27`):**
  Vendor-neutral core boundaries decouple iOS services from hardware backends — block storage (`core/nami_blkdev`),
  display scanout modifiers & OLED panel/DPU ops (`core/nami_display`, `core/nami_panel`), camera (`core/nami_camera`),
  hardware video codecs (`core/nami_video`), Wi-Fi (`core/nami_wlan`), Bluetooth (`core/nami_bt`), and baseband
  (`core/nami_baseband`) — paired with runtime-catalog / FDT-bound Qualcomm drivers (`rpmh`, SPMI v5/v7, `nami_geni`,
  `nami_tlmm`, `tsens`, `cpufreq`, Adreno A6xx `qcom/nami_a6xx_catalog.h`, DWC3 USB, version-keyed IPA/MPSS, WCN399x
  Wi-Fi/BT, ADSP audio, and 9 peripheral ICs/PMICs).
- **Board-agnostic ARM64 boot shim & per-device bootfish (`SYS-28`):** One compiled `shim/out/Image` binary (zero
  `R_AARCH64_ABS64` relocations) discovers RAM, `simple-framebuffer` / `cont_splash_region`, and optional Qualcomm
  peripherals from live FDT with `cntfrq_el0` timing. A shared bootfish catalog
  ([`nami_bootfish_art.h`](xnu/src/bsd/dev/nami/core/nami_bootfish_art.h)) drives both the shim splash and XNU's
  swimming animation scaled to any resolution — with per-model species and the default wave-blue NamiOS fish on
  unrecognized devices.
- **Proven zero-driver ARM64 boot on QEMU (`SYS-24`):** [`tools/qemu-smoke.py`](tools/qemu-smoke.py) boots a real
  `NAMI_NO_DRIVERS=1` (`0/52` hardware drivers) kernel + generic shim on `qemu-system-aarch64 -M virt,gic-version=3`
  through SMP `CPU_ON`, `IOKit`, `AMFI`, `APFS`, and BSD root-wait in ~2.2 s with **0 panics**.
- **Clean XNU rebaseability & untouched iOS userland:** Changes to Apple's kernel files are kept to minimal hooks
  audited by [`tools/xnu-diff-audit.py`](tools/xnu-diff-audit.py) against `xnu-12377.121.6-base`, while stock iOS
  userland binaries stay unmodified on disk.

## Porting to your device

NamiOS ships with declarative device packs under [`devices/`](devices/) (reference `redfin` plus
FDT-first experimental starters for `bramble`, `barbet`, `sunfish`, `flame`, and `munch`). Any unrecognized ARM64 device automatically gets live FDT
discovery and the default wave-blue NamiOS bootfish.

1. Pull your device's live Linux FDT (`/sys/firmware/fdt`) with `./devices/<codename>/pull-soc.sh --emit-toml`
   (or `python3 -I tools/soc-args.py <dtb> --emit-toml`).
2. Create `devices/<codename>/device.toml` (`[device]`, `[memory]`, `[display]`, `[ios]`, `[boot]`, `[soc]` with
   `fdt_first = true`), and optionally add a custom fish species to
   [`nami_bootfish_art.h`](xnu/src/bsd/dev/nami/core/nami_bootfish_art.h).
3. Verify generic kernel health on QEMU (`python3 tools/qemu-smoke.py`), then pack a RAM-only `fastboot boot` image
   with `NAMI_DEVICE=<codename> bash shim/build.sh ...` or `NAMI_DEVICE=<codename> ./installer/ios27-installer ...`.

Full guide: **[docs/porting-to-your-device.md](docs/porting-to-your-device.md)**. Ready to share your device pack or
driver upstream (human or AI-assisted)? Follow **[CONTRIBUTING.md](CONTRIBUTING.md)** so your port stays generic and
never diverges in a dead-end fork.

## Building, creating, and releasing kexts

Every NamiOS hardware driver sits behind a versioned `core/nami_*.h` ops table (`NAMI_ABI_HEADER`, `36/36` checked by
[`tools/check-nami-abi.py`](tools/check-nami-abi.py)), sticks to Apple kext-exported KPIs + `core/nami_kpi`
(`call: 0, kpi: 0` checked by [`tools/layer-audit.py`](tools/layer-audit.py)), and degrades gracefully if its hardware is
absent.

- **Standalone kext compilation & central registry (`kexts/`, `tools/mk-nami-kext.py`, `tools/build-device-kexts.py`):**
  every drop-in kext is defined once under [`kexts/`](kexts/README.md) (`base/`, `soc/qcom/`, `periph/*/`) and selected
  by name in thin per-device `devices/<codename>/kexts.toml` manifests (`SYS-38`), then compiled into standard ARM64
  relocatable Mach-O `.kext` binaries (`ld64 -kext`, C + C++ `OSMetaClass`) with `NAMI_KEXT_META`, `NAMI_OPS_INIT`, and
  `NAMI_STARTUP_ENTRY`.
- **17-kext drop-in prelinker, OSS releases & installer pipeline (`SYS-29`, `SYS-31`, `SYS-33`, `SYS-34`):** prelink
  and bundle standalone `.kext` files or `namios-kexts-*.tar.gz` release archives onto a zero-driver `NAMI_NO_DRIVERS=1`
  base kernel via `tools/nami-kext-link.py` / `tools/mkpayload.py --kext` — or directly inside
  [`installer/`](installer/README.md) (`--kexts DIR_OR_TARBALL` CLI & Web UI drag-and-drop) using prebuilt open-source
  packs from [GitHub Releases](https://github.com/DenialOfGravity/NamiOS/releases) (`tools/mk-release.py`) plus your own
  Apple IPSW and device firmware, with zero XNU compilation and zero boot-time overhead (verified live on Pixel 5 with
  all 17 drop-in kexts: `NamiCoreCrypto`, `NamiAMFI`, 7 `Qcom*` IP blocks, and 8 optional `Nami*` peripheral ICs).

Full guide & ABI/release checklist: **[docs/building-and-releasing-kexts.md](docs/building-and-releasing-kexts.md)**.

## How it works

- **Boot shim (`shim/`):** Board-agnostic ARM64 loader run by Android's bootloader in place of a Linux kernel; discovers
  hardware from live FDT, renders the device's bootfish splash, and hands ABL's live FDT (`NAMIFDT`), the Apple Device
  Tree (ADT), `boot_args.Video`, and shim log to XNU. Development builds boot from RAM so the flashed boot slot stays as
  a fallback.
- **Kernel (`xnu/src/`):** Generic Apple XNU (`MACHINE_CONFIG=NAMI`) organized into `bsd/dev/nami/{core,qcom,periph}/`,
  `osfmk/platform/nami/`, and `iokit/Kernel/arm/nami/`, configured at boot from live FDT + `/chosen/nami-board`
  (`devices/<codename>/device.toml`) with a structured top-level `nami.*` sysctl tree. Diff against stock Apple source
  via `git diff xnu-12377.121.6-base -- xnu/src/`.
- **PAC handling (`tools/`):** Runtime `ID_AA64ISAR1_EL1` detection (`nami.sec.hw_pac`) distinguishes ARMv8.3+ PAC chips
  from non-PAC Snapdragon CPUs (Cortex-A76/A55), where `pacstrip` rewrites `arm64e` PAC instructions to `arm64` ahead of
  time and updates code signatures/HMACs.
- **Metal (`metal/`):** Standalone Adreno Metal driver (`NamiMetal.bundle`, forked from HakiOS, MIT) translating Apple
  AIR shaders to Adreno `ir3` through Mesa 25.0.7.

More technical detail is in [docs/namios-architecture.md](docs/namios-architecture.md) and
[docs/ios27-bringup.md](docs/ios27-bringup.md).

## Layout

| Path | Contents |
|---|---|
| [`xnu/`](xnu/README.md) | Generic XNU kernel source (`MACHINE_CONFIG=NAMI`) and strictly layered `nami/{core,qcom,periph}` kext-ready drivers |
| [`shim/`](shim) | Board-agnostic FDT-driven ARM64 boot shim, live FDT hand-off, and per-device bootfish splash |
| [`metal/`](metal/README.md) | Standalone Adreno Metal driver (`NamiMetal.bundle`: `core/`, `plugin/`, `compiler/`, `transport/`, `tests/`, `bench/`) |
| [`phone/`](phone) | Audio HAL, Bluetooth, `NamiHaptics.dylib`, `NamiFPS.dylib`, `namictl`, `namifpcd`, iOS 27 shims, on-device tools |
| [`kexts/`](kexts/README.md) | Central drop-in kext registry (`base/`, `soc/qcom/`, `periph/*/`) with canonical `kext.toml` definitions (`SYS-38`) |
| [`devices/`](devices) | Declarative device packs (`device.toml` + thin `kexts.toml` for `redfin`, `bramble`, `barbet`, `sunfish`, `flame`, `munch`) |
| [`installer/`](installer/README.md) | Device-pack-driven local installer (Web UI + CLI) to package TWRP-flashable ZIPs from your own IPSW/firmware |
| [`tools/`](tools) | `mk-nami-kext.py`, `build-device-kexts.py`, `nami-kext-link.py`, `mk-release.py`, `gen-board.py`, `layer-audit.py`, `check-nami-abi.py`, `qemu-smoke.py`, `xnu-diff-audit.py`, `soc-args.py`, `pacstrip`, `pa27` |
| [`state/`](state/README.md) | Tracked device manifest |
| [`tasks/`](tasks/INDEX.md) | Active tasks (`tasks/`) and archived completed tasks (`tasks/archive/`) |
| [`docs/`](docs/README.md) | [Architecture](docs/namios-architecture.md), [Porting guide](docs/porting-to-your-device.md), [Kext guide](docs/building-and-releasing-kexts.md), [learnings](docs/learnings/INDEX.md) |

## What is not in this repo

No Apple files (IPSWs, shared caches, kernelcaches, CoreFP assets), no OEM/Qualcomm firmware, and no device data.
You must supply your own iOS 27.3 IPSW and firmware pulled from your own device.

## Credits and licence

Built on [ios-redfin](https://github.com/DenialOfGravity/ios-redfin), plus work from HakiOS, ios-sweet, Project Relish
and others — see [CREDITS.md](CREDITS.md).

Original code is [MIT](LICENSE). `xnu/src/` remains under APSL-2.0, and third-party components keep their own licences.

<sub>Not affiliated with Apple, Google or Qualcomm. iOS, iPhone, Liquid Glass and Touch ID are trademarks of Apple Inc.
Pixel is a trademark of Google LLC.</sub>
