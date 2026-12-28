# Porting NamiOS to Your Device

NamiOS is built so **one board-agnostic ARM64 boot shim** (`shim/out/Image`) and **one device-agnostic XNU kernel**
(`MACHINE_CONFIG=NAMI`) can boot across ARM64 Android devices using live Linux FDT discovery and a declarative
`devices/<codename>/device.toml` pack — without forking XNU or hardcoding per-phone addresses.

> [!WARNING]
> **Always start with RAM-only `fastboot boot`.** Never overwrite your phone's `boot` slot before a RAM-booted image is
> stable, and **never** flash `abl`, `xbl`, `tz`, `modem`, `vendor_boot`, or bootloader partitions.

---

## 1. What works out of the box vs. what a port needs

| Porting Tier | Example Devices | Works Immediately | What You Add / Verify |
|---|---|---|---|
| **Tier 1 — Same SoC (SM7250 / `lito`)** | Pixel 4a 5G (`bramble`), Pixel 5a 5G (`barbet`) | Generic shim, generic kernel, FDT discovery, Adreno 620 (`NamiMetal` + kernel), IPA 4.7, WCN399x Wi-Fi/BT, ADSP, UFS | Live `/sys/firmware/fdt` check, 6 GB `[memory]` layout, 60 Hz panel DCS driver (`periph/nami_panel_*.c`), battery profile, device firmware |
| **Tier 2 — Sibling Snapdragon A6xx** | Pixel 4a (`sunfish`, SM7150/A618), Pixel 4 (`flame`, SM8150/A640), SM8250 phones | Generic shim, generic kernel, FDT discovery (122+ SoC keys), `nami_a6xx_catalog.h` structural entries, DWC3 USB, WCN399x/ADSP | Boot header v1–v4 params (v1: gzip kernel + appended `SHIM_DTB`), `NamiMetal` `ChipInfo` row in `metal/include/hakios-metal/a6xx_compute.hpp`, IPA SRAM row in `qcom/sweet_ipa.c`, panel driver, camera sensors |
| **Tier 3 — Other ARM64 SoCs** | Exynos, MediaTek, Tensor, QEMU `virt` | Generic shim (`simple-framebuffer` + `cntfrq_el0` + PSCI), `NAMI_NO_DRIVERS=1` base kernel (proven booting to BSD root-wait in ~2.2 s on QEMU `virt`) | Vendor FDT resolver (`__DATA_CONST,__nami_fdt`) + pluggable drivers behind `core/nami_*.h` (storage, display/panel, GPU, touch, connectivity) — see [Building, Creating, and Releasing Kexts](building-and-releasing-kexts.md) |

### Device packs currently in `devices/`

| Pack | Device | SoC / GPU | Status | Bootfish |
|---|---|---|---|---|
| [`devices/redfin/`](../devices/redfin/) | Google Pixel 5 | SM7250 / Adreno 620 | **Reference (verified)** | `redfin` (`><(((o>`, red fins) |
| [`devices/bramble/`](../devices/bramble/) | Google Pixel 4a (5G) | SM7250 / Adreno 620 | Experimental starter (FDT-first) | `bramble` (`}=((:o>`, violet/emerald) |
| [`devices/barbet/`](../devices/barbet/) | Google Pixel 5a (5G) | SM7250 / Adreno 620 | Experimental starter (FDT-first) | `barbet` (`>{(((o>`, emerald/coral) |
| [`devices/sunfish/`](../devices/sunfish/) | Google Pixel 4a | SM7150 / Adreno 618 | Experimental starter (FDT-first) | `sunfish` (`><((*O>`, golden-amber) |
| [`devices/flame/`](../devices/flame/) | Google Pixel 4 | SM8150 / Adreno 640 | Experimental starter (FDT-first) | `flame` (`>>(((o>`, vermilion/amber) |
| [`devices/munch/`](../devices/munch/) | Xiaomi POCO F4 / Redmi K40S | SM8250-AC / Adreno 650 | Experimental starter (FDT-first, header v1; host-only, FDT handoff unvalidated) | `default` (`><(((o>`, wave-blue) |
| *(any unlisted phone)* | Generic ARM64 | Any | Automatic fallback | `default` (`><(((o>`, wave-blue) |

---

## 2. Step-by-step porting workflow

### Step 1 — Pull your device's live Linux FDT

Boot your phone into Android (with `adb` + root) or TWRP recovery, and pull `/sys/firmware/fdt` (the exact live FDT
that the bootloader hands to Linux/NamiOS). Keep the raw DTB out of git because it contains your phone's serial number.

If starting from an existing starter pack (e.g. `bramble`, `barbet`, `sunfish`, `flame`):

```bash
./devices/<codename>/pull-soc.sh --emit-toml
```

Or directly from a pulled `/tmp/fdt.dtb`:

```bash
python3 -I tools/soc-args.py /tmp/fdt.dtb --emit-toml
```

