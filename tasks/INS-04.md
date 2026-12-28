# INS-04: Generalize the self-contained installer, kext manager, and firmware extraction for multi-device support

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/INS-04` (worktree `~/wt27/INS-04`) |
| Priority | tier 2 of 4 (after `INS-06` merges; coordinates with `SYS-54`) |
| Value / complexity | 5/5 (turns the self-contained Windows/macOS/Linux installer app + kext swapper from Pixel 5-only into a true multi-device tool for any phone in `devices/<codename>/`) / 3/5 |
| Phone use | none or light (host-only unit/engine/selftest suites across `redfin`, `bramble`, `sunfish`, `flame`, and a synthetic v4 non-Qualcomm device; optional Pixel 5 `ram-boot` + `SYS-54` USB kext-query smoke check) |
| Owner needed | no |
| Depends on | `INS-06` (must merge to `main` first so `INS-04` builds on the pure-Python cross-platform engine, desktop UI, and kext manager); `INS-03`, `SYS-44`, `SYS-46`, `SYS-49`, `SYS-51`, `SYS-52`, `SYS-53`, `KRN-22` already merged |
| Related | INS-03, INS-05, INS-06, SYS-44, SYS-46, SYS-49, SYS-52, SYS-53, SYS-54, KRN-22 |
| Learnings | `build`, `boot`, `tooling`, `usb` |
| Visual check | no |
| Kernel changes | none (`installer/`, `devices/*/device.toml`, `installer/tests/`) |

## Problem

`INS-05` + `INS-06` delivered the GitHub Pages phone picker, the pure-Python cross-platform installer engine (`aea.py`, `apfs.py`, `ext4.py`, `fat.py`, `bootimg.py`, `rootfs.py`, `namitool`), the standalone Windows/macOS/Linux desktop app (`packaging/`), and the kext manager / swapper (`kexts.py`, `phone.py` for `SYS-54`), while `SYS-53` added `kexts/data/` data-profile kexts. Several modules already handle non-`redfin` metadata (`releases.py`, `bootimg.py` v0–v4, `kexts.py`, `device.py`'s `matches_device`), **but** key pieces of `installer/` remain locked to Pixel 5 (`redfin`):

- **Desktop UI & `server.py` are locked to import-time `ACTIVE_DEVICE` (`redfin`):** `installer/server.py` uses module-level `ACTIVE_DEVICE` for `/api/device`, `/api/release`, `/api/pull-device`, `/api/build`, `/api/flash`, and `read_boot_image()`. There is no runtime phone picker in `installer/web/` (and `packaging/` must bundle all `devices/*/` definitions).
- **Hardcoded Pixel 5 firmware extraction & TWRP pull:** `installer/catalog.py`, `installer/extract.py`, and `installer/device.py` (`pull_from_device`) hardcode `bdwlan*redfin.bin`, `radio-redfin-*.img`, `image-redfin-*.zip`, `pixel_factory`, and `pixel_device_unique` instead of reading declarative firmware rules from `devices/<codename>/` (or accepting generic pre-extracted `fw/` trees / non-Pixel stock archives).
- **Static write-partition allowlist & Metal bundle assumption:** `installer/device.py` hardcodes `ALLOWED_WRITE_PARTITIONS = {"boot", "boot_a", "boot_b", "userdata", "ios27"}` without v4 `init_boot*` / `vendor_boot*` support for Android 13+ devices (Tensor/Exynos/Dimensity), and `oss_pack.py` / `builder.py` assume `NamiMetal.bundle` unconditionally rather than reading an optional `metal_bundle` from `device.toml` (e.g., for future `ExynosMetal.bundle` / `MaliMetal.bundle`).
- **Kext swapper & USB query (`SYS-54`) multi-device plumbing:** When `phone.ask()` (UDP 5142) returns `device=<codename>` (or a user opens a non-`redfin` boot image in the kext manager), the UI/server should seamlessly switch/match that device's release kext pack, `kexts/data/` data-profile kexts (`SYS-53`), and v2/v3/v4 boot-image layout.

## Goal

Both the CLI (`./installer/ios27-installer ... --device <codename>`) and the standalone Windows/macOS/Linux desktop app (`installer/packaging/`) work end-to-end — building, firmware extraction/pulling, RAM-booting, flashing, and USB kext swapping (`SYS-54`) — for any device declared under `devices/<codename>/` (`redfin`, `bramble`, `sunfish`, `flame`, plus synthetic v4 non-Qualcomm fixtures), with zero `redfin` hardcoding in `installer/*.py` while keeping Pixel 5 100% backward-compatible and preserving every firmware-partition safety guard.

## Steps

1. **Dynamic device selection in `server.py`, `installer/web/`, and `packaging/`:**
   - Replace module-global `ACTIVE_DEVICE` reads in `installer/server.py` with per-session selected `DeviceProfile` (`GET /api/devices` listing `devices/*/device.toml`, `POST /api/device/select`).
   - Add a phone picker to `installer/web/` (`index.html` + `app.js`) that auto-detects and offers the connected phone's codename from `probe_device()` (fastboot/TWRP/ADB) or `phone.ask()` (`SYS-54` UDP 5142 `device=<codename>`), and updates release downloads (`releases.py`), community kexts, build slots, and kext-manager matching dynamically.
   - Verify `installer/packaging/build.py` bundles all `devices/*/` manifests into the standalone Windows/macOS/Linux builds.
2. **Device-driven firmware catalog, extraction, and TWRP pull (`catalog.py`, `extract.py`, `device.py`, `oss_pack.py`):**
   - Move Pixel 5–specific firmware patterns (`bdwlan*redfin.bin`, `radio-redfin-*.img`, `image-redfin-*.zip`, `crbtfw32.tlv`, etc.) into a declarative schema in `devices/<codename>/device.toml` (or `devices/<codename>/firmware.toml`), with a clean generic path for pre-extracted `fw/` directories and non-Pixel stock archives.
   - Update `pull_from_device()` in `installer/device.py` to read pull rules from the selected device profile instead of hardcoding `bdwlan*redfin.bin`.
   - Support optional `metal_bundle` in `device.toml` (defaulting to `NamiMetal.bundle`) across `oss_pack.py` and `builder.py` so non-Adreno devices can package their own Metal plugin bundle without editing installer code.
   - Support device-neutral slot aliases (`stock_firmware` / `device_unique_fw`) while keeping backward compatibility with `pixel_factory` / `pixel_device_unique`.
3. **Boot v2/v3/v4 flashing & kext-swapper generalization (`device.py`, `bootimg.py`, `kexts.py`, `builder.py`, `twrp.py`, `cli.py`):**
   - Derive writable partitions per `DeviceProfile` (`boot*`, `userdata`, `ios27`, plus `init_boot*` / `vendor_boot*` only when declared by a v4 device pack); keep `FORBIDDEN_PARTITION_RE` strictly rejecting ABL/XBL/TZ/modem/persist/super/etc.
   - Remove remaining `is_redfin` / `PIXEL_CODENAME` hardcodes in `device.py` (keep `redfin` as default fallback) and wire `--device <codename>` cleanly through every CLI subcommand (`probe`, `pull`, `build`, `flash`, `report`).
   - Ensure `kexts.py` + `bootimg.py` + `read_boot_image()` + `flash_boot_image()` cleanly handle v2/v3/v4 images, `kexts/data/` profile kexts (`SYS-53`), `ab_backend` (`SYS-52`), and `SYS-54` `phone.ask()` responses for any device codename.
   - Keep TWRP `update-binary` slot reset (`bootctl`) safely best-effort when a device's TWRP lacks `bootctl`.
4. **Tests, self-test & docs:**
   - Expand `installer/tests/test_installer.py` and `installer/tests/test_engine.py` (plus `installer/selftest.py`) across `redfin` (regression), sibling Snapdragons (`bramble`, `sunfish`, `flame`), and a synthetic v4 non-Qualcomm device: wrong-device refusal, forbidden-partition refusal, dynamic UI `/api/devices` switching, v4 artifact emission & kext-swapper roundtrip, custom firmware manifest & `metal_bundle`, and `SYS-54` `phone.ask()` non-`redfin` matching.
   - Update `installer/README.md` and `docs/porting-to-your-device.md`.

## Done when

- **host-only:** `pytest installer/tests/` and `installer/selftest.py` pass across `redfin`, `bramble`/`sunfish`/`flame`, and a synthetic v4 non-Qualcomm fixture; zero `redfin`-specific hardcodes remain in `installer/{device,extract,catalog,builder,cli,server,kexts,oss_pack}.py`; desktop UI switches devices cleanly and packages all `devices/*/`.
- **verified (driver/userland, optional):** `redfin` build & kext-swapper dry-run (and `SYS-54` `phone.ask()` if merged) pass with zero regression against `INS-06`.

## Stop and report if

- `INS-06` has not yet merged to `main` (do not start `INS-04` before `INS-06` merges, to avoid massive rebase conflicts across `installer/`).
- Any change would weaken `FORBIDDEN_PARTITION_RE` or allow flashing firmware partitions (`abl`, `xbl`, `tz`, `modem`, `persist`, etc.).
- Existing `redfin` installer builds, `INS-06`'s cross-platform self-test, or `SYS-49`'s release-build checks break.

## Result log
