# Porting NamiOS to your phone

One boot shim and one kernel serve every phone. What differs is data: a folder `devices/<codename>/` with a `device.toml` and a
list of kexts. Hardware addresses are read from the Linux device tree (FDT) that your phone's bootloader passes on at boot, so a
port usually starts with no kernel changes at all.

> [!WARNING]
> **Start from RAM with `fastboot boot`, which writes nothing.** Do not overwrite your phone's `boot` partition before a RAM boot is
> stable. **Never** flash `abl`, `xbl`, `tz`, `modem`, `vendor_boot` or other bootloader partitions, and never relock the
> bootloader: that can brick the phone for good.

---

## 1. What to expect

**Only the Pixel 5 has booted NamiOS.** The other packs build and pass all checks on a PC, but nobody has started them on a
phone yet.

| Your phone | What is there | What you add |
|---|---|---|
| **Snapdragon 765G** (SM7250): Pixel 4a 5G `bramble`, Pixel 5a `barbet` | Pack, plus the Pixel 5's drivers for GPU, modem, Wi-Fi, audio and storage | Panel driver (`sofef01`, 60 Hz), STMicro FTM5 touch driver, firmware from your phone; for `barbet` also a TAS2562 amplifier driver |
| **Snapdragon 730G / 855** (SM7150, SM8150): Pixel 4a `sunfish`, Pixel 4 `flame` | Pack, plus table entries for GPU (Adreno 618 / 640, kernel and Metal), IPA 4.2 / 4.1, pins and serial buses | As above; `flame` needs a `nt37280` panel, CS40L25A haptics and CS35L36 amplifiers |
| **Another Snapdragon with Adreno 6xx** (for example SM8250) | Generator for a starter pack, kernel entries for Adreno 618, 619, 620, 640 and 650 | Pin and clock overrides or tables, a Metal `ChipInfo` row, an IPA row, chips on your board |
| **Exynos, Tensor, MediaTek** | Shim and base kernel ready for them: boot header v4, entry at EL2, up to 16 CPUs in 4 clusters, GICv3/v4, ARMv9. **Tested in QEMU only** | Kexts for storage, buses, display, and everything else. There is no Metal driver for Mali or Xclipse, no PCIe, and no driver for their modems |

### Packs in `devices/`

| Pack | Phone | Chip / GPU | Boot header | Screen | Kexts | Status |
|---|---|---|---|---|---:|---|
| [`redfin`](../devices/redfin/) | Pixel 5 | SM7250 / Adreno 620 | v3 | 1080×2340, 90 Hz | 17 | **Reference, verified** |
| [`bramble`](../devices/bramble/) | Pixel 4a 5G | SM7250 / Adreno 620 | v3 | 1080×2340, 60 Hz | 15 | Experimental, never booted |
| [`barbet`](../devices/barbet/) | Pixel 5a | SM7250 / Adreno 620 | v3 | 1080×2400, 60 Hz | 14 | Experimental, never booted |
| [`sunfish`](../devices/sunfish/) | Pixel 4a | SM7150 / Adreno 618 | v2 | 1080×2340, 60 Hz | 14 | Experimental, never booted |
| [`flame`](../devices/flame/) | Pixel 4 | SM8150 / Adreno 640 | v2 | 1080×2280, 90 Hz | 10 | Experimental, never booted |
| [`munch`](../devices/munch/) | POCO F4 / Redmi K40S | SM8250-AC / Adreno 650 | v1 | 1080×2400, 120 Hz | 9 | Experimental: first XNU payload reaches BSD root mount (RAM boot, kernel log captured); rootfs and drivers next |

If your phone has a pack, do step 1 and go on with step 3.

---

## 2. Step by step

You need Linux or WSL2, `adb`, `fastboot`, `dtc`, an unlocked bootloader, and root or a TWRP image for your phone.

### Step 1: read your phone's device tree

Start Android (with root) or TWRP, connect USB, and copy the device tree the bootloader made:

```bash
adb exec-out "su -c 'cat /sys/firmware/fdt'" > /tmp/<codename>.dtb    # Android with root
adb pull /sys/firmware/fdt /tmp/<codename>.dtb                        # TWRP
```

> **This file contains your phone's serial number.** Keep it out of git and do not attach it to an issue.

If your phone already has a pack, compare the two: `./devices/<codename>/pull-soc.sh --check`.

### Step 2: make a pack

```bash
python3 tools/fdt-to-device.py /tmp/<codename>.dtb --codename <codename> --write --check-adt
```

This writes `devices/<codename>/` with four files: `device.toml`, `kexts.toml`, `device.conf` (a status table) and `pull-soc.sh`. It knows
the Snapdragon SDM845, SM7150, SM7250, SM8150, SM8250, SM8350, SM8450 and SM8550. Add `--vendor`, `--model`, `--header-version` or
`--partition-size` where it guesses wrong. For any other chip, start from its output and fill in the rest by hand.

**Check these values yourself.** Mistakes here cause most early failures:

| In `device.toml` | What to check |
|---|---|
| `[memory]` | `high_phys_base`, `high_mem_size` and `panic_log_pa` fit **your** RAM size and stay clear of `/reserved-memory`. Look with `dtc -I dtb -O dts /tmp/<codename>.dtb`. Never copy the Pixel 5's 8 GB values to a 6 GB phone |
| `[device]` | `cpus`, and the fast cores: `amp_first_p`, or for three kinds of core `cpu_clusters = ["E", "E", "E", "E", "M", "M", "M", "P"]` |
| `[display]` | `width`, `height`, `stride`, `refresh_hz`, `panel` |
| `[boot]` | `header_version` (2, 3 or 4) and `partition_size` of your `boot` partition |
| `[soc]` | `fdt_first = true` while you bring the phone up. Then only add addresses that the device tree does not have |
| `[features]` | Off for hardware your phone does not have, for example `touchid = false` |

