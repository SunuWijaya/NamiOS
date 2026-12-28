# Kext registry

Every drop-in NamiOS `.kext` is defined here **once**, sorted by SoC family or chip type and never by phone. A phone picks the
kexts it needs by name in a short `devices/<codename>/kexts.toml`.

How to write, build, pack and release kexts: [docs/building-and-releasing-kexts.md](../docs/building-and-releasing-kexts.md).

Kexts that other people build and host are listed in [community/](community/README.md) and on the project website.

## The kexts

18 kexts are `verified` on the Pixel 5 (`redfin`) (17 logic drivers + `QcomSM7250Profile`). `NamiCoreCrypto`, `NamiAMFI` and `QcomSoC` have also run in QEMU. `QcomSM8250Profile` (SM8250 Adreno 650) and `NamiPanelL11R` (Xiaomi L11R OLED) are experimental in-tree kexts for `munch`. Two out-of-tree data-profile kexts (`QcomSM7150Profile`, `QcomSM8150Profile`) carry experimental sibling Snapdragon tables.

| Kext | What it drives | Needs |
|---|---|---|
| **`base/`: any phone** | | |
| `NamiCoreCrypto` | AES, SHA, HMAC and random numbers for the kernel (BearSSL) | – |
| `NamiAMFI` | Code-signing, sandbox and entitlement policies | – |
| **`data/qcom/`: pure-data SoC hardware profiles (`core/nami_profile`)** | | |
| `QcomSM7250Profile` | SM7250 Adreno 620 (`gpu.a6xx`) & PM8150/PM7250B/PM8150L (`pmic.qcom`) tables | – |
| `QcomSM8250Profile` | SM8250 Adreno 650 (`gpu.a6xx`) tables (experimental, `munch`; unverified on silicon) | – |
| `QcomSM7150Profile` | SM7150 Adreno 618 (`gpu.a6xx`) & PM6150/PM6150L (`pmic.qcom`) tables (`!in_tree`, experimental) | – |
| `QcomSM8150Profile` | SM8150 Adreno 640 (`gpu.a6xx`) & PM8150/PM8150B/PM8150L (`pmic.qcom`) tables (`!in_tree`, experimental) | – |
| **`soc/qcom/`: Qualcomm Snapdragon** | | |
| `QcomSoC` | The foundation: power, clocks, pins, I²C/SPI, UFS, USB, CPU frequency, thermal, TrustZone, SMMU | – |
| `QcomAdrenoA6xx` | Adreno 6xx GPU | `QcomSoC`, `QcomDisplayMDSS` |
| `QcomDisplayMDSS` | Display controller and scaler | `QcomSoC`, `QcomAdrenoA6xx` |
| `QcomAudioADSP` | Audio DSP, microphone, motion sensors, call audio | `QcomSoC`, `QcomModemIPA` |
| `QcomModemIPA` | Modem, mobile data, GNSS | `QcomSoC`, `QcomAudioADSP` |
| `QcomWCN399x` | Wi-Fi and Bluetooth | `QcomSoC`, `QcomModemIPA` |
| `QcomCameraVenus` | Camera and hardware video | `QcomSoC` |
| **`periph/`: separate chips on the board** | | |
| `NamiPanelS6E3HC2` | Samsung 90 Hz OLED panel | – |
| `NamiPanelL11R` | Xiaomi L11R 60/120 Hz OLED panel (`munch`; experimental) | – |
| `NamiTouchSecTS` | Samsung touchscreen | – |
| `NamiAmpCS35L41` | Cirrus speaker amplifiers | – |
| `NamiHapticDRV2624` | TI haptics driver | – |
| `NamiNFCST54J` | ST NFC controller | – |
| `NamiRT5514` | Realtek microphone DSP | – |
| `NamiFPC` | FPC fingerprint sensor | `QcomSoC` (its TrustZone calls) |
| `NamiPMICQcom` | Qualcomm charger, buttons, torch | `QcomSoC` |

A dash means that the kext needs only the base kernel. Two pairs need each other (GPU and display, audio and modem), so always
pack both. Chips with a dash reach their bus through `core/nami_bus.h`, so they are not tied to Qualcomm. Leaving out or swapping a
`periph/` kext does not affect the others.

## Which phone uses which

| Phone | Kexts | Status |
|---|---:|---|
| Pixel 5 (`redfin`) | 18 | verified |
| Pixel 4a 5G (`bramble`) | 16 | experimental, never booted |
| Pixel 5a (`barbet`) | 15 | experimental, never booted |
| Pixel 4a (`sunfish`) | 15 | experimental, never booted |
| Pixel 4 (`flame`) | 11 | experimental, never booted |

The other phones have a different panel (`sofef01` or `nt37280`) and STMicro FTM5 touch. **Neither has a kext yet**, which makes
them good first contributions. Each `kexts.toml` says what it leaves out and why.

## `kext.toml`

```toml
[kext]
name = "NamiPanelMyIC"            # unique, and the same as the folder's name
version = "1.0.0"                 # this kext's own version
kpi_abi_version = 1               # NAMI_KPI_ABI_VERSION in core/nami_kpi.h
category = "periph/panel"         # base | soc/<vendor> | periph/<type>
status = "experimental"           # experimental | verified
verified_on = []                  # phones (or "qemu-virt") it has run on
in_tree = false                   # true if the sources are in xnu/src/
generic = false                   # true only if it needs no particular hardware
depends = []                      # other kexts that must be in the same pack
description = "One-line summary"
include_dirs = []                 # optional
extra_cflags = []                 # optional
sources = [
  "src/nami_panel_myic.c",
]
```

Paths in `sources` and `include_dirs` are looked up in the kext's own folder first, then from the root of the repository.

**Version numbers:** raise `PATCH` for a fix, `MINOR` for a new chip ID, device-tree binding or capability, and `MAJOR` when
something that other kexts or packs rely on changes. `kpi_abi_version` is separate: it changes only when the base kernel's
interface does.

## Check and build

```bash
python3 tools/build-device-kexts.py --all-devices --check-sync                        # names, paths, dependencies; no compiler
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts           # build a phone's kexts
python3 tools/build-device-kexts.py --device redfin --out dist/redfin-kexts --only NamiPanelS6E3HC2
```

## What a pull request touches

- **A new chip:** `kexts/periph/<type>/<Name>/`, its sources, and the `kexts.toml` of phones that have the chip.
- **A new phone:** `devices/<codename>/` only.
