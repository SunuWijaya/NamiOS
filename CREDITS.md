# Credits and licences

This repository's original code and scripts are under the [MIT License](LICENSE). `xnu/src/` modifies
Apple's XNU and remains under the **Apple Public Source License 2.0 (APSL-2.0)**. Components derived from
other projects keep their own licences as listed below.

Nothing from Apple's iOS, Google's images, or Qualcomm's firmware is included in this repository.

## Upstream & Reference Projects

- **Apple XNU** (Apple Inc., APSL-2.0): `xnu-12377.121.6` from
  <https://github.com/apple-oss-distributions/xnu>.
- **ios-redfin** (DenialOfGravity, <https://github.com/DenialOfGravity/ios-redfin>, MIT / APSL-2.0):
  Pixel 5 SM7250 hardware drivers, shim, tooling, `pa`/`ctx`/`state` agent workflow, `phone/fps/SweetFPS.m`,
  `phone/camera/` (adapted from `phone/audio/{camera_device.c,camera_isp.c,camera_isp.h,redwood_camera.h,inject_media.c}`),
  and the Adreno 620
  `metal/` port (`NativeAdreno` `0x4147` transport, `metal/transport/NativeAdrenoABI.h`,
  modular `metal/plugin/` bundle, A620 `ChipInfo`/fixtures, and stage cache/YCbCr/rotation work).
- **ios-sweet** (dipa-studio, <https://github.com/dipa-studio/ios-sweet>, MIT) and **ios-flame**
  (NWylynko / Yofuness, <https://github.com/NWylynko/ios-flame>, MIT): foundational XNU-on-Qualcomm port,
  shim, `Sweet*` IOKit drivers, and Venus video stack (`phone/video/`, by way of ios-redfin, MIT).
- **HakiOS** (OOSEX GANG, <https://github.com/oosexgang/hakios-xnu-kernel>, MIT / APSL-2.0) and
  **Pixel 4a `sunfish-27`** (lopro104, <https://github.com/lopro104/hakios_kernel_google_sunfish> &
  <https://github.com/lopro104/hakios_device_google_sunfish>, MIT / APSL-2.0): `pacstrip.c`, `fips26.py`,
  in-kernel R/W APFS VFS module (`xnu/src/bsd/miscfs/apfs/`), `xnu/src/bsd/dev/nami/core/nami_exec_inject.c`
  (adapted from `kern.exec_inject` in `hakios-xnu-kernel`, APSL-2.0), `tools/mkapfs.py` (adapted from
  `tools/apfs/mkapfs.py`, MIT), `HakiosMetal` / `graphics/arcturus` (MIT)
  core (`metal/core/`, `metal/include/`), AIR-to-NIR frontend (`metal/compiler/air/`), Mesa ir3/Darwin patches
  (`metal/compiler/*.patch`), iOS 27 Liquid Glass Metal SPI & reflection support
  (`metal/plugin/HMPlugin*.m` → `NamiMetal.bundle`, adapted from `graphics/arcturus/runtime/ArcturusEngineCA.m`, MIT),
  Darwin 26/27 bring-up techniques (`root26-darwin.sh` launchd/plist/`/private/var` skeleton patterns),
  and the APSL-2.0 ObjC runtime shims in `phone/ios27-shims/`:
  - `phone/ios27-shims/sweet_backlight_shim.c` (adapted from `components/brightness/inject_backlight.c`, APSL-2.0)
  - `phone/ios27-shims/sweet_poster_shim.c` (adapted from `components/wallpaper/inject_poster.c`, APSL-2.0)
  - `phone/ios27-shims/sweet_cb_barrier.c` (adapted from `darwin/userland/cb_barrier.c`, APSL-2.0)
  - `phone/ios27-shims/sweet_mad_shim.c` (adapted from `components/apple-id/src/inject_mad.c`, APSL-2.0)
  - `phone/fps/heic_vt.c` (adapted from `darwin/userland/heic_vt.c`, CMPhoto `UseVTDecompression` interposer)
  (Note: no files are copied from `hakios_device_google_sunfish`, which has no root `LICENSE` file.)
- **libdeflate** (Eric Biggers & Google LLC, MIT) and **libzbitmap** (Corellium LLC / Ernesto A. Fernández,
  MIT): decompression libraries bundled inside `xnu/src/bsd/miscfs/apfs/`. libzbitmap is also in `tools/namitool/zbitmap/`.
- **LZFSE** (Apple Inc., <https://github.com/lzfse/lzfse>, BSD-3-Clause): the decoder in `tools/namitool/lzfse/`
  ([text](tools/namitool/lzfse/LICENSE)).
- **The installer programs** in the releases also contain **Python** (PSF licence), the **PyInstaller** bootloader (GPL-2.0-or-later with an
  exception that allows any program to be packed with it) and **certifi**'s list of certificate authorities (Mozilla, MPL-2.0).
- **Project Relish / ios-guacamole** (coreycusick, <https://github.com/project-relish/ProjectRelish> &
  <https://github.com/coreycusick/ios-guacamole>, MIT / APSL-2.0): SM8150 `xnu-12377` + `Sweet*` iOS 27
  bridge design (`tb24`, `spawnattr27`, `pac-emul`, `swap27`, `hid-abi26`, `rename-swap-purgeable`, `cpemul-vfs`,
  `apple80211-scan27`, `passcode`, `cell1`), `tools/launchd-fips-noverify.py`, and `tools/ios27root/` plists.
- **Mesa / Freedreno / Turnip** (MIT): Mesa 25.0.7 NIR / ir3 shader compiler backend and Freedreno layout/ISA
  libraries used by `metal/` for Adreno 620.
- **iauth** (tiann, <https://github.com/tiann/iauth>, GPL-3.0-or-later): standalone on-device Absinthe/NAC
  daemon design and iCloud/Settings/Sign-Out ObjC compatibility hooks adapted into `phone/store/naminacd.mm`
  and `phone/store/sweet_icloud_shim.m`, and Store SAP session and helper code adapted into
  `phone/store/namisapd.mm`. All three files are therefore GPL-3.0-or-later
  ([text](phone/store/LICENSE.GPL-3.0)), not MIT.
- **iOSStore** (WindySha, <https://github.com/WindySha/iOSStore>, MIT): C++20 Apple CDN range-fetch, Mach-O
  loader, and ARM64 emulation support library compiled out-of-git by `phone/store/build-nac-deps.sh` and linked
  into `naminacd`.
- **Unicorn Engine** (<https://github.com/unicorn-engine/unicorn>, GPL-2.0): ARM64 CPU emulator compiled
  out-of-git by `phone/store/build-nac-deps.sh` and linked into `naminacd`.
- **apple-auth** (<https://github.com/apple-auth/apple-auth>, MIT): clean-room C++20 SAP-200 and Store
  KBSYNC library compiled out-of-git by `phone/store/build-sap-deps.sh` and linked into `namisapd`.
- **fairplay-decrypt** (Ethan Arbuckle, <https://github.com/EthanArbuckle/fairplay-decrypt>, GPL-3.0): the
  FairPlay key derivation and page decryption, translated to C in `phone/store/sweetfp.c`. That file,
  `phone/store/sweetfpcd.c` (`namifpcd`, which includes it) and `phone/store/mkfpfixture.py` are therefore
  GPL-3.0 ([text](phone/store/LICENSE.GPL-3.0)), not MIT.
- **MbedTLS** (TrustedFirmware / Mbed TLS, <https://github.com/Mbed-TLS/mbedtls>, Apache-2.0): cryptographic
  library (`libmbedcrypto`, `libmbedx509`) compiled out-of-git by `phone/store/build-sap-deps.sh` and linked
  into `namisapd`.
- **dash** (Herbert Xu / UC Regents, <http://gondor.apana.org.au/~herbert/dash/>, BSD-3-Clause): POSIX shell
  (`dash` 0.5.12) compiled out-of-git for the on-device userland ([text](phone/tools/LICENSE.dash)).
- **Dropbear SSH** (Matt Johnston and contributors, <https://matt.ucc.asn.au/dropbear/dropbear.html>, MIT):
  SSH server/client (`dropbearmulti` 2022.83) compiled out-of-git for the on-device userland
  ([text](phone/tools/LICENSE.dropbear)).
- **Toybox** (Rob Landley, <https://landley.net/toybox/>, 0BSD): POSIX CLI utilities (`toybox` / `toybox-full`
  0.8.11) compiled out-of-git for the on-device userland ([text](phone/tools/LICENSE.toybox)).
