# munch (POCO F4 / Redmi K40S) — NamiOS device pack

**Status:** bring-up in progress (2026-12-29). MUNCH-00 live facts were captured
read-only over rooted Android; MUNCH-01/02 added the device pack (`device.toml`, `kexts.toml`)
and boot header v1 / gzip / appended-FDT packaging. The DSU RAM-boot path is now
**verified (driver/rootfs)** on munch: the shim hands off the live FDT, the 32 GiB Android
DSU (`root_part=dsu`) provides the iOS 27.3 root filesystem, the L11R panel binds to
`NamiPanelL11R`, direct scanout hands off from the boot splash to `backboardd`, and
SpringBoard loads the iOS 27.3 bring-up shims (`sweet_backlight_shim`, `sweet_cb_barrier`,
`sweet_mad_shim`, `sweet_poster_shim`). The SM8250 data profile (`QcomSM8250Profile`),
with the missing `kregistry` / `rpmh_dict` board addresses supplied and the ZAP shader
placed at the real `pil_gpu_region` (`sweetzappa=0x8681a000`), takes Adreno 650 through
ZAP auth/reset, GMU boot, ring/preemption init, DCVS and slumber/wake. NamiMetal does not
have an A650 table yet, so `NamiAccelerator` reports the A620 chip ID (0x06020000) to the
existing A620 a6xx tables; Metal devices come up in `backboardd` and `SpringBoard`, the
display turns on and the lock-screen frame is presented to scanout slot 0 (kept lit
through the test with no SpringBoard/backboardd exits). `sweetbl_dcs=0` keeps the warm
bootloader panel state while the AppleARMBacklight publishing crash is worked around
(`sweetfb_hz=60`). Touchscreen (FT3658U), an in-tree A650 NamiMetal table, and on-screen
visual confirmation are still pending; the old MUNCH-03 probe note below predates this
DSU bring-up. QEMU smoke remains blocked on this host (no `qemu-system-aarch64`).

Facts below are redacted from the live `/sys/firmware/fdt` and `/proc`/`/dev/block` inspection of the
connected munch. The raw FDT, full cmdline, generated TOML and logs were kept outside git; the raw FDT and
full cmdline were deleted after extraction and no temporary FDT directories remain. No serials, MACs, IMEIs,
software-version identifiers or raw DTS are recorded here.

## Identity and SoC

- **Device:** munch (POCO F4 / Redmi K40S); live DT model `Qualcomm Technologies, Inc. xiaomi munch`,
  compatible `qcom,kona-mtp`, `qcom,kona`, `qcom,mtp`.
