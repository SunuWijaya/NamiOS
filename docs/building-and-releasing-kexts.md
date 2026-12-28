# Building, creating and releasing kexts

NamiOS splits its kernel in two: a generic base kernel that knows no hardware, and **drop-in `.kext` bundles** (18 on Pixel 5:
2 base, 1 pure-data SoC profile, 7 Qualcomm logic blocks, 8 board peripherals) that hold the drivers and chip data. A kext is compiled
on its own, then linked onto the base kernel when the boot image is packed, so adding or fixing a driver or chip table does not need a
new kernel build.

| You want to | Read |
|---|---|
| Write a driver for a chip NamiOS does not support yet | [1. Rules](#1-rules-every-driver-follows), [2. Interfaces](#2-pick-an-interface), [3. A new kext](#3-write-a-new-kext) |
| Rebuild or change one of the existing kexts | [4. Build kexts](#4-build-kexts), [5. The fast loop](#5-the-fast-loop-for-kext-only-changes) |
| Put kexts into a boot image without compiling anything | [6. Pack an image](#6-pack-kexts-into-a-boot-image) |
| Publish a kext or a full release | [7. Release](#7-release) |
| Work out why a kext does not load | [8. Pitfalls](#8-pitfalls) |

All kexts are defined once in [`kexts/`](../kexts/README.md), which also lists what depends on what. Layers and naming:
[namios-architecture.md](namios-architecture.md).

---

## 1. Rules every driver follows

They apply to `xnu/src/bsd/dev/nami/{qcom,periph}/`, `xnu/src/iokit/Kernel/arm/nami/qcom/` and every standalone kext.

1. **Calls go one way.** A driver may call `core/`. General code never calls a driver by name: the driver registers itself
   (`NAMI_STARTUP_ENTRY`, `NAMI_IOKIT_PUBLISH_ENTRY`, `NAMI_FDT_RESOLVER_ENTRY`, `NAMI_ROOTDEV_ENTRY`, or an ops table).
   `qcom/` never calls `periph/` directly either. Checked by [`tools/layer-audit.py`](../tools/layer-audit.py).
2. **Every ops table is versioned.** Its struct starts with `NAMI_ABI_HEADER`
   ([`core/nami_abi.h`](../xnu/src/bsd/dev/nami/core/nami_abi.h)), the driver fills it with `NAMI_OPS_INIT(VERSION, type)`, and
   the registration function returns an error on a mismatch. Checked by
   [`tools/check-nami-abi.py`](../tools/check-nami-abi.py).
3. **Only functions kexts may use.** Take what Apple exports (`xnu/src/config/*.exports`; `BSDKernel`, `IOKit`, `Libkern` and
   `Mach` before `Private` and `Unsupported`). For anything else there is
   [`core/nami_kpi.h`](../xnu/src/bsd/dev/nami/core/nami_kpi.h). A new `core/` function that kexts call also needs a line in
   [`tools/nami-core.exports`](../tools/nami-core.exports).
4. **No board facts in code.** Addresses, interrupts and SMMU stream IDs come from `nami_soc_{pa,irq,stream}()` or the live
   Linux device tree (`core/nami_fdt.h`). Register offsets inside a block may stay in the driver.
5. **Missing hardware is normal.** Log one line and do not start. Never panic.
6. **Apple's files stay as they are.** Driver logic lives in our own files.

### Kernel functions for drivers on any SoC

`core/nami_kpi.h` has one vendor-neutral function per job:

| Job | Function |
|---|---|
| Cache maintenance | `nami_kpi_dcache_op(addr, len, flags)`; skips the work for hardware-coherent DMA (`NAMI_DCACHE_DMA_COHERENT`) |
| Map registers or reserved memory | `nami_kpi_io_map(phys_addr, size, flags)`, `nami_kpi_io_unmap()` |
| Secure monitor calls | `nami_kpi_smccc_call(a0..a7, flags, &res)`; the Qualcomm retry loop is in `qcom/nami_qcom_scm.c`, not here |
| Interrupts | `nami_kpi_irq_{attach,detach,set_mask,set_affinity}` |
| Pin memory for DMA | `nami_kpi_dma_{pin_user,pin_phys,pin_surface,alloc_kbuf,get_segment,unpin}` |

From Apple's own exports, use `vnode_getattr()`/`vnode_setattr()`, `cpu_broadcast_xcall()`, `kmem_alloc_external()` and
`flush_dcache*`. Display, GPU, video and camera drivers share buffers through `nami_surface_*`
([`core/nami_surface.h`](../xnu/src/bsd/dev/nami/core/nami_surface.h)), which describes linear, UBWC, AFBC, AFRC, DCC and
NVIDIA block layouts.

**Do not use anything under `#if NAMI_KPI_ABI_V1_COMPAT`.** Those are old wrappers, kept so that already built v1 kexts still
load. The audits fail if a driver in this repository imports one.

---

## 2. Pick an interface

Headers are in `xnu/src/bsd/dev/nami/core/`. Unless noted, the examples are next to it in `qcom/` and `periph/`.

| Subsystem | Header | Example driver |
|---|---|---|
| **I²C, SPI, GPIO and regulators** | `nami_bus.h` | `qcom/nami_geni.c`, `qcom/nami_tlmm.c`, `qcom/nami_rpmh.c` |
| PMIC registers, real-time clock, watchdog, restart | `nami_pmic.h`, `nami_rtc.h`, `nami_wdt.h`, `nami_reboot.h` | `qcom/nami_spmi.c`, `qcom/nami_qcom_platform.c` |
| CPU frequency, performance counters, sleep | `nami_cpufreq.h`, `nami_pmu.h`, `nami_sleep.h` | `qcom/nami_qcom_cpufreq.c`, `qcom/nami_qcom_pmu.c`, `qcom/nami_rpmh.c` |
| Storage and the root disk | `nami_blkdev.h` | `qcom/nami_ufs.c` |
| Display controller | `nami_display.h` | `iokit/Kernel/arm/nami/qcom/NamiFramebuffer.cpp` |
| Display panel | `nami_panel.h` | `periph/nami_panel_s6e3hc2.c` |
| GPU | `nami_gpu.h` | `qcom/nami_qcom_gpu.c`, `qcom/nami_a6xx.c` |
| Camera | `nami_camera.h` | `qcom/nami_cam.c`, `qcom/nami_icp.c`, `qcom/nami_ife.c` |
| Hardware video | `nami_video.h` | `qcom/nami_venus.c` |
| Wi-Fi, Bluetooth | `nami_wlan.h`, `nami_bt.h` | `qcom/nami_wlan.c`, `qcom/nami_bt.c` |
| Cellular | `nami_baseband.h` | `qcom/nami_mpss.c`, `qcom/nami_ipa.c` |
| Audio, amplifiers | `nami_audio.h` | `qcom/nami_adsp.c`, `periph/nami_cs35l41.c` |
| Haptics | `nami_haptic.h` | `periph/nami_periph_haptic.c` |
| Battery and charging | `nami_battery.h` | `periph/nami_charger.c` |
| NFC, fingerprint, motion sensors | `nami_nfc.h`, `nami_touchid.h`, `nami_sensors.h` | `periph/nami_periph_nfc.c`, `periph/nami_fpc.c`, `qcom/nami_qcom_sensors.c` |
| Reading a vendor's device tree | `nami_fdt.h` | `qcom/nami_qcom_fdt.c` |
| Hardware data-profile registry | `nami_profile.h` | `qcom/nami_qcom_sm7250_profile.c`, `kexts/data/qcom/QcomSM7150Profile` |

A driver for a chip on a bus talks to `nami_bus.h`, not to a Qualcomm function. It then works on any SoC whose kext provides
that bus. The panel, touch, amplifier, haptics, NFC and microphone-DSP kexts already do this and depend on no other kext.

---

## 3. Write a new kext

### 3.1 The code

This is a complete panel driver that compiles and links. It accepts only its own panel, and registers through a versioned table:

```c
#include <stdbool.h>
#include <stdint.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_abi.h"
#include "nami_display.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_panel.h"
#include "nami_startup.h"

NAMI_KEXT_META("NamiPanelMyPanel", "1.0.0");

static bool
mypanel_probe(const struct nami_panel_probe_info *info)
{
	return info->board_panel != NULL && strcmp(info->board_panel, "mypanel") == 0;
}

static bool
mypanel_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	/* send the panel's DCS brightness command through dsi */
	(void)dsi;
	(void)level;
	return true;
}

static const struct nami_panel_ops mypanel_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name           = "mypanel",
	.compatible     = "vendor,mypanel",
	.probe          = mypanel_probe,
	.set_brightness = mypanel_set_brightness,
	/* blank, unblank, set_refresh_hz, get_modes, get_backlight_caps, ... */
};

static void
mypanel_init(void)
{
	int rc = nami_panel_register_ops(&mypanel_ops);
	if (rc != 0) {
		printf("NAMI PANEL: mypanel not registered (%d)\n", rc);
	}
}
NAMI_STARTUP_ENTRY(20, "mypanel", mypanel_init);
```

- `NAMI_KEXT_META` is required, once per kext. The kernel compares its ABI number with its own before it runs any of the code.
- The first argument of `NAMI_STARTUP_ENTRY` is the rank: lower runs earlier. Register before whoever uses the interface runs
  (buses are 5 and 6, the GPU is 40).
- Leave out callbacks you do not have. The core treats an empty one as "not supported".
- Name source files uniquely across `core/`, `qcom/` and `periph/`: the kernel build puts all object files of a component in
  one folder.

[`tools/tests/sample_kext/nami_sample_kext.c`](../tools/tests/sample_kext/nami_sample_kext.c) shows every kind of entry point.

### 3.1.1 Pure-data profile kexts (`core/nami_profile`)

Keep **board config** (`devices/<codename>/device.toml`: physical addresses, IRQs, stream IDs), **data-profile kexts**
(`kexts/data/<vendor>/`: SoC-generation and IC-family register/sequence tables), and **logic driver kexts** (`kexts/soc/`,
`kexts/periph/`: state machines and IOKit services) separate.

A data-profile kext needs **zero** vendor kext dependencies (`depends = []`), compiles cleanly against the standalone
`nami-kext-sdk` with `-DNAMI_KPI_ABI_V1_COMPAT=0`, and registers via `NAMI_PROFILE_INIT_ENTRY` so it always runs at
`STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND)` before `InitIOKit()` or any driver probe:

```c
#include "nami_abi.h"
#include "nami_kext.h"
#include "nami_profile.h"

NAMI_KEXT_META("NamiMySensorProfile", "1.0.0");

static const struct my_sensor_profile g_sensor_tbl = { /* ... */ };

static const struct nami_profile_desc g_sensor_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = "cam.sensor",
	.key              = "vendor,sensor-x1",   /* exact, "prefix*", or "*" */
	.owner            = "NamiMySensorProfile",
	.priority         = NAMI_PROFILE_PRIO_BOARD, /* overrides NAMI_PROFILE_PRIO_SOC */
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = 1u,
	.reserved         = 0u,
	.data             = &g_sensor_tbl,
	.data_size        = sizeof(g_sensor_tbl),
};

static void my_sensor_profile_init(void) {
	(void)nami_profile_register(&g_sensor_desc);
}
NAMI_PROFILE_INIT_ENTRY("my-sensor-profile", my_sensor_profile_init);
```

Logic drivers look up their profile with `nami_profile_find(domain, key, expected_abi, sizeof(struct ...))` (exact match beats
longest prefix wildcard beats `"*"`, higher priority wins) and log one clear line + refuse start cleanly if `NULL`. On a
running phone, `sysctl nami.board.profiles` lists every registered `domain/key@vABI:owner`. Complete standalone example:
[`tools/tests/sample_kext/nami_sample_profile_kext.c`](../tools/tests/sample_kext/nami_sample_profile_kext.c). Future
`QcomCameraVenus` sensor/CSIPHY/VCM tables, DSI panel init sequences, and Exynos/Tensor/MediaTek GPU/PMIC tables follow the
exact same pattern without changing `core/`.

### 3.2 Compile and check it

You need the toolchain from [`tools/agent/localbuild/`](../tools/agent/localbuild/README.md) (its patched clang and Apple's
linker) and XNU's kernel headers. The headers come from either of these:

- **one kernel build** in this repository, which installs them, or
- **the kext SDK**, `nami-kext-sdk-*.tar.gz` from a release, without any kernel build. Run the commands below in the unpacked
  folder. It gives the same `.kext`, byte for byte. In a repository, name it with `--sdk DIR`.

> The SDK in `v27.3-alpha3` and older lacks XNU's headers and cannot compile a kext. Use a newer one, or make one from a repository
> that has built a kernel: `python3 tools/mk-nami-kext.py --export-sdk DIR`.
>
> The SDK leaves out Apple's `corecrypto` headers, which must not be passed on. A kext that uses `libkern/crypto/*` or
> `sys/cprotect.h` needs the kernel build.

```bash
python3 tools/mk-nami-kext.py -o out/NamiPanelMyPanel.kext nami_panel_mypanel.c
python3 tools/nami-kext-link.py inspect out/NamiPanelMyPanel.kext       # what it defines and imports

BASE=~/redfin27-build/work/xnu-nodrivers/dst/System/Library/Kernels/kernel.development.nami
python3 tools/nami-kext-link.py check --kernel $BASE out/NamiPanelMyPanel.kext
python3 tools/qemu-smoke.py --kext out/NamiPanelMyPanel.kext            # still boots with it in
```

`check` fails if the kext imports a function that the base kernel does not export. QEMU has no panel, so that boot proves only
that the kext loads and copes with missing hardware. If your kext uses another kext's functions, name that kext with `--dep-kext`.

### 3.3 Register it

Add `kexts/periph/panel/NamiPanelMyPanel/kext.toml` ([format](../kexts/README.md#kexttoml)) and the kext's name to each
`devices/<codename>/kexts.toml` that has the part. Then:

```bash
python3 tools/build-device-kexts.py --all-devices --check-sync
```

Sources can live beside `kext.toml` in `src/`, or in `xnu/src/`. A source in `xnu/src/` must also be listed in
`xnu/src/{bsd,iokit}/conf/files*` with `optional config_nami_drivers`, so that the all-in-one kernel contains it as well.
`--check-sync` fails if the two lists differ.

### 3.4 Before you send it

```bash
python3 tools/check-nami-abi.py --check
python3 tools/layer-audit.py --check --source-only    # without --source-only after a full kernel build
python3 tools/xnu-diff-audit.py --check
python3 tools/tests/test_nami_kext.py
python3 tools/qemu-smoke.py
```

---

## 4. Build kexts

Kexts link against a base kernel without drivers. Build that once (`REF` is a branch or commit; only committed code is built):

```bash
NAMI_NO_DRIVERS=1 LB_SUFFIX=-nodrivers tools/agent/localbuild/build.sh xnu REF
```

`LB_SUFFIX` keeps the result apart from a full build of the same commit. Then build a phone's kexts:

```bash
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts              # all 17
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts --only NamiTouchSecTS   # one, in 1-3 s
python3 tools/build-device-kexts.py --device sunfish --out dist/sunfish-kexts            # another phone
```

Each run links the result against the base kernel as a test and writes `kexts-manifest.json`, with the checksum, commit and
sources of every kext. `--only` takes a comma-separated list and leaves the other kexts in the folder alone. A useful minimum
for the first picture on a Pixel 5 is `QcomSoC,QcomAdrenoA6xx,QcomDisplayMDSS,NamiPanelS6E3HC2`.

The headers come from the last driverless build. Pass `--xnu-build-dir DIR` or `--kernel FILE` to use another one.

---

## 5. The fast loop for kext-only changes

If a branch changes only kext sources, there is no need to rebuild the kernel between tries:

1. Edit and **commit**. Kexts built from uncommitted files are marked `dirty`, and the merge check refuses them.
2. Rebuild that kext into the same folder: `build-device-kexts.py --device redfin --out DIR --only NAME`.
3. Pack it onto the driverless kernel you already have ([section 6](#6-pack-kexts-into-a-boot-image)) and boot it from RAM.
4. Audit the kexts themselves: `python3 tools/layer-audit.py --check --kexts DIR --base main`.

This holds only while the base kernel stays the same. A change in `core/`, in general `iokit/`, in Apple's files or in any
header under `xnu/src/` (also `qcom/*.h`) counts as a base-kernel change and needs a new driverless build.

On the maintainer's machine the same steps are `pa27 kexts --only NAME`, `MKIMAGE_KEXTS=DIR pa27 mkimage ...` and
`pa27 merge-check <ID>`.

---

## 6. Pack kexts into a boot image

```text
 base kernel (no drivers)  +  *.kext  +  device tree from devices/<codename>/
                  └──────────────┬──────────────┘
              tools/mkpayload.py checks ABI and imports, links
                                 ▼
                   boot.img: shim + kernel + kexts
```

**With the installer** (nothing to compile; takes a folder, a `.tar.gz`, or a `.zip`):

```bash
./installer/ios27-installer build --inputs ~/namios-inputs --kexts ./namios-kexts-redfin-v27.3.tar.gz --output ~/namios-out
```

`--kext FILE` adds a single kext and can be repeated. In the installer's window, add the files on its page.
To change the kexts of a boot image you already have, use the window's **Kexts** page: it links the kexts you choose to the kernel in that
image and saves a new one, which it can start from RAM or write to the phone. For a new phone, `build --bringup --kexts DIR` makes a boot image without any Apple or vendor file.

**By hand:**

```bash
python3 tools/mkadt.py device.adt --device redfin --highmem
python3 tools/mkpayload.py kernel.development.nami device.adt payload.bin \
    --kext-dir dist/redfin-kexts --cmdline "debug=0x8 serial=3 -v keepsyms=1"
NAMI_DEVICE=redfin bash shim/build.sh payload.bin boot.img
```

`shim/build.sh` needs AOSP's `mkbootimg` and `avbtool` (set `MKBOOTIMG` and `AVBTOOL` if they are not in your `PATH`).

**At boot** the kernel ([`core/nami_kext.c`](../xnu/src/bsd/dev/nami/core/nami_kext.c)) checks the CRC of the kext list and each
kext's ABI number, makes code read-only and data non-executable, and then runs the entry points: device-tree resolvers, C++
constructors, IOKit classes, root disks, startup entries by rank. A rejected kext never becomes executable. On the phone,
`sysctl nami.board.kexts` lists what was loaded.

---

## 7. Release

**Version numbers**

| Number | Meaning | Raise it when |
|---|---|---|
| `NAMI_KPI_ABI_VERSION`, now `1` | Contract between the base kernel and all kexts | `core/nami_kpi` or the kext list format changes incompatibly |
| `*_OPS_ABI_VERSION` | Contract of one ops table | that table changes incompatibly |
| `version` in `kext.toml` | One kext's own version, `MAJOR.MINOR.PATCH` | that kext changes |

**A full release pack:** the driverless kernel, shim, SDK, kexts, Metal driver, open-source phone tools, licence texts, manifest
and checksums. It uploads nothing.

```bash
python3 tools/mk-release.py --out dist/release-v27.3 --tag v27.3 --device redfin --build-kexts
```

Commit first. The pack takes the newest builds whose sources are the same as in your commit. If a part has no such build, packing
stops and names the command that makes it. The SDK takes XNU's headers from your last kernel build.

**One archive** for the installer: `./installer/ios27-installer pack-oss --generic-kernel KERNEL --kexts-dir DIR
--include-kext-sdk --output dist/namios-oss.tar.gz`.

**Publishing your own kext or pack**

- [ ] State the `NAMI_KPI_ABI_VERSION` and the NamiOS release or commit you built against.
- [ ] Include no Apple files, firmware or device dumps. Say which files users pull from their own phone.
- [ ] Say how each part was tested: `host-only`, `verified (driver)`, `verified (userland)` or `human-verified`, and on which phone.
- [ ] Keep addresses in `devices/<codename>/device.toml`, not in the code.
- [ ] Pass the checks in [3.4](#34-before-you-send-it).
- [ ] To show it on the project website, add an entry: [kexts/community/README.md](../kexts/community/README.md).
- [ ] Send reusable drivers upstream, so that other phones get them too: [CONTRIBUTING.md](../CONTRIBUTING.md).

### Planned 1-step `NAMI_KPI_ABI_VERSION = 2` cutover checklist

`NAMI_KPI_ABI_VERSION` intentionally remains `1u` while v1 kext compatibility is preserved. Every in-tree driver already compiles cleanly with `-DNAMI_KPI_ABI_V1_COMPAT=0` and imports `0` deprecated v1 symbols (enforced on every push/PR by [`tools/tests/test_sys52_sdk_v2_guard.py`](../tools/tests/test_sys52_sdk_v2_guard.py)). When the maintainer chooses to execute the intentional breaking v2 cutover, complete these steps in a single commit (zero driver source edits required):

- [ ] Remove the `#if NAMI_KPI_ABI_V1_COMPAT` blocks in `xnu/src/bsd/dev/nami/core/nami_kpi.{h,c}`, `xnu/src/osfmk/arm64/nami_gic_spi.h`, `xnu/src/osfmk/platform/nami/nami_gic_spi.c`, and `xnu/src/iokit/Kernel/arm/nami/NamiVideoMMU.cpp`.
- [ ] Delete everything below `# --- DEPRECATED v1 compat` in [`tools/nami-core.exports`](../tools/nami-core.exports).
- [ ] Bump `#define NAMI_KPI_ABI_VERSION 2u` in [`xnu/src/bsd/dev/nami/core/nami_kpi.h`](../xnu/src/bsd/dev/nami/core/nami_kpi.h) and `kpi_abi_version = 2` in every `kexts/**/kext.toml` and `devices/*/kexts.toml` (plus update the expected ABI version in `tools/tests/test_nami_kext.py` and `tools/tests/test_sys52_sdk_v2_guard.py`).
- [ ] Rebuild the `NAMI_NO_DRIVERS=1` base kernel, full-driver kernel, and all device `.kext` bundles (`pa27 kexts --device redfin`), then verify `check-nami-abi.py --check`, `layer-audit.py --check`, `test_nami_kext.py`, `test_sys52_sdk_v2_guard.py`, and a Pixel 5 RAM-boot before tagging a release with `tools/mk-release.py`.

---

## 8. Pitfalls

| What you see | Why |
|---|---|
| A kext compiles against headers you did not expect | All worktrees share `~/redfin27-build/work/xnu-nodrivers`. Its headers are from whichever commit was built there last. Rebuild the driverless kernel from your branch |
| `--xnu-build-dir` finds no headers | It wants the build slot itself (`.../xnu-nodrivers`), not the `build/` folder inside |
| The kext links, but the full kernel build reports a duplicate sysctl | A sysctl defined both in `core/` and in a kext is not seen when linking the kext. Only the full build finds it |
| Debug "poke" commands do nothing | Kexts are built without `CONFIG_NAMI_BRINGUP_DEBUG` |
| Changing a `config/MASTER` file has no effect | Build once with `XNU_CLEAN=1` |
| The kernel log says the ABI does not match | Kext and base kernel come from different releases. Take both from the same one |