Values in `device.toml` always win over the live device tree.

On a Snapdragon without built-in pin or clock tables (they exist for SM7250, SM7150 and SM8150), set `tlmm_pin_tiles` and
`geni_clk_override` under `[soc]`. The formats are next to their parsers, `tlmm_parse_override_str()` in `qcom/nami_tlmm.c` and
`geni_try_board_clk_override()` in `qcom/nami_geni.c`.

Then look through `kexts.toml`. Leave out kexts for chips your phone does not have; without a panel kext the
screen keeps running in the mode the bootloader left it in. [kexts/README.md](../kexts/README.md) lists all kexts and their dependencies.

### Step 3: check on the PC

```bash
python3 tools/build-device-kexts.py --all-devices --check-sync
python3 tools/mkadt.py /tmp/<codename>.adt --device <codename> --highmem
./installer/ios27-installer --device <codename> check --bringup
python3 tools/qemu-smoke.py
```

The last one starts the base kernel without any driver in QEMU and takes a few seconds once that kernel is built. To come closer to
your phone, add `--cpus 8`, `--cpu max` (ARMv9) or `--el2` (bootloaders that enter at EL2).

### Step 4: first start, from RAM

`--bringup` makes a small boot image without any Apple or vendor file. It shows the kernel's log on the screen and starts a USB
console. It cannot start iOS.

```bash
./installer/ios27-installer --device <codename> build --bringup --output /tmp/bringup
./installer/ios27-installer --device <codename> flash --mode ram-boot --output /tmp/bringup
```

- With boot header v2 (`sunfish`, `flame`), add `--dtb /tmp/<codename>.dtb` to `build`.
- Add `--kexts DIR` for your drivers. Try the first start without them, then with `QcomSoC` alone.
- The kernel comes from your own build or from a `namios-oss-*.tar.gz` release in the inputs folder.

### Step 5: when it stops

Go to fastboot mode **before the next start**, because each start overwrites the last one's log, and run:

```bash
./installer/ios27-installer --device <codename> report --recovery <your-twrp>.img --screen "what the screen showed"
```

You get one file that says how far the boot came, with private data removed ([details](../installer/README.md#when-a-boot-fails)). If it
finds no log, the shim could not use your phone's storage. Build a shim that never writes and keeps its log on the screen:

```bash
NAMI_DEVICE=<codename> SHIM_CFLAGS="-DSHIM_NO_UFS_WRITE -DSHIM_HOLDLOG" bash shim/build.sh "" /tmp/probe.img
```

### Step 6: bring up the hardware, in this order

| | Part | How to see that it works |
|---:|---|---|
| 1 | Device tree, CPUs, USB network | `sysctl nami.board.source nami.board.missing nami.board.fdt_counts nami.sched.cpu_topology nami.sec.hw_pac` |
| 2 | Kexts | `sysctl nami.board.kexts` lists them |
| 3 | Storage (`core/nami_blkdev.h`) | The root disk appears. `qcom/nami_ufs.c` covers Qualcomm UFS |
| 4 | Display and panel (`core/nami_display.h`, `core/nami_panel.h`) | The bootloader's picture first, then your panel kext for refresh rate, brightness and sleep |
| 5 | Touch and buttons | Touches arrive in iOS |
| 6 | GPU: `qcom/nami_a6xx_catalog.h` in the kernel, `metal/include/hakios-metal/a6xx_compute.hpp` for Metal | The Home Screen draws through Metal |
| 7 | Wi-Fi, Bluetooth, audio, modem (`qcom/nami_ipa.c` has a row per IPA version), haptics, sensors | From the iOS app that uses it |
| 8 | Camera and video | Preview, photo and playback in iOS |

For a chip without a driver, write a kext behind the matching `core/nami_*.h` interface:
[building-and-releasing-kexts.md](building-and-releasing-kexts.md). Write it against `core/nami_bus.h`, and it works on every SoC that
has a bus driver. [tools.md](tools.md) lists the scripts and on-phone programs that help you look inside.

A driver that starts is not the same as a feature that works. Note both separately in `device.conf`.

### Step 7: build the full image

This needs your iOS IPSW and firmware from your phone ([list](../installer/README.md#what-you-need-to-bring)):

```bash
./installer/ios27-installer --device <codename> check --inputs ~/namios-inputs
./installer/ios27-installer --device <codename> build --inputs ~/namios-inputs --output ~/namios-out
```

Test it with `flash --mode ram-boot` before you install anything.

### Step 8: send it upstream

Open a pull request as soon as the pack builds, even if little works. An experimental pack helps the next person, and it stays in
step with the kernel.

- Keep phone facts in `devices/<codename>/`. No `#ifdef` for a phone in `core/`, `shim/` or `installer/`.
- Put chip support where others can use it: a kext in `kexts/`, a row in a table.
- Set `status = "experimental"` and say honestly what was tested and how.
- Never commit device trees, firmware or Apple files.

[CONTRIBUTING.md](../CONTRIBUTING.md) has the full checklist, also for work done with AI agents.

---

## Optional: your own bootfish

Phones without their own fish get the wave-blue one. To add yours, put an entry in `nami_bootfish_catalog[]` in
[`nami_bootfish_art.h`](../xnu/src/bsd/dev/nami/core/nami_bootfish_art.h) (no pointer fields: the shim cannot relocate them), set
`fish = "<id>"` under `[boot]`, and draw all frames on the PC:

```bash
mkdir -p /tmp/bf && cc -O2 -Wall -Wextra -o /tmp/bf-test tools/tests/bootfish-render.c && /tmp/bf-test /tmp/bf
```
