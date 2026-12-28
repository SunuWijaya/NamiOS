<div align="center">

<img src="docs/assets/logo.svg" alt="NamiOS" width="440">

<h3>Native iOS 27.3 on Android phones: one generic kernel, and every driver a drop-in kext</h3>

[Status](#status) · [Install](#install-it) · [Port it to your phone](#port-it-to-your-phone) · [Drivers as kexts](#drivers-are-kexts) · [Build](#build-from-source) · [How it works](#how-it-works) · [All docs](docs/README.md) · [Contributing](CONTRIBUTING.md)

<img src="docs/assets/hero.webp" alt="NamiOS running native iOS 27.3: App Library, Home Screen and Control Centre" width="900">

</div>

**NamiOS runs iOS 27.3 (`24C69`) directly on the phone's hardware,** without an emulator or virtual machine. It is built from Apple's
open-source XNU kernel, drivers for Qualcomm Snapdragon chips, and a Metal driver for Adreno GPUs.

**It is kext-based.** The kernel is generic: the same for every phone, and without any drivers. Each driver is a separate **kext** (kernel extension, a
`.kext` file) that you can add, swap or leave out without rebuilding the kernel. A phone is a list of kexts plus a small data file, and the
rest of the hardware is read at boot from the phone's own device tree. [How the kexts work](#drivers-are-kexts) ·
[Write and build one](docs/building-and-releasing-kexts.md)

The reference phone is the **Google Pixel 5** (`redfin`), which uses 17 kexts.

> [!WARNING]
> Work in progress, not a daily driver. There are no ready-made images: you build one from your own iOS and phone files. Writing to the
> wrong partition can destroy the phone or erase your data.

<div align="center">
<img src="docs/assets/gallery.webp" alt="NamiOS running Settings, Clock and Touch ID settings" width="900">
</div>

## Status

As of 28 December 2026, on the Pixel 5. Details per part: [docs/devices/redfin.md](docs/devices/redfin.md). Current work:
[tasks/INDEX.md](tasks/INDEX.md).

### Works

| | |
|---|---|
| **Start and storage** | Starts from the boot slot or from RAM, uses all 8 cores, read/write APFS, keeps the clock across restarts |
| **System and apps** | Lock Screen, Home Screen, Control Centre, widgets, Settings, Safari, Photos, Maps, Notes, Clock, Calendar |
| **Display and touch** | 90 Hz, touch, brightness slider, Auto-Brightness |
| **Graphics** | Metal on the Adreno 620, Liquid Glass, 3D wallpapers |
| **Wi-Fi** | WPA2 networks, reconnects after a restart |
| **Cellular** | SIM with PIN, VoLTE and 3G calls, SMS, MMS, LTE data |
| **Touch ID** | Enrolling, unlocking, passcode |
| **Sound and haptics** | Stereo speakers, microphone, system haptics, Bluetooth music |
| **Sensors, torch, location** | Motion, compass, pressure, proximity and light sensors, torch, satellite and Wi-Fi positioning |
| **Video** | H.264 and HEVC in hardware, both playing and recording, video in Safari, HDR |
| **Apple Account and App Store** | Signing in and out, iCloud menu, iCloud Photos, installing and running App Store apps |
| **Power** | Charging, battery level, auto-lock, system sleep |

### Partly works

| | Works | Missing |
|---|---|---|
| **Camera** | Preview, photos and 1080p video with sound from all three cameras. Since 28 December pictures go through the image hardware: about 25 fps for the main camera, with less than half the CPU load | A hands-on check of picture quality, smoothness and heat ([SYS-40](tasks/SYS-40.md)); photos still use the slower path |
| **Bluetooth** | Pairing, music | Calls, ringtone and Bluetooth LE accessories are not checked ([SYS-07](tasks/SYS-07.md)) |
| **NFC** | The chip answers | Reading tags in iOS ([SYS-06](tasks/SYS-06.md)) |
| **Charging** | Up to 10 W over USB | Fast and wireless charging ([PWR-26](tasks/PWR-26.md)) |

### Next

- An installed phone that restarts without a computer ([INS-03](tasks/INS-03.md), [KRN-22](tasks/KRN-22.md))
- Longer standby: fewer wake-ups from Wi-Fi ([PWR-03](tasks/PWR-03.md))
- Faster 4x MSAA and more of Metal 3 and 4 ([GPU-52](tasks/GPU-52.md), [GPU-54](tasks/GPU-54.md), [GPU-55](tasks/GPU-55.md))
- Release build of the kernel, without development checks ([KRN-20](tasks/KRN-20.md))
- HDR video under controls ([DSP-23](tasks/DSP-23.md)), Wi-Fi calling ([TEL-07](tasks/TEL-07.md)), IPv6 and dual SIM ([TEL-09](tasks/TEL-09.md))

### Other phones

| Phone | State |
|---|---|
| **POCO F4 / Redmi K40S (`munch`)** | Experimental RAM-only bring-up started 28 December 2026 on SM8250-AC / Snapdragon 870 / Adreno 650. The device pack selects 9 existing generic/Qcom kexts; the first XNU payload boots to the BSD root mount (kernel log captured, `vtimer_intid` live-FDT fix) with UFS root device working. Rootfs (32 GiB DSU plan), L11R display, FT3658U touch, Adreno 650 Metal, audio, Wi-Fi/BT, modem, sensors and camera remain to be brought up: [`devices/munch/README.md`](devices/munch/README.md) |
| Pixel 4a 5G, Pixel 5a, Pixel 4a, Pixel 4 | A device pack that builds. **Nobody has started one yet**, and their panel and touch drivers are missing |
| Other Snapdragon phones | `tools/fdt-to-device.py` makes a starter pack from the phone's device tree |
| Exynos, Tensor, MediaTek | The shim and kernel are prepared and tested in QEMU. No drivers, no Metal |

## Install it

You need a Pixel 5 with an unlocked bootloader, Linux or WSL2 with 55 GiB free, the iOS 27.3 IPSW for the iPhone 11 Pro, and the
Pixel 5's stock firmware.

```bash
git clone https://github.com/DenialOfGravity/NamiOS && cd NamiOS
./installer/ios27-installer ui        # web page; or "guide" for the command line
```

Put `namios-oss-*.tar.gz` and `namios-kexts-redfin-*.tar.gz` from the same [release](https://github.com/DenialOfGravity/NamiOS/releases) in the
inputs folder, so you do not have to compile anything. Try the result from RAM before you install it. Releases are made now and then, so the newest
one can lack things listed above.

Full guide: **[installer/README.md](installer/README.md)**. If it does not start, `ios27-installer report` collects the logs with private data removed.

## Port it to your phone

```bash
python3 tools/fdt-to-device.py phone.dtb --codename <codename> --write --check-adt        # make a pack from the phone's device tree
./installer/ios27-installer --device <codename> build --bringup --output out              # small test image, no Apple files needed
./installer/ios27-installer --device <codename> flash --mode ram-boot --output out        # start it from RAM
```

Full guide: **[docs/porting-to-your-device.md](docs/porting-to-your-device.md)**. Please send packs and drivers here instead of keeping a fork. They
then keep working with every later kernel: [CONTRIBUTING.md](CONTRIBUTING.md).

## Drivers are kexts

The base kernel contains no drivers. The Pixel 5 adds **17 kexts**, which are linked onto the kernel when the boot image is packed:

| Kexts | For | Reuse |
|---|---|---|
| 2 general | Cryptography, code signing checks | Every phone |
| 7 `Qcom*` | Blocks of the Snapdragon chip | Phones with a related Snapdragon |
| 8 `Nami*` | Single chips on the board, such as panel, touch, amplifier or charger | Any phone with that chip |

- **A new driver** needs a source file, a `kext.toml` and a line in the phone's `kexts.toml`. After a change, rebuilding one kext takes seconds.
- **Drivers do not depend on the phone.** Panel, touch and audio chips reach their bus through a common interface, not through Qualcomm code.
- **Mismatches are caught.** Every interface has a version, and a kext that does not fit is refused.
- **No kernel build needed.** The kext SDK has the headers and tools to compile and check a kext. Releases after `v27.3-alpha3` will include it.

Full guide: **[docs/building-and-releasing-kexts.md](docs/building-and-releasing-kexts.md)**. List of kexts: [kexts/README.md](kexts/README.md).

## Build from source

```bash
bash tools/agent/localbuild/setup.sh all                                                  # toolchain, once
NAMI_NO_DRIVERS=1 LB_SUFFIX=-nodrivers tools/agent/localbuild/build.sh xnu main           # base kernel
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts               # kexts
python3 tools/qemu-smoke.py                                                               # start the base kernel in QEMU
```

Full guide, with the packages and Apple SDKs you need first: **[tools/agent/localbuild/README.md](tools/agent/localbuild/README.md)**.

## How it works

1. **Boot shim** ([`shim/`](shim)). Android's bootloader starts it in place of Linux. It finds memory and screen in the device tree, shows a small
   swimming fish, and starts the kernel.
2. **Kernel** ([`xnu/src/`](xnu/README.md)). Apple's `xnu-12377.121.6` with our additions in separate files; 107 of Apple's files have small
   changes. It supplies the services that iOS 27.3 expects from an iPhone.
3. **Kexts** ([`kexts/`](kexts/README.md)). The phone's drivers, already linked onto the kernel in the boot image. The kernel checks each one's
   version, then starts them in order.
4. **Pointer authentication** ([`tools/pacstrip/`](tools/pacstrip)). iOS programs use instructions that the Pixel 5's processor lacks. They are rewritten
   once, when the image is built.
5. **Metal** ([`metal/`](metal/README.md)). `NamiMetal.bundle` translates Apple's compiled shaders for Adreno GPUs with Mesa's compiler. It began as a
   fork of HakiOS.

More: [docs/namios-architecture.md](docs/namios-architecture.md) and [docs/ios27-bringup.md](docs/ios27-bringup.md).

## What is where

| Path | Contents |
|---|---|
| [`xnu/`](xnu/README.md) | Kernel source and drivers |
| [`kexts/`](kexts/README.md) | Which drivers make up which kext |
| [`devices/`](devices) | One folder of data per phone |
| [`shim/`](shim) | Boot shim |
| [`metal/`](metal/README.md) | Metal driver |
| [`phone/`](phone) | Programs and libraries that run on the phone |
| [`profiles/`](profiles/README.md) | Data for one iOS build |
| [`installer/`](installer/README.md) | Builds and installs an image from your files |
| [`tools/`](docs/tools.md) | Build, check and diagnostic tools |
| [`docs/`](docs/README.md) | Guides, and [what we learned](docs/learnings/INDEX.md) about iOS and the hardware |
| [`tasks/`](tasks/INDEX.md), [`state/`](state/README.md) | Open work, and what the maintainer's phone should hold |

## What is not in this repo

No Apple files (IPSWs, shared caches, kernelcaches, CoreFP assets), no OEM/Qualcomm firmware, and no device data.
You must supply your own iOS 27.3 IPSW and firmware pulled from your own device.

## Credits and licence

Built on [ios-redfin](https://github.com/DenialOfGravity/ios-redfin), plus work from HakiOS, ios-sweet, Project Relish
and others — see [CREDITS.md](CREDITS.md).

Original code is [MIT](LICENSE). `xnu/src/` remains under APSL-2.0, and third-party components keep their own licences.

<sub>Not affiliated with Apple, Google or Qualcomm. iOS, iPhone, Liquid Glass and Touch ID are trademarks of Apple Inc.
Pixel is a trademark of Google LLC.</sub>
