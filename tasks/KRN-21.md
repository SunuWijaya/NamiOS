# KRN-21: Keep the clock across reboots on any phone: save the RTC offset in the kernel

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/KRN-21` (worktree `~/wt27/KRN-21`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (installed phones start in January 1970 on every boot: heavy `dasd` load and a wrong clock until there is network) / 3/5 |
| Phone use | light (two or three RAM boots, one of them without network) |
| Owner needed | no |
| Depends on | SYS-44 (`core/nami_rtc.{h,c}` and `nami_rtc_ops`) |
| Related | DSP-05 (`sweetrtcoff`), USR-18 (post-boot CPU), SYS-44 (provides `core/nami_rtc.{h,c}` & `nami_rtc_ops`), PWR-21 (battery record) |
| Learnings | `perf` (L14), `power`, `apfs`, `kernel` |
| Visual check | no |
| Kernel changes | commits on `task/KRN-21` in `xnu/src` (`core/nami_rtc.c` / `core/nami_rtc_offset.c`; no `NamiPlatformExpert.cpp` or driver changes needed once `SYS-44` lands; new switch `nami.power.<leaf>` only if needed for an A/B) |

## Problem

The PM8150 clock chip cannot be written; it counts seconds from its last reset. Real time = chip + an offset, and the only
source of the offset is boot-arg `sweetrtcoff`. `tools/agent/mkimage.py` adds it from the maintainer's own klogs; the
installer does not, and could not know the value for somebody else's phone. `setGMTTimeOfDay()` logs the offset and drops it
("not kept").

Without it a boot starts in 1970 until `timed` has network time (5-10 min in DSP-05's boots), and the 56-year jump kept
`dasd` at 57-81% CPU for over 20 minutes (`perf` L14: idle cpu_avg 22.7 -> 14.6% with the offset). Without network the clock stays
wrong. Seen on the maintainer's phone without the boot-arg; on other phones it follows from the code.

CowiOS solves this with a userland daemon (`cowios/apps/time/cowtime.c`, github.com/mubixbyte/cowios). Do it in the kernel
here: no userland change, and the clock is right before launchd starts.

## Goal

After the clock has been right once, every later boot starts with the right time, on any phone and without network.

## Steps

1. Read `perf` L14 and `clock.c` (`clock_set_calendar_microtime`, `clock_initialize_calendar`).
2. Save: hook `core/nami_rtc.c`'s `set` path (called by `NamiPlatformExpert::setGMTTimeOfDay` via `PESetUTCTimeOfDay` from
   `clock.c:828`). If the registered `nami_rtc_ops` provides a non-NULL `write_seconds` callback (writable RTC on future
   Exynos/Tensor/MediaTek boards) and it succeeds, hardware holds the time directly; otherwise (read-only RTC such as PM8150
   with `NAMI_RTC_FLAG_READONLY`, or write error) keep the offset and the chip value it was taken at in one small file under
   `/private/var/local/`. Because `PESetUTCTimeOfDay` runs while the calendar is being set, do the file write later, from a
   thread call. Write only if the offset moved by more than 2 s; temp file, sync, rename. `core/nami_passcode.c` already writes
   a small file that way.
3. Restore: once root is mounted read/write and before launchd runs, read the hardware counter via `core/nami_rtc.c`
   (`nami_rtc_read_seconds()`), read the file, and set the calendar (skipping the file if the RTC is writable and already
   reports a valid epoch `>= 2026`). Refuse the file when the chip now reads less than the saved chip value (it was reset,
   the offset is worthless), or when the result is before 2026 or absurdly late. Decide and write down how it ranks against
   `sweetrtcoff` (suggestion: a valid file wins, the boot-arg is the fallback, as it can be older).
4. The spare battery-gauge bytes are not free: PWR-21's record is 2 x 11 bytes and fills 0xb1a5..0xb1ba.
5. Keep all offset persistence purely in `core/nami_rtc.c` (or `core/nami_rtc_offset.c`) on top of `SYS-44`'s `nami_rtc_ops`
   — zero PMIC/SPMI or `NamiPlatformExpert.cpp` hardware code in this task. Keep the klog line format
   `time set to T (RTC r, offset O)`: `mkimage.py` parses it.

## Done when

- **host-only:** a unit test covers the checks in step 3 (missing, damaged, stale file, chip reset).
- **verified (userland):** booted with `MKIMAGE_RTCOFF=0`, network once, then rebooted with Wi-Fi off: `date -u` is right within
  a few seconds from the first process on, and no process has a decades-long etime.
- **verified (userland):** the first boot without a file behaves as today.

## Stop and report if

- Setting the clock between root mount and launchd upsets APFS or iOS timers (`mach_absolute_time` must not move).

## Result log
- 2026-12-28 05:40 KRN-21/antigravity [r27-sys46-2 (0E1C6067)]: studied SYS-44 nami_rtc.{h,c}, clock.c, bsd_init.c, apfs_rw.c, nami_passcode.c, and learnings (perf L14, apfs L3/L6/L12/L13, power L32, kernel L14/L26) / implementing offset persistence in core/nami_rtc.{h,c} and host unit tests
- 2026-12-28 05:42 KRN-21/antigravity [r27-sys46-2 (0E1C6067)]: implemented persistent RTC offset save/restore in core/nami_rtc.{h,c} + bsd_init.c hook + host unit tests (9/9 pass, audits clean) / building nodrivers + QEMU smoke + full xnu
- 2026-12-28 05:58 KRN-21/antigravity [r27-krn21-2 (5F585FA6)]: ready for review/merge on task/KRN-21 (8b05a89d): persistent read-only RTC offset save/restore in core/nami_rtc.{h,c} + 4-line bsd_init.c hook + tools/tests/test_krn21_rtc_offset.py. Host-only: 26/26 unit tests pass, QEMU virt smoke PASS (2.43s, 11/11 milestones, 0 panics), NAMI_NO_DRIVERS=1 + 17/17 kexts (abi=1) + full xnu-slot-0 built clean, layer-audit (call=0, deprecated=0, kpi=0, hw=5/5), check-nami-abi (46/46), build-device-kexts --all-devices --check-sync, xnu-diff-audit all PASS. Verified (userland) on Pixel 5 (r27-sys46-2 ufsroot=userdata base, zero sweetrtcoff): (1) Boot 1 r27-krn21-2 without file started in 1970 as today, timed synced at 48.896s and async thread_call wrote /private/var/local/nami-rtc-offset.v1 (NAMIRTC1 1797327776 1105654 1798433430) at 48.918s; (2) Boot 2 r27-krn21-3-off with Wi-Fi+cellular disabled (sweetwlank=0 sweetbb=0 sweetabp=0, en0/pdp_ip0 absent) restored UTC 1798433674 at 23.745s before launchd (abs_dt=119921 ticks ~5ms, mach_absolute_time untouched, panic 0, CRASH 0), date -u matched host UTC to the exact second (Mon Dec 28 04:55:34 UTC 2026), PID 1 launchd ELAPSED=01:00; (3) Boot 3 r27-krn21-2 restored normal Wi-Fi (192.168.1.90) + cellular (10.11.84.234) + 90Hz display, restored UTC at 23.919s (abs_dt=119547), timed at 46.866s hit <=2s deadband ('not rewritten'), left running on phone (undo: pa27 to-fastboot && pa27 boot r27-sys46-2; rm /private/var/local/nami-rtc-offset.v1). pa27 merge-check KRN-21 PASS.
- 2026-12-28 05:59 coordinator/antigravity [r27-krn21-2 (5F585FA6)]: merged: task/KRN-21 (8b05a89d) verified (userland) live on Pixel 5 (r27-krn21-2 + offline r27-krn21-3-off with MKIMAGE_RTCOFF=0: exact-second UTC restored before launchd, 0 panics) + 26/26 host tests + QEMU virt; merged into local main