Inspect `/memory` and `/reserved-memory` in your DTB (`dtc -I dtb -O dts /tmp/fdt.dtb`) to verify:
- Contiguous RAM above 4 GiB (for `[memory]` `high_phys_base`, `high_mem_size`, `panic_log_pa`)
- Splash framebuffer (`cont_splash_region` or `simple-framebuffer`) base & size (`[display]`)
- Boot image header version (`1`, `2`, `3`, or `4`), `boot` partition size, and where the DTB comes from:
  `boot.img` carries it (`v2`), `vendor_boot` supplies it (`v3`/`v4`), or header `v1` has no DTB fields and
  needs the raw DTB appended with `SHIM_DTB` (see Step 5).

### Step 2 — Create `devices/<codename>/device.toml`

Copy [`devices/bramble/device.toml`](../devices/bramble/device.toml) (for an FDT-first starter pack) or
[`devices/redfin/device.toml`](../devices/redfin/device.toml) (for a full pack) to `devices/<codename>/device.toml`
and fill in:

- **`[device]`**: `codename`, `model`, `vendor`, `status = "experimental"`, `soc`, `gpu`, `gpu_chip_id`, `cpus`,
  `amp`, `amp_first_p` (or explicit `cpu_clusters = ["E", ..., "M", ..., "P"]` for 3-tier SoCs), `vtimer_intid`.
- **`[memory]`**: `high_phys_base`, `high_mem_size`, `panic_log_pa`, `splash_fb_size` matching your phone's RAM size
  (e.g. 6 GB vs 8 GB vs 12 GB — never blindly copy Pixel 5's 8 GB `0x27f000000` onto a 6 GB phone!).
- **`[display]`**: `panel`, `width`, `height`, `stride`, `refresh_hz`, `max_nits`, `gamut`, plus optional `early_fb_pa`
  / `early_fb_size`.
- **`[ios]` & `[features]` & `[buttons]`**: declarative iOS persona (`d421ap` or `d49ap`), hardware flags (`touchid`,
  `camera_rear`, `camera_front`, `flash`, `haptics`), and physical button geometry in micrometers.
- **`[boot]`**: `fish` (optional — defaults to `codename`, or falls back to `"default"`), `header_version`,
  `partition_size`, `os_version`, `os_patch_level`, `minimal_cmdline`, and `[boot.defaults]`.
- **`[soc]`**: set `fdt_first = true` while bringing up a new board so `tools/mkadt.py` relies on live FDT discovery
  (`core/nami_fdt`) rather than requiring all 85+ `[soc.addrs]` upfront; add verified `[soc.addrs]` / `board_only_addrs`
  as you bring up each subsystem.

### Step 2b — Create `devices/<codename>/kexts.toml`

Add a thin selection manifest naming only the kexts from the central [`kexts/`](../kexts/README.md) registry that match
your phone's SoC and board ICs (see [`devices/sunfish/kexts.toml`](../devices/sunfish/kexts.toml) or
[`devices/flame/kexts.toml`](../devices/flame/kexts.toml) for examples). Omit panel or peripheral ICs that differ from
Pixel 5 so FDT / `simple-framebuffer` or a future `kexts/periph/<type>/<Name>/` kext can plug in cleanly.

Verify your pack and kext selection parse cleanly, satisfy dependency closure, and build a valid ADT:

```bash
python3 tools/build-device-kexts.py --all-devices --check-sync
NAMI_DEVICE=<codename> python3 -c "from installer.catalog import ACTIVE_DEVICE; print(ACTIVE_DEVICE.codename, ACTIVE_DEVICE.model, ACTIVE_DEVICE.status)"
python3 tools/mkadt.py /tmp/<codename>.adt --device <codename> --highmem --dump | head -40
```

### Step 3 — *(Optional)* Give your device its own bootfish

Every device not yet listed in [`xnu/src/bsd/dev/nami/core/nami_bootfish_art.h`](../xnu/src/bsd/dev/nami/core/nami_bootfish_art.h)
automatically gets the **default wave-blue NamiOS fish** scaled cleanly to its framebuffer. To give your model its own
little fish:

1. Add one `struct nami_bootfish_spec` entry (no pointer fields — keeps zero `R_AARCH64_ABS64` relocations in the shim)
   to `nami_bootfish_catalog[]` in `nami_bootfish_art.h` with your `id`, lowercase FDT `match` strings, ASCII cells,
   palette, and 4-frame `dy` wave.
2. Set `fish = "<id>"` under `[boot]` in `devices/<codename>/device.toml`.
3. Render and verify all frames on your PC:

```bash
mkdir -p /tmp/bf && cc -O2 -Wall -Wextra -o /tmp/bf-test tools/tests/bootfish-render.c && /tmp/bf-test /tmp/bf
```

### Step 4 — Verify generic kernel health on QEMU before touching hardware

```bash
python3 tools/layer-audit.py --check
python3 tools/check-nami-abi.py --check
python3 tools/xnu-diff-audit.py --check
python3 tools/qemu-smoke.py
```