- **SoC / GPU / RAM:** SM8250 (`kona`), Adreno 650 (`qcom,chipid = 0x06050002`), 8 GB RAM (see
  [`/memory`](#memory)).
- **Boot plumbing from `/proc/cmdline` (redacted subset):** `androidboot.hardware=qcom`,
  `console=ttyMSM0,115200n8`, `androidboot.console=ttyMSM0`,
  `androidboot.usbcontroller=a600000.dwc3`, `androidboot.boot_devices=soc/1d84000.ufshc`,
  `androidboot.baseband=mdm`, `androidboot.slot_suffix=_a`, `androidboot.dtbo_idx=0`,
  `androidboot.force_normal_boot=1`, and
  `msm_drm.dsi_display0=qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd:`.

## Memory

Live `/memory` (`#address-cells = 2`, `#size-cells = 2`):

| Bank | Base | Size |
|---|---|---|
| 0 | `0x80000000` | `0x3bb00000` |
| 1 | `0xc0000000` | `0x1c0000000` |

Total `0x1fbb00000` = 8,517,582,848 bytes (~7.93 GiB). These are the live bank split; do not copy another
8 GB device's `[memory]` layout — the munch pack pins `high_phys_base` / `high_mem_size` / `panic_log_pa` from
these.

## Reserved memory

Live `/reserved-memory` regions (name, CPU base, size):

| Region | Base | Size |
|---|---|---|
| `smem_region` | `0x80900000` | `0x200000` |
| `pil_camera_region` | `0x86200000` | `0x500000` |
| `pil_wlan_fw_region` | `0x86700000` | `0x100000` |
| `pil_ipa_fw_region` | `0x86800000` | `0x10000` |
| `pil_ipa_gsi_region` | `0x86810000` | `0xa000` |
| `pil_gpu_region` | `0x8681a000` | `0x2000` |
| `pil_npu_region` | `0x86900000` | `0x500000` |
| `pil_video_region` | `0x86e00000` | `0x500000` |
| `pil_cvp_region` | `0x87300000` | `0x500000` |
| `pil_cdsp_region` | `0x87800000` | `0x1400000` |
| `pil_slpi_region` | `0x88c00000` | `0x2f00000` |
| `pil_adsp_region` | `0x8bb00000` | `0x2500000` |
| `pil_spss_region` | `0x8e000000` | `0x100000` |
| `cdsp_secure_heap` | `0x8e100000` | `0x4600000` |
| `cont_splash_region` | `0x9c000000` | `0x2300000` |
| `dfps_data_region` | `0x9e300000` | `0x100000` |

`pil_adsp_region` (`0x8bb00000` size `0x2500000`) matches the HakiOS reference. `mpss_mem` is not present in
the live DT: the modem is an external `qcom,ext-sdx55m` (`/soc/qcom,mdm0`, baseband `mdm`), so the lito/redfin
`qcom,mss` finder returns nothing.

## Display / framebuffer

- **Active panel:** selected by the bootloader cmdline as `qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd`
  (`/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd`), DT panel name
  `xiaomi 38 08 0a cmd mode dsc dsi panel`.
- **Panel properties:** DSI command mode, OLED, `1080x2400`, 70 x 155 mm, two timings (60 Hz and 120 Hz), panel
  clock rate `0x4190ab00`. Stride is **4320** bytes (`1080 * 4`); use 120 Hz as the panel refresh.
- **Splash / early framebuffer:** `cont_splash_region` base **`0x9c000000`**, size `0x2300000`
  (base matches the HakiOS reference).
- **Capture caveat:** `tools/soc-args.py --emit-toml` prints `panel = "Simulator"`, `640x480`, `stride = 2560`,
  `60 Hz`, `sRGB` because the DT's `qcom,dsi-display-primary` default phandle points at
  `qcom,mdss_dsi_sim_video`; the bootloader cmdline overrides that with L11R. Do not copy the generated
  `[display]` / `[features]` block blindly (it also marks `touchid = true` from the Goodix fingerprint node).
  The munch pack pins the live L11R values above.

## Touch, Bluetooth UART, GPU and key SoC facts

| Fact | Live munch value | Reference / notes |
|---|---|---|
| Touch controller | `/soc/spi@990000/focaltech@0` (`focaltech,fts`), SPI bus reg `0x990000` size `0x4000`, `spi-max-frequency = 6000000`, IRQ GPIO 39 (`0x2008`), reset GPIO 33, max 10 touches | Matches FT3658U at `0x00990000`; the DT uses compatible `focaltech,fts` (no model string) |
| BT UART | `/soc/qcom,qup_uart@998000` (`qcom,msm-geni-serial-hs`), reg `0x998000` size `0x4000`, GIC IRQ 639 | Matches SE6 at `0x00998000` |
| GPU | `/soc/qcom,kgsl-3d0@3d00000`, `qcom,chipid = 0x06050002`, base `0x3d00000`; `gpu_zap` region `0x8681a000` size `0x2000` | Matches Adreno 650 chip id `0x06050002` |
| ADSP | `pil_adsp_region` `0x8bb00000` size `0x2500000` | Matches reference |
| IPA | reg `0x1e40000`, GSI `0x1e04000`, stream IDs `ipa_ap = 0x5c0`, `ipa_uc = 0x5c2` | Matches reference (IPA v4.5 offsets) |
| Apps SMMU | `0x15000000` | Common SM8250 value |
| SMEM | `0x80900000` size `0x200000`; TCSR mutex `0x1f40000` | |
| UFS | `ufsphy_mem@1d87000`, UFS IRQ 297 | |
| SPMI | `core 0xc440000`, `chnls 0xc600000`, `obsrvr 0xe600000`, `intr 0xe700000`, `cnfg 0xc40a000` | |
| GCC / TLMM | `gcc 0x100000`, `tlmm 0xf000000` | |

Not found by the current lito/redfin finders in the live munch DT: `mpss_mem`/`mpss_mem_size`,
`wlan_msa`/`wlan_wcss`, WLAN CE IRQs (no `qcom,icnss` node), `touch_se`/`haptics_se` (munch uses FocalTech and
AW86927 instead), and the `cpufreq_*` / `lmh_*` nodes. `qup0_wrapper` currently finds
`/soc/qcom,qupv3_2_geni_se@8c0000`; the three wrappers are `qupv3_0@9c0000`, `qupv3_1@ac0000`,
`qupv3_2@8c0000`. `tools/soc-args.py --check` against the lito code constants reports 56 of 124 agreeing
(34 DIFF, 34 MISSING); the munch pack is intentionally `fdt_first = true` and adds no `[soc]` values,
relying on live FDT discovery at boot.

## Storage, `/data` and Android DSU availability

| Item | Live value |
|---|---|
| `boot_a` / `boot_b` | **201,326,592 bytes (192 MiB, `0x0c000000`)** each (`by-name/boot_a -> sde12`, `boot_b -> sde37`) |
| `/data` | f2fs on `/dev/block/dm-40`; 225 GiB total, 179 GiB used, **46 GiB available** (80% used) |
| `/metadata` | ext4 on `/dev/block/sda18`; 10 MiB total, 264 KiB used, 10 MiB available |
| `gsi_tool` | **`/system/bin/gsi_tool`** present (51,008 bytes, executable); `/system/bin/gsid` also present; no `/vendor/bin/gsi_tool` |
| `/metadata/gsi/dsu` | **Exists** (`0771 root:system`) |
| `/data/gsi/dsu` | Exists |

Current DSU metadata (read-only inspection, nothing modified):

- `/metadata/gsi/dsu/active` = `dsu`; `install_status` = `disabled`; `one_shot_boot` = `1`.
- `/metadata/gsi/dsu/avb/` contains the three GSI AVB public keys (`q-gsi`, `r-gsi`, `s-gsi`).
- `/metadata/gsi/dsu/dsu/` contains `complete`, `install_dir`, `lp_metadata` (**65,328 bytes**),
  `metadata_encryption_dir` — an existing DSU slot metadata set is present.
- `/data` has 46 GiB free, satisfying the >= 10 GiB free prerequisite; a nominal 4 GiB `system_gsi` + 32 GiB
  `userdata_gsi` allocation is 36 GiB (~10 GiB nominal headroom). Task MUNCH-15 should account for overhead
  and preserve the existing DSU metadata unless the owner approves replacing it.

## Script and verification

- `devices/munch/pull-soc.sh` supports `--emit-toml` and `--check` (and default local `soc.args` writing);
  unknown or extra arguments are rejected with exit 2. It fails with a clear error if `adb get-state` fails.
  `/sys/firmware/fdt` is `0400 root:root`, so a direct `adb pull` fails on munch; the root fallback streams it
  with `adb exec-out "su -c 'cat /sys/firmware/fdt'"` into a local temp dir instead of staging a copy on the
  phone. The FDT magic (`d00dfeed`) is checked for both direct and rooted pulls, and the local temp dir is
  removed by an EXIT trap on every exit path, including `--emit-toml`, `--check` and errors. Unlike the sunfish
  script it leaves no `/data/local/tmp` staging file behind.
- Checks run (host-only): `bash -n devices/munch/pull-soc.sh`, `python3 tools/validate-repo.py`, and the live
  `./devices/munch/pull-soc.sh --emit-toml` / `--check` paths. `--emit-toml` was parsed from the live FDT and
  matches the values above; no temp FDT directory remains after either mode, and raw capture files are not in
  the repository.

## First RAM-only boot probe (MUNCH-03, 2026-12-28)

**Verification level:** host-only build plus indirect on-device RAM-boot evidence; not yet `verified (driver)`
(no kernel/driver probe log was read from the phone).

- **Probe image:** built outside the repo from the live rooted-Android FDT (`adb exec-out`, 897,623 bytes,
  magic `d00dfeed`) with
  `NAMI_DEVICE=munch SHIM_DTB=<live-munch.dtb> SHIM_CFLAGS="-DSHIM_NO_UFS_WRITE -DSHIM_HOLDLOG" shim/build.sh "" <probe.img>`
  (probe-only, empty ramdisk, no XNU payload). Header v1, 2048-byte pages, base `0x10000000`, gzip-compressed
  shim, raw FDT appended to the kernel stream, no AVB footer; image size 935,936 bytes,
  **SHA-256 `ce1de1891aa30a902d2e67c1496b637992cb4344f7c994b172e4d15a6a617938`**. The raw FDT, probe
  image and `.dtb-meta` sidecar stayed in a temp dir outside git and were deleted after the run;
  `shim/build.sh` validates `SHIM_DTB` and stages the appended kernel+DTB stream in a temp dir that is removed
  on exit, so no raw DTB is written under `shim/out/`.
- **Command (RAM only, no flash/erase/write):** `fastboot boot <probe.img>`
- **Device gate:** `adb shell getprop ro.product.device` = `munch`; `fastboot getvar product` = `munch`,
  `current-slot: a`.
- **Observed:** `fastboot boot` reported `Sending 'boot.img' (914 KB) OKAY` and `Booting OKAY` (0.254 s).
  The phone left fastboot/USB and came back to fastboot ~83 s after the command (~76 s after disappearing from
  fastboot), consistent with the shim's first-probe path (`SHIM_NO_UFS_WRITE -DSHIM_HOLDLOG`: settle delay,
  paged 20 s/page on-screen log, PSCI reset, reboot reason left as bootloader). Two RAM boots were run; both
  returned to fastboot with `product: munch`, slot `a`.
- **Not verified:** the on-screen shim log text itself was not captured (no camera/photo, no UART serial log,
  and `SHIM_NO_UFS_WRITE` disables any UFS log write), so the shim's FDT source (`x0` vs appended DTB), memory
  map, display/splash lines and exact stage are inferred from runtime/timing rather than read; no XNU payload
  was booted. Host QEMU smoke (`tools/qemu-smoke.py`) is blocked on this host: `qemu-system-aarch64` is absent
  in Windows and WSL, and no `NAMI_NO_DRIVERS=1` kernel build exists (`--help` works; the smoke run exits 2
  with `ERROR: qemu-system-aarch64 not found`).
- **FDT handoff (primary open risk):** header v1 has no DTB address field, so `shim/shim.c` assumes ABL either
  passes a valid FDT pointer in `x0` or leaves the appended raw DTB adjacent to the decompressed shim image
  (`_end` .. +64 KiB, 4-byte-aligned scan). If neither holds, `resolve_dtb()` fails and the shim halts with only
  the RAM/PL011 log (no display can initialize without an FDT). That handoff has not been observed on munch:
  capture a real shim log showing the `fdt:` / `display:` lines and confirm which FDT source ABL provides
  before later layers rely on it.
- **Next:** MUNCH-04 debug console/payload transport (or hands-free log capture) to read the shim FDT log on
  hardware and **validate the FDT handoff**; later layers must not rely on FDT until a real shim log confirms
  it.

## Host-side payload build (MUNCH-04, 2026-12-28)

`tools/mkadt.py` and `tools/mkpayload.py` take `--device munch` to consume this pack directly (host-only; no
on-device verification yet):

```sh
python3 tools/mkadt.py /tmp/munch.adt --device munch --highmem
python3 tools/mkpayload.py KERNEL /tmp/munch.adt OUT.img --device munch --gpufw FIRMWARE_DIR
```

- `mkadt.py --device munch` installs a validated `/chosen/nami-board` (metadata + `default-boot-args` +
  board-only `mdss_carve`/`dsi_pkt_mem` under `fdt_first`).
- With `--device munch`, `mkpayload.py` embeds only this pack's `[firmware].gpu_boot_files` (`a650_gmu.bin`,
  `a650_sqe.fw`, `a650_zap.mdt`, `a650_zap.b02`; no `a620_zap.*`) and, when `--cmdline` is omitted, defaults to
  `[boot].minimal_cmdline` (`debug=12 serial=1 cpus=8 keepsyms=1 rd=namiroot0`). Without `--device` the legacy
  redfin/A620 firmware list and default cmdline stay unchanged; an explicit `--cmdline` always wins.
