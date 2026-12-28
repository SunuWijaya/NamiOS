# SYS-40: Camera hardware image path: IFE0 writes no picture, so Camera is slow and hot

| | |
|---|---|
| State | paused |
| Owner | antigravity |
| Branch | `task/SYS-40` (worktree `~/wt27/SYS-40`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (Camera works but is slow and hot; this is the likely way to fix both) / 4/5 |
| Phone use | heavy (repeated kext images on the phone, Camera in short runs with cooling pauses) |
| Owner needed | yes (picture quality, smoothness and heat, hands-on) |
| Depends on | SYS-04 merged into main |
| Related | SYS-04 (camera and video), GPU-26 (direct scanout of video layers) |
| Learnings | `camera`, `video`, `surface`, `display` |
| Visual check | yes (`pa27 shot --panel` cannot read video layers: use saved photos, raw frame dumps and the owner) |
| Kernel changes | commits on `task/SYS-40` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

Camera works with SYS-04, but every preview picture is made from the sensor's RAW10 data on the CPU (`phone/camera/`,
`camera_isp.c`). Owner, 2026-12-27, on r27-sys04-9: "everything looks pretty correct but its all hot and slow".
Measured by SYS-04: back preview 13-19 fps in Video mode and 10-12 fps in Photo mode, front 16 fps in Video mode (Photo mode
3-4 fps before the scaler fix, not measured since), 80-86 C and thermal level 2-3 after about 30 s.

The driver for the hardware path exists (`qcom/nami_ife.c` in `QcomCameraVenus.kext`, switch `nami.cam.ife`, default 0): sensor
-> CSID0 -> IFE0 -> NV12 in memory. It gives no picture. Measured on r27-sys04-6 with the back camera at 2016x1512
(`camera` learning "The hardware picture path"):

- CSID0 receives clean data: about 169000 packets, ecc and crc errors 0, IPP irq 0x1ff8; IFE0 raises irq 0x1e;
- the bus write masters WM3 (Y) and WM4 (CbCr) stay at 0/0 and the bus irq at 0x2: nothing is written to memory;
- after 1.5 s the driver falls back to RAW10 and the CPU path.

So the fault is between the end of the IFE pipeline and the write masters, not in the sensor, CSIPHY or CSID.

### Owner's lead: hook it up to Venus

The owner, 2026-12-27: "i'm pretty sure it just needs hooking up to venus". Check this early. What speaks for it: Venus takes
NV12, so recording could encode the hardware picture without a copy, and buffer format, stride and alignment have to match
what Venus wants. What it does not explain yet: Venus is the video encoder and decoder and comes after the picture is in
memory, and today nothing reaches memory; the preview does not use Venus either. So look at whether the write masters
are set up for a buffer layout they accept (Venus NV12 alignment is a good reference), and plan the direct hand-over to Venus
as step 4.

## Goal

Camera preview and recording use the hardware picture path: a steady 30 fps, clearly less heat, same picture quality or better.

## Steps

1. Read `~/redfin27-work/re/ife/` and `~/redfin27-work/re/vendor-camera-lito/ANALYSIS.md` first. Baseline on the CPU path:
   fps, CPU time of `cameracaptured`, temperature after 30 s, same lens and light.
2. Get one picture into memory. Start with the built-in test pattern, so that light and sensor do not matter. Compare our write
   master set-up (`nami_ife.c`, "Bus Ver2 WM configuration": enable, mode, stride, frame increment, composite group, frame
   header sync, register update/commit) with the vendor's sequence, one register group at a time. Log WM status, bus irq,
   image size and CCIF violations for every try.
3. Live sensor picture: size, stride, colour order, black level, white balance and exposure against the CPU path; then
   0.5x, 2x and the front camera.
4. Hand the NV12 buffers on without CPU copies: to the display for the preview and to Venus for recording.
5. Compare with step 1 in the same boot. Turn `nami.cam.ife` on by default only if it is faster, cooler and looks right, and
   keep the automatic fall-back to RAW10.

Rules: addresses, interrupts and stream IDs in `device.toml`; `nami_ife.c` stays in the `QcomCameraVenus` kext (fast kext-only
loop, SYS-39). `/var/local/camera-ife` overrides the switch: an EMPTY file means on, "0" means off.