`tools/qemu-smoke.py` boots a `NAMI_NO_DRIVERS=1` (`0/52` hardware drivers) kernel + generic `shim/out/Image` on
`qemu-system-aarch64 -M virt,gic-version=3` to BSD root-wait in ~2.2 s with 0 panics.

### Step 5 — First RAM-only boot on the target phone

1. Build the generic boot shim and wrap it for your device:
   ```bash
   NAMI_DEVICE=<codename> bash shim/build.sh /tmp/<codename>.payload /tmp/<codename>-boot.img
   ```
   Header v1 devices (such as `munch`) are supported with `kernel_compression = "gzip"` in `[boot]` and an
   appended raw DTB:
   ```bash
   NAMI_DEVICE=<codename> SHIM_DTB=/tmp/<codename>.dtb bash shim/build.sh /tmp/<codename>.payload /tmp/<codename>-boot.img
   ```
   `shim/build.sh` validates the DTB header (magic `d00dfeed`, totalsize, offsets) and stages the appended
   kernel+DTB stream in a temp directory removed on exit, so no raw DTB is written under `shim/out/`.
2. Boot from RAM only (never flashes storage):
   ```bash
   fastboot boot /tmp/<codename>-boot.img
   ```
3. Start minimal (`-v` on cmdline so the shim renders its log to the framebuffer, or capture `SWEETSHL` + `NAMIFDT`
   once USB Ethernet `ue0` comes up).
4. When it stops, restarts or stays black, ask the phone why. Go to fastboot mode and run this before the next boot:
   ```bash
   NAMI_DEVICE=<codename> ./installer/ios27-installer report --recovery <your-twrp>.img
   ```
   The file it writes says how far the boot got, with private data removed
   ([what it reads](../installer/README.md#when-a-boot-fails)). If no log was found, the shim could not use the storage:
   build it with `SHIM_CFLAGS="-DSHIM_NO_UFS_WRITE -DSHIM_HOLDLOG"`, which keeps its log on the screen, page by page.
5. Bring up subsystems in order:
   1. **Early boot & console / USB Ethernet (`ue0`)**: verify `nami.fdt.present=1`, `nami.board.source`, CPU topology
      (`nami.sched.cpu_topology`), and `nami.sec.hw_pac`.
   2. **Block storage (`core/nami_blkdev.h`)**: UFS (`qcom/sweet_ufs.c`) works on Qualcomm UFS hosts via FDT; other
      storage controllers register via `nami_blkdev_register()`.
   3. **Display & panel (`core/nami_display.h` + `core/nami_panel.h`)**: linear splash scanout works first; add a small
      `periph/nami_panel_<name>.c` for native refresh rate, brightness, and sleep/wake blanking.
   4. **Touch & buttons (`SweetHID`)**, then **GPU (`qcom/nami_a6xx_catalog.h` + `metal/` `ChipInfo`)**, then
      **Wi-Fi, Bluetooth, audio, cellular (IPA), haptics, sensors, camera (`core/nami_camera.h`), and video (`core/nami_video.h`)**.

> **Something doesn't come up?** [tools.md](tools.md) lists the diagnostic scripts and on-phone programs by purpose: log and trace
> readers, register and memory peeks, screenshots, benchmarks.

### Step 6 — Package with the local installer

Once RAM-boot is working, the installer reads `devices/<codename>/device.toml` (including the TWRP device guard and
output filenames) when you set `NAMI_DEVICE=<codename>`:

```bash
NAMI_DEVICE=<codename> ./installer/ios27-installer check --inputs ~/namios-inputs
NAMI_DEVICE=<codename> ./installer/ios27-installer build --inputs ~/namios-inputs --output ~/namios-out
```

See [`installer/README.md`](../installer/README.md) for required user-supplied inputs (IPSW + device firmware).

### Step 7 — Upstream your device pack (don't fork and forget!)

Once your device pack builds cleanly (even as an `experimental` starter pack or partial bring-up), **open an upstream
PR** instead of keeping a diverging fork:

- Keep all board facts in `devices/<codename>/device.toml` (`[device]`, `[memory]`, `[display]`, `[ios]`, `[boot]`,
  `[soc]`) and your kext selection in `devices/<codename>/kexts.toml` — never add per-device `#ifdef`s to `core/`,
  `shim/`, or `installer/`, and never duplicate kext source lists out of `kexts/`.
- If you added a new panel driver, IPA version row, Adreno `ChipInfo` row, or peripheral backend, put it behind the
  appropriate `core/nami_*.h` interface so every other device using the same chip benefits automatically.
- Mark your device pack's `status` and verification level honestly (`host-only` / `verified (driver)` /
  `verified (userland)` / `human-verified`), run all pre-PR audits, and never commit raw DTBs or proprietary firmware.

See **[CONTRIBUTING.md](../CONTRIBUTING.md)** for the full upstream PR checklist (including instructions for AI-assisted
porting sessions).