- Pull the `a650_*` firmware from your own munch factory image into a local directory outside git before
  passing it to `--gpufw`.

## Installer/rootfs build (MUNCH-05, 2026-12-28)

**Verification level:** host-only (`check` + unit tests); **no rootfs or boot image has been built yet**.

The host installer selects this pack with `NAMI_DEVICE=munch` (`installer/catalog.py` `ACTIVE_DEVICE`). It reads
the munch cmdline (`rd=namiroot0`), keeps Touch ID disabled (`[features].touchid = false`), selects the 9 drop-in
kexts from [`kexts.toml`](kexts.toml), and is configured to build a munch boot image as header v1, gzip kernel,
appended raw DTB and no AVB footer (`[boot]` in [`device.toml`](device.toml)). Input layout (all user-supplied, outside git):

- `~/munch-inputs/fw-munch/gpufw/` — `a650_gmu.bin`, `a650_sqe.fw`, `a650_zap.mdt`, `a650_zap.b02`
- `~/munch-inputs/fw-munch/fw/modem/bd_l11rgl.elf` (optional `fw/adsp*`, `hexagon/`, `fpc/` trees)
- the `iPhone12,3` iOS 27.3 (`24C69`) IPSW and the NamiOS OSS build pack
- the live munch DTB on the host, passed with `--dtb` (never committed)

```sh
NAMI_DEVICE=munch ./installer/ios27-installer check --inputs ~/munch-inputs
NAMI_DEVICE=munch ./installer/ios27-installer build --inputs ~/munch-inputs \
  --output ~/munch-out --work ~/munch-work --size-gb 32 \
  --no-touchid --no-twrp-zip --keep-apfs --dtb /path/to/live-munch.dtb
```

Host check result (WSL, temp `~/munch-inputs` dir with a synthetic `fw-munch` tree): `check` reported
`Complete POCO F4 / Redmi K40S vendor + modem firmware source ready` for `fw-munch`, listed the missing required
inputs (`ipsw_main`, `oss_bundle`), and exited 1. The build itself is **blocked on this host**:
`apfs-fuse` and `mtools` (`mcopy`) are not installed (`[MISS] apfs-fuse`, `[MISS] mcopy — sudo apt install mtools`),
and the IPSW/OSS pack were not present. No APFS rootfs image or boot image has been produced yet.
The `check` table still uses static input-slot titles (including the Pixel 5 wording) while its firmware notes use
the active device pack.
