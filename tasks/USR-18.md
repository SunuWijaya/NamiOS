# USR-18: Audit and resolve stubbed/missing Apple services driving post-boot daemon CPU and retry storms

| | |
|---|---|
| State | done |
| Owner | USR-18/antigravity |
| Branch | `task/USR-18` (worktree `~/wt27/USR-18`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (cuts the 2–4 min post-boot 50–73% A55 E-core CPU storm and 80–84 °C thermal level 2 throttling caused by stock daemons retrying missing/stubbed Apple hardware, IOKit, Gestalt, or cloud/FairPlay services, improving early-boot responsiveness and battery life) / 3/5 |
| Phone use | medium (cold-boot `oslog` / `sweet-cpu` / `klog` profiling of top post-boot daemons, iterative kernel/DT/IOKit/shim fixes, cold-boot A/B comparison of cumulative daemon CPU and peak temperature) |
| Owner needed | no (unless any fix would require a stock iOS userland change, which requires explicit owner approval) |
| Depends on | `SYS-09` (done — `namifpcd` 5 s storm removed so Apple daemons are now cleanly isolated), `GPU-56` (done) |
| Related | `USR-17`, `USR-13`, `KRN-19`, `KRN-20`, `PWR-03` |
| Learnings | `userland`, `perf`, `stability`, `swfp`, `power` |
| Visual check | no |
| Kernel changes | commits on `task/USR-18` in `xnu/src` (device-tree properties, IOKit stubs/services, sysctls/entitlements/MobileGestalt presentation as needed; **never** modify stock Apple userland plists/binaries without owner approval) |

## Problem

Cold-boot CPU profiling on `r27-sys09-2` (`t = 0..330 s`, after `GPU-56` shader caching and the `SYS-09` `namifpcd` fix) shows that while steady-state idle settles to **~5.1% CPU / 48.4 °C**, the first **3–4 minutes after boot** saturate all 6 Cortex-A55 E-cores at **50–73% busy**, driving the SoC to **83.3 °C (thermal level 2, capping the 2 A76 P-cores to 1.8 GHz)** and degrading early-boot keyboard/Spotlight/wallpaper responsiveness.

Top cumulative CPU consumers observed during `t = 0..330 s` on `r27-sys09-2`:
- `nsurlsessiond`: **71.5 s**
- `modelcatalogd`: **32.9 s** (Apple Intelligence / ML model catalog polling without ANE)
- `mobileassetd`: **28.4 s** (OTA/system asset catalog checks & retries)
- `chronod`: **24.0 s** (widget timeline/reload work; see also `USR-17`)
- `dasd`: **23.1 s** (Duet Activity Scheduler policy/scoring)
- `locationd`: **18.8 s**
- `amsengagementd`: **15.4 s** (Apple Media Services / engagement retry/auth loops)
- `searchd`: **14.8 s** (Spotlight indexing)
- `biomed`: **13.6 s** (Biome streams / duet telemetry)

While part of this wall-clock duration is simply Cortex-A55 E-core IPC relative to Apple silicon E-cores running normal one-time post-boot housekeeping, a substantial share comes from daemons hitting **stubbed or missing Apple services** — missing IOKit drivers/selectors, missing device-tree / MobileGestalt capabilities (e.g. ANE, SEP/FairPlay Absinthe, hardware crypto/attestation), failed XPC lookups for dropped/unbooted Apple daemons, or repeated TLS/cloud/asset retry loops that back off only after burning tens of seconds of CPU.

## Goal

1. Build a complete, evidence-backed inventory of **stubbed or missing Apple services** on Pixel 5 iOS 27.3 (`24C69`) that cause post-boot daemons to spin, retry, error-loop, or crash.
2. Separate normal one-time iOS housekeeping from avoidable failure/retry loops.
3. Fix the highest-impact root causes **strictly on the kernel / device-tree / IOKit / non-invasive presentation side** (honoring `AGENTS.md`: *kernel only, never modify stock Apple userland plists, preferences, caches, or binaries without asking the owner first*).
4. Measurably reduce post-boot E-core saturation, total `t = 0..330 s` daemon CPU time, and thermal level 2 excursions without breaking any working iOS feature (App Store, Apple Account, Spotlight, widgets, notifications, location, cellular).

## Steps

1. **Inventory stubbed/missing services on current `main` (live cold-boot capture):**
   - Capture one clean cold boot (`t = 0..360 s`) collecting per-process cumulative CPU snapshots (at `t = 60, 120, 180, 240, 300, 360 s`), `oslog` errors/faults for the top 10 daemons (`nsurlsessiond`, `modelcatalogd`, `mobileassetd`, `chronod`, `dasd`, `locationd`, `amsengagementd`, `searchd`, `biomed`, `duetexpertd`), `SWEET` IOKit unsupported-selector / missing-service klog lines, and any respawned/exited daemons (`SWEET EXIT`).
   - Cross-reference against `tools/ios27root/gen-launchd-plist.py` (which daemons are intentionally omitted from rootfs) and existing kernel stubs (`SweetKeyStore`, `SweetFPKext`, `SweetAppleKeyStore`/SEP, `IOUserClient` stubs, DT properties).
   - Produce a ranked table in the task `Result log` classifying each daemon's post-boot CPU into: (a) genuine retry/error loop against a missing/stubbed service, (b) missing DT/Gestalt capability causing futile work (e.g. `modelcatalogd` probing unavailable ANE/Siri assets), or (c) normal one-time iOS housekeeping.
2. **Design and implement kernel/DT/IOKit fixes for ranked Category (a) & (b) items:**
   - For missing IOKit selectors / properties / capabilities causing retry loops: return clean, spec-accurate `IOReturn` codes or accurate non-capable DT/IOKit properties (so daemons cleanly skip unsupported hardware paths like ANE/Absinthe instead of retrying or crashing).
   - For any dropped Apple service whose absence causes an active client daemon to spin on XPC reconnects: evaluate whether supplying the missing kernel prerequisite allows the stock daemon to run cleanly, or document the exact userland tradeoff for the owner before touching anything outside the kernel.
   - Keep `python3 tools/xnu-diff-audit.py --check` passing and all Apple-file edits thin and guarded.
3. **Cold-boot A/B verification:**
   - Measure cold-boot `t = 0..330 s` cumulative CPU per daemon, peak SoC temperature, time spent in thermal level >= 2, and time-to-idle (<10% CPU) before vs. after fixes.
   - Verify no regressions in Apple Account, App Store downloads, Spotlight, widgets, location, Wi-Fi, cellular, or notifications.

## Done when

- **verified (driver):**
  - Clean inventory of all stubbed/missing Apple services causing daemon retries/errors is recorded in the Result log and key mechanisms are added to `docs/learnings/userland.md` (`pa27 learn`).
  - Kernel builds cleanly with `python3 tools/xnu-diff-audit.py --check` passing; >=5 min clean uptime (`panic 0`, `CRASH 0`).
- **verified (userland):**
  - Measurable reduction in post-boot (`t = 0..330 s`) cumulative daemon CPU and/or peak thermal throttling on cold boot, with no regressions to working iOS services (App Store, Spotlight, widgets, location, cellular, Wi-Fi).

## Stop and report if

- Silencing a major CPU consumer (e.g. `modelcatalogd` or `amsengagementd`) cannot be achieved cleanly through kernel/DT/IOKit presentation and would require disabling or modifying a stock iOS `launchd` plist or userland binary — ask the owner explicitly before making any userland change.
- A daemon's retry loop is caused by Apple server-side auth (e.g. FairPlay Absinthe/SEP attestation) that cannot be satisfied without real SEP hardware — document the exact failure chain and stop rather than spoofing blindly.

## Audit inventory & A/B results (2026-12-28)

### Ranked post-boot daemon inventory (`r27-krn19-1` baseline cold boot, `t = 0..360 s`)

| Rank | Daemon | Baseline CPU (`r27-krn19-1`) | Category | Observed mechanism (`oslog`/`klog`/RE) | Action taken |
|---:|---|---:|---|---|---|
| 1 | `nsurlsessiond` | **62.2 s** | **(a) Stub/missing kernel ABI (2 bugs)** | (1) `sub_10003781c` called `fsctl(..., 0xc0304a6f, ...)` (`APFSIOC_MARK_PURGEABLE_EXT`, 48 B) on 23,546 files in `Downloads/com.apple.MobileAsset.DownloadService/`; `apfs_rw_ioctl()` returned `ENOTTY` (25) instead of `0` (or `ENOTSUP`), emitting **23,544 `os_log_error`s** in 38 s. (2) `sub_10007a9f0` checked `SecTaskGetValidationCategory() == 1` (`CS_VALIDATION_CATEGORY_PLATFORM`); `nami_amfi.c` never set `csb_validation_category` (stayed `0`), so `nsurlsessiond` rejected `mobileassetd`'s `SZExtractor` (**29x**), retrying **25+** downloads/boot and accumulating the 23,546 files. | **Fixed in kernel** (`apfs_rw.c`, `nami_amfi.c`) |
| 2 | `chronod` | **28.3 s** | **(b)/(c) No HW HEIC tile encoder + housekeeping** | **145x** `CMPhotoCompressionSessionAddImage: -12782 (codec: 'hvc1')` -> `finalizeDestination:4696` (no `AppleAVE` hardware tile encoder for widget icon HEIC caching); 1x early-boot `query_displays` `SIGABRT` (`userland L50`, tracked in `USR-17`); normal widget timeline reloads. | Documented (no userland edit) |
| 3 | `dasd` | **21.8 s** | **(a) Missing IOKit prop + denied priv** | (1) `+[_DASBatteryTemperatureReader maxBatteryTemperatureAcrossPacks]` (`0x100069f10`) reads `AppleSmartBatteryPack` `BatteryData[@"VirtualTemperature"]` (centi-°C, `>= 0xdac` = 35.00 °C), absent from `NamiBatteryPack.cpp` -> **2,510x** `VirtualTemperature unavailable` + **68x** `Unable to get valid battery temperature`. (2) `nami_amfi.c` denied `PRIV_GLOBAL_PROC_INFO` (1002) despite `com.apple.private.kernel.global-proc-info` -> **41x** `Failed to obtain process name: Operation not permitted`. (3) **10x** `memorystatus_control(20, 0, 2)` -> `EINVAL` (`!CONFIG_FREEZE`, negligible). | **Fixed in kernel** (`NamiBatteryPack.cpp`, `nami_amfi.c`) |
| 4 | `locationd` | **21.4 s** | **(b)/(c) Minor missing sysctl + no AOP + housekeeping** | **42x** `Failed to configure motion coprocessor` (no Apple AOP); **40x** `WifiMgr LQM rssi value is null` (pre-association); **30x** `no mib to monotonic clock conversion` (`kern.monotonicclock`, low CPU). GNSS QMI (`CLEurekaController`) healthy. | Documented (low impact) |
| 5 | `mobileassetd` | **20.9 s** | **(a) Downstream of `nsurlsessiond` `SZExtractor` bug** | **28x** `Info plist does not exist` / `Failed to decrypt asset content` because `nsurlsessiond` stripped `SZExtractor`; 1x `spaceattributiond` XPC `4099` (intentionally dropped in `gen-launchd-plist.py`). | **Fixed via `nami_amfi.c`** (`28 -> 2`) |
| 6 | `PosterBoard` | **20.0 s** (143.9 s prior boot) | **(a) Missing APFS `fsctl` + (c) wallpaper store** | **63x** `pf: failed to mark subdirectory ... as purgable` + **21x** `PRUpdatingService: failed to mark vended trash ... as purgable` (`PosterFoundation` `pf_setPurgable:afterDate:error:` `0x1c78c8358` calling `fsctl 0xc0304a6f` -> `ENOTTY`). | **Fixed in kernel** (`apfs_rw.c`, `84 -> 0`) |
| 7 | `modelcatalogd` | **19.6 s** (46.5 s once UAF assets unlocked, idle by `t=120 s`) | **(c) Stock UAF catalog indexing on E-cores** | `HasAppleNeuralEngine = false` and `DeviceSupportsGenerativeModelSystems = false` are already accurately reported via MobileGestalt. `modelcatalogd` indexes non-AI `UnifiedAssetFramework` catalogs (Siri, Handwriting, Visual, FM.Overrides); after `CS_VALIDATION_CATEGORY_PLATFORM` unlocked `mobileassetd`, `FM.Overrides` locked cleanly and `modelcatalogd` went completely idle by `t = 120 s`. Silencing it further would require modifying stock launchd/userland (out of scope without owner approval). | Documented for owner |
| 8 | `metrickitd` | **16.8 s** | **(c) One-time post-boot crash-report unarchive** | 4x `NSCocoaErrorDomain 260` (missing hang/spin tracer dirs) + one-time `Unarchived report crash data` pass; idle after `t = 180 s`. | Normal housekeeping |
| 9 | `biomed` | **14.2 s** | **(c) One-time Biome stream init** | Normal stream mmap/subscription replay on boot (`35x` `ENOENT` on empty streams). | Normal housekeeping |
| 10 | `searchd` | **14.1 s** | **(a) Missing APFS dir-stats `fsctl` + (c) indexing** | **6x** `failed to set dir stats err 25` (`SpotlightDaemon` `_set_dir_stats` `0x248f0c34c` calling `fsctl 0xc1104a71` -> `ENOTTY`); 2x `corespotlight.receiver.*` XPC `4099` one-shot. | **Fixed in kernel** (`apfs_rw.c`, `6/6 ok`) |
| 11 | `duetexpertd` / `routined` / `replicatord` | **9.0 / 11.9 / 8.6 s** | **(c) One-time post-boot housekeeping** | Biome/CoreRoutine/IDS startup passes; settle cleanly to 0% idle. | Normal housekeeping |
| 12 | `amsengagementd` | **7.0 s** | **(c) Normal AMS startup** | Standard TLS/QUIC bag check + 4x one-shot bootstrap lookup misses; no retry storm. | Normal housekeeping |
| 13 | `ReportCrash` / `SiriAUSP` / `MauiAUSP` / `KonaSynthesizer` | **6.7 s** | **(c) Boot CPU starvation + `osanalyticshelper` dropped** | `axassetsd` speech extensions hit 5 s `extension check-in timeout` during peak boot CPU saturation (succeed once CPU eases); `ReportCrashService` `osanalyticshelper` `4099` documented in `userland L83`. | Documented |

### Kernel changes implemented (`task/USR-18`, commit `0d859cae` — 0 userland edits, 0 modified Apple stock files)

1. `xnu/src/bsd/kern/nami_amfi.c`:
   - Call `csblob_set_validation_category(cs_blob, CS_VALIDATION_CATEGORY_PLATFORM)` alongside `*cs_flags |= CS_PLATFORM_BINARY` in `sweet_amfi_vnode_check_signature()` (exported in `xnu/src/config/Private.exports`; `NamiAMFI.kext` verified at `abi=1`).
   - Grant `PRIV_GLOBAL_PROC_INFO` (1002) in `sweet_sandbox_priv_grant()` to processes holding `com.apple.private.kernel.global-proc-info`.
2. `xnu/src/bsd/miscfs/apfs/apfs_rw.c`:
   - Handle `RW_APFSIOC_MARK_PURGEABLE_EXT` (`_IOWR('J', 111, struct rw_apfs_purgeable_ext)` = `0xc0304a6f`) and `RW_APFSIOC_DIR_STATS_OP` (`_IOWR('J', 113, struct rw_apfs_dir_stats_op)` = `0xc1104a71`) cleanly in `apfs_rw_ioctl()`.
3. `xnu/src/iokit/Kernel/arm/nami/NamiBatteryPack.cpp`:
   - Publish `VirtualTemperature` (centi-°C) alongside `Temperature` in `AppleSmartBatteryPack::update()`'s `BatteryData` dictionary.

### Cold-boot A/B comparison on Pixel 5 (`t = 0..330 s`, `ufsroot=userdata`)

- **Baseline:** `r27-krn19-1` (`2E8CF566`, `boottime 1798435767`)
- **Run 1 (`r27-usr18-1`, `4F42FF28`, `boottime 1798437327`):** first boot after `CS_VALIDATION_CATEGORY_PLATFORM` fix; unlocked `STExtractionService` (`75.7 s`) to drain the one-time MobileAsset backlog (`lvl>=1` dropped `47 s -> 18 s`, `lvl>=2` `17 s -> 11 s`, `panic 0`, `CRASH 0`).
- **Run 2 (`r27-usr18-1`, `4F42FF28`, `boottime 1798437902`):** steady-state cold boot after backlog drain (`panic 0`, `CRASH 0`, `>6 min` clean uptime, idle `3.4% CPU` / `50.1 °C`).

| Metric (`t = 0..330 s`) | Baseline `r27-krn19-1` | `r27-usr18-1` (Run 2 steady) | Delta |
|---|---:|---:|---:|
| `nsurlsessiond` cumulative CPU | 62.22 s | **17.47 s** | **-72% (-44.8 s)** |
| `chronod` cumulative CPU | 28.30 s | **22.14 s** | **-22% (-6.2 s)** |
| `dasd` cumulative CPU | 21.79 s | **16.98 s** | **-22% (-4.8 s)** |
| `PosterBoard` cumulative CPU | 19.96 s | **14.83 s** | **-26% (-5.1 s)** |
| `searchd` cumulative CPU | 14.06 s | **10.93 s** | **-22% (-3.1 s)** |
| `locationd` cumulative CPU | 21.41 s | **18.32 s** | **-14% (-3.1 s)** |
| `mobileassetd` cumulative CPU | 20.89 s | **18.57 s** | **-11% (-2.3 s)** |
| `biomed` cumulative CPU | 14.23 s | **12.23 s** | **-14% (-2.0 s)** |
| Avg total CPU (`0..330 s`) | 35.1% | **29.9%** | **-5.2 pp (-15%)** |
| Avg A55 E-core busy (`0..330 s`) | 37.5% | **31.4%** | **-6.1 pp (-16%)** |
| Time to idle (`<10%` 10 s avg) | 186.5 s | **177.5 s** | **-9.0 s** |
| Thermal `lvl >= 1` time (`0..330 s`) | 47 s | **40 s** (Run 1: 18 s) | **-7 s (-15%)** |
| Peak SoC temp (`0..330 s`) | 80.3 °C | **80.0 °C** | **-0.3 °C** |
| `nsurlsessiond` `CacheDelete` `ENOTTY` errors | 23,544 | **0** | **-100%** |
| `nsurlsessiond` `SZExtractor` platform rejects | 29 | **0** | **-100%** |
| `mobileassetd` decrypt/Info.plist errors | 28 | **2** | **-93%** |
| `dasd` `VirtualTemperature` errors | 2,510 | **0** | **-100%** |
| `dasd` `valid battery temperature` errors | 68 | **0** | **-100%** |
| `dasd` `obtain process name` `EPERM` errors | 41 | **0** | **-100%** |
| `PosterBoard` `purgable` `ENOTTY` errors | 84 | **0** | **-100%** |
| `searchd` `dir stats` `ENOTTY` errors | 6 | **0** (6/6 ok) | **-100%** |

## Result log

- 2026-12-26: Created from `r27-sys09-2` cold-boot daemon CPU audit (`nsurlsessiond` 71.5 s, `modelcatalogd` 32.9 s, `mobileassetd` 28.4 s, `chronod` 24.0 s, `dasd` 23.1 s, `locationd` 18.8 s, `amsengagementd` 15.4 s, `searchd` 14.8 s, `biomed` 13.6 s driving 50–73% E-core load and 83.3 °C thermal level 2 for 3–4 min post-boot).
- 2026-12-28 06:27 USR-18/antigravity [r27-krn19-1 (2E8CF566)]: Started USR-18 on task/USR-18 (from main 64bd6c58, phone on r27-krn19-1). Read learnings: userland L1-L83, swfp L1-L9, stability L6-L8, perf L66-L68, power L32-L34. Next: clean cold-boot baseline capture (t=0..360s) on r27-krn19-1 and oslog/klog/stub audit.
- 2026-12-28 07:12 USR-18/antigravity [r27-usr18-1 (4F42FF28)]: Ready for review/merge on task/USR-18 (0d859cae + docs): verified (userland) on r27-usr18-1 (4F42FF28, >6 min clean uptime, panic 0, CRASH 0, 0 userland edits). Fixes: (1) nami_amfi.c CS_VALIDATION_CATEGORY_PLATFORM (nsurlsessiond SZExtractor rejects 29->0, mobileassetd decrypt fails 28->2) + PRIV_GLOBAL_PROC_INFO by com.apple.private.kernel.global-proc-info entitlement (dasd proc_name EPERM 41->0); (2) apfs_rw.c fsctl 0xc0304a6f + 0xc1104a71 (nsurlsessiond CacheDelete ENOTTY 23,544->0, PosterBoard purgable 84->0, searchd dir stats 6->0); (3) NamiBatteryPack.cpp VirtualTemperature (dasd 2,510+68->0). Steady-state cold-boot A/B (t=0..330s): nsurlsessiond 62.2s->17.5s (-72%), avg CPU 35.1%->29.9%, E-core busy 37.5%->31.4%, time-to-idle 186.5s->177.5s, thermal lvl>=1 47s->40s. Host: NAMI_NO_DRIVERS=1 + 17 kexts abi=1 + QEMU virt PASS (2.48s) + layer-audit (deprecated 0) + check-nami-abi + xnu-diff-audit PASS; merge-check OK. Left r27-usr18-1 running awake in iOS (undo: pa27 to-fastboot && pa27 boot r27-krn19-1).
- 2026-12-28 07:14 coordinator/antigravity [r27-usr18-1 (4F42FF28)]: merged: task/USR-18 (e623a09c) verified (userland) live on Pixel 5 (r27-usr18-1: nsurlsessiond -72%, CacheDelete errors 23,544->0, VirtualTemperature 2,510->0, total CPU -15%, >7.9 min 0 panics) + QEMU virt + all audits; merged into local main