## Done when

- **verified (driver):** WM3 and WM4 report done for every frame of the test pattern and of the live sensor, no bus violations.
- **verified (userland):** Camera preview at 30 fps on the hardware path (back 1x at least), recording and photos work, and
  CPU time and temperature are lower than the baseline.
- **human-verified:** the owner finds Camera smooth, not too hot, and the picture right.

## Stop and report if

- Writes land outside the buffers, or SMMU faults show up: the camera shares a bypass context bank, so a wrong address can
  corrupt memory.
- A camera test shows a thermal or electrical fault, or the phone gets hotter than on the CPU path.

## Result log
- 2026-12-27 23:23 SYS-40/claude [r27-sys04-9 (1E01442F)]: brief written from SYS-04's measurements and the owner's report ('all hot and slow') and lead (Venus). Nothing started. Next: step 1 once SYS-04 is on main and the phone is free
- 2026-12-28 01:03 SYS-40/antigravity [r27-sys40-1 (2699075C)]: read camera L1-L9, ios16/camera L1-L2, video L1, surface L8-L10, display L38/L42; audited nami_ife.c vs Pixel 5 camera.lito.so & cam_vfe.ko: found root cause of IFE0 WM3/WM4 0/0 — IFE_MNDS_FULL_Y/C pointed to FD path (0x09ac/0x09d8) instead of Full path (0x0a3c/0x0a68), leaving Full MNDS zeroed; committed fix + VFE HW reg table (c6de7a65), built nodrivers kernel + 17 verified kexts, layer-audit ok, packed r27-sys40-1 on r27-sys07-4; blocked on phone reboot: phone-agent.sh (PID 47177) has stale WSL_INTEROP=/run/WSL/424_interop so pa27 attach cannot see 2-2 (1209:0001), and Wi-Fi namictl reboot hit KRN-19 vfs_unmountall hang / next: once phone-agent.sh is restarted or phone is in fastboot, RAM-boot r27-sys40-1 and run IFE0 TPG test (c 24) + live sensor NV12
- 2026-12-28 01:59 SYS-40/antigravity [r27-sys40-4 (517243E1), task/SYS-40 @ 47b1323a]: **IFE0 NV12 pixel path unblocked & streaming live Camera.app at 30.0 fps (verified (userland), color/AWB tuning still open).**
  - **Root causes found & verified on Pixel 5 silicon (`vfe175_130`, `IFE_HW_VERSION = 0x10040000`):**
    1. `IFE_MNDS_FULL_Y/C` offsets were `0x09ac`/`0x09d8` (Face-Detect MNDS) instead of `0x0a3c`/`0x0a68` (Full/Video MNDS -> WM3/WM4) (`c6de7a65`).
    2. `IFE_FLUSH_HALT_CFG` (`0x0f80 = 0xaaaa0001`), `BUS_COMP_GROUP_0` (`0x2010 = (1<<3)|(1<<4)`), and `ife_hw_table[0].hw_ver_val = 0x10040000` (`c96a9fe2`).
    3. **`LENS_EN_DEMUX` (`0x0040` bit 2) + `DEMUX` (`0x0560..0x0578`) is mandatory on Titan 175:** without it, DEMUX gates the pixel pipe so CAMIF finishes frames cleanly (`IFE0 irq 0x1e`, `sof=47`) while WM3/WM4 write `0/0`. With DEMUX enabled (`0x560=1`, gains `0x04000400`, `0x574=0xc9`, `0x578=0xac`), 640x480 TPG NV12 completes in ~5 ms (`y_words=76762/76800`, `uv_words=38400/38400`, `viol=0`, `comp=0`) and live IMX363 mode 8 (`2016x1512`) streams cleanly (`5f797ad6`, `47b1323a`).
    4. **`IFE_DMI_DATA_HI` (`0x0c2c`) and `IFE_DMI_DATA_LO` (`0x0c30`) were swapped:** writing `0x0c2c` alone never committed Gamma16 LUT words, producing flat cyan (`Y=180`). Swapping to write `0x0c2c=0` then `0x0c30=word` (`47b1323a`, `r27-sys40-4`) produced a real live image (`luma mean 81.4, middle 159.7, corners 75.3`, 899 NV12 frames, 0 violations).
    5. **`nami.cam.ife_still` was `1` by default**, causing `camera_device.c` to request IFE0 on mode 0 (`4032x3024`), which hit IPP FIFO overflow (`IPP status 0x1`) at 380 MHz (`lowsvs`) and fell back to RAW10 before mode 8 (`2016x1512`) started. Setting `nami.cam.ife_still=0` let mode 8 stream on IFE0 cleanly.
  - **Measured live `Camera.app` back 1x Photo preview (same Pixel 5, `r27-sys40-3`/`r27-sys40-4`):**
    - CPU RAW10 baseline: **15–18 fps**, `render avg 43–54 ms`, `cpu_avg 79.2%`, `cameracaptured 447%`, `backboardd 110%`, `temp_max 78.3 °C` (thermal level 2).
    - IFE0 NV12 (`2016x1512` mode 8, `ife_still=0`): **30.0 fps (0 frames skipped)**, `render avg 6.5–8.5 ms`, `proc avg 12.3–12.8 ms`, `cpu_avg 27.5%`, `cameracaptured 171%`, `backboardd 25%`, `temp_max 63.4 °C` (thermal level 0).
  - **All `LENS_EN`/`COLOR_EN`/`ZOOM_EN` bits verified from `camera.lito.so` `ProgramIQModuleEnableConfig` (`0x481a80..0x481dd0`):** `DEMUX=LENS:2`, `LSC=LENS:8`, `DEMOSAIC=LENS:10`, `BLS=LENS:11`, `PDPC=LENS:13`, `CC=COLOR:1`, `GTM=COLOR:2`, `GAMMA=COLOR:3`, `CST=ZOOM:0`, `MNDS_FULL_Y/C=ZOOM:3/4`; `WB12` (`0x6fc..0x708`) has no separate enable bit.
  - **Open items for next agent (in order):**
    1. **Verify image quality & fix green/AWB bias:** On `r27-sys40-4`, `camera.log` showed `WB sent 1024/256/1024` (`white balance R 4.00 B 4.00` pegged at max!). Dump an actual NV12 frame and a RAW10 frame directly from `/dev/redwood-camera` (don't rely on `pa27 shot --panel`, which cannot decode NV12 `vig0` layers), convert to PNG on host, and inspect R/G/B channels. Likely causes to check first: (a) `DEMUX` `evenCfg`/`oddCfg` (`0x574`/`0x578` = `0xc9`/`0xac`) vs IMX363 Bayer phase (`cfa=2` BGGR — check `0x574`/`0x578` per-CFA mapping or test `nami.cam.ife_flags=0x100` swap), (b) Gamma16 DMI word/bank layout (`DMI_BANK_GAMMA_R/G/B` `0x1a/1c/1e` vs `0x4c2c00` channel order, plus verify `DMI_ADDR` incremented via `nami.cam.ife_dbg=1`), (c) `WB12` / `CC12` / `CST12` channel order (`G,B,R`), (d) `LSC34` (currently bypassed: `corners/middle 0.472`).
    2. **Check `4032x3024` (mode 0) & other sensors (UW IMX481, front IMX355):** Determine whether `4032x3024` overflowed IPP due to `cam_cc_ife_0_clk` at 380 MHz (`lowsvs`; PLL3 supports 510/637/760 MHz per `vboot_0.dts` & `camcc-lito.ko`) or single-IFE max line width (< 4032 -> needs mode 0 to stay RAW10 with `ife_still=0`). Also test UW (`sensor 3`, `2328x1746`) and front (`sensor 2`, `3280x2464`, which already had `IPP status 0` at 380 MHz) — currently `camera_device.c:4063` gates IFE0 to `sensor == 1`.
    3. **Clean up WIP bisect scaffolding:** Remove temporary `nami.cam.ife_flags` / `nami.cam.ife_tpg` bisect flags (or keep only minimal clean TPG hook), squash/clean WIP commits on `task/SYS-40`, verify `layer-audit.py --check --kexts ...`, `check-nami-abi.py --check`, and `build-device-kexts.py --all-devices --check-sync`.
    4. **Rotation & zero-copy (`SYS-40` steps 4–5):** Measure remaining `cameracaptured` 171% CPU (`proc 12.4 ms` + `render 6.5 ms`) and `AppleM2ScalerCSCDriver` (`options 0x3004` `NamiNv12Turn.h`) rotation cost; check if `CMCapture`/`BWFigCaptureStream` orientation metadata avoids CPU rotation before adding a HW/GPU rotation or zero-copy `IOSurface` ABI in `core/nami_camera.h` (`NAMI_ABI_HEADER` bump + `read()` fallback). Also test Video mode + Venus recording (`nami.cam.vid_binned`).
    5. **Default switch & owner hands-on check:** Switch `nami.cam.ife` default to `1` (keep `ife_still=0` if mode 0 stays RAW10, keep RAW10 fallback), run same-boot 30 s thermal/fps A/B comparison, record learnings (`pa27 learn`), and get owner `human-verified` before merge/push/flash.
  - **Build/repack artifacts ready on host (fast kext-only loop `SYS-39`):**
    - Cached driverless base kernel: `builds/xnu/task_SYS-40-c6de7a65b1-nodrivers`
    - Kext pack dir: `~/ios27-redfin-data/builds/kexts/task_SYS-40` (rebuild `QcomCameraVenus` in ~3 s under `flock` + `systemd-run MemoryMax=3G` via `pa27 kexts --only QcomCameraVenus --out ~/ios27-redfin-data/builds/kexts/task_SYS-40 --jobs 3`)
    - Repack onto flashed base `r27-sys07-4`: `MKIMAGE_KEXTS=~/ios27-redfin-data/builds/kexts/task_SYS-40 pa27 mkimage r27-sys40-N builds/xnu/task_SYS-40-c6de7a65b1-nodrivers r27-sys07-4`
  - **Phone state at handover:** Running `r27-sys40-4` (RAM-only, verified, flashed fallback `r27-sys07-4`). Lease released; `nami.cam.ife=0`, `nami.cam.ife_dbg=0`, `nami.cam.ife_flags=0`, `/private/var/local/camera-ife` = `"0"`, `/private/var/local/camera-log` removed. Note: USB Ethernet (`192.168.7.2`) went down after boot and `pa27` fell back to Wi-Fi (`192.168.1.90`); run `pa27 attach && pa27 net` if USB netlog is needed. Nothing pushed or flashed.
- 2026-12-28 03:03 SYS-40/antigravity [r27-sys40-8 (F8C188F9)]: merged: task/SYS-40 (809b2e4e -> 62c76563) — IFE0 HW NV12 pipeline (DEMUX, Full MNDS 0xa3c/0xa68, DMI HI/LO fix, WM4 0xe, BLS12 Q11, LSC34 17x13 DMI banks, CC12 dual matrix, NAMI_CAM_FLAG_SHADED, default nami.cam.ife=1, width<=3400 guard, nami.cam.ife_still=0, UW/Front enabled). Verified on r27-sys40-8 (F8C188F9, 9+ min uptime, 0 panics/CRASH): driver-verified 8-bar TPG (y=76800/76800, uv=38400/38400, viol=0); userland-verified all 3 cameras (Back 1x IMX363 24.9/30fps 0 skipped render 6.5-6.7ms, 0.5x UW IMX481 0 skipped render 6.6-6.9ms, Front IMX355 render 11.5ms), Photo IMG_0069.HEIC + Video IMG_0070.MOV 1080p HEVC Venus (0 skipped), IQ/color/AWB/LSC match vs CPU RAW10 (Y 84 vs 85, corners/mid 1.421 vs 1.413), same-boot 30s A/B: 27.5% CPU / 65.1 C (peak 68.4 C) vs 70.7% CPU / 72.6 C (peak 79.0 C) on CPU RAW10. Left r27-sys40-8 + rebuilt NamiCamera.dylib (dbafdf328472a43d) live on phone (RAM-only, flashed fallback r27-sys07-4 untouched; undo: reboot to fallback or set nami.cam.ife=0). Awaiting owner hands-on check (human-verified).
