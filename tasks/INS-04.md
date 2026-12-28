# INS-04: Generalize installer for multi-device builds, firmware extraction, and boot v2/v3/v4 flashing

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/INS-04` (worktree `~/wt27/INS-04`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (unblocks end-to-end installer builds & RAM-boot/flashing for any device in `devices/<codename>/`, not just Pixel 5) / 3/5 |
| Phone use | none or light (host-only unit tests + dry-run builds across `redfin`, `bramble`, `sunfish`, `flame`, and a synthetic v4 non-Qualcomm device; optional Pixel 5 `ram-boot` smoke check) |
| Owner needed | no |
| Depends on | nothing (`INS-03`, `SYS-44`, `SYS-46`, `SYS-49` merged) |
| Related | INS-03, SYS-31, SYS-38, SYS-44, SYS-46, SYS-49, KRN-22 |
| Learnings | `build`, `boot`, `tooling` |
| Visual check | no |
| Kernel changes | none (`installer/`, `devices/*/device.toml`, `installer/tests/`) |

## Problem

`devices/<codename>/device.toml` + `kexts.toml` and `builder.py` already support `boot.img` v2/v3/v4 and `--device`, **but** the rest of `installer/` still hardcodes Pixel 5 (`redfin`) assumptions:

- `installer/device.py` checks `is_redfin = (dev == PIXEL_CODENAME)` instead of matching the selected `DeviceProfile.codename` (and aliases), and `ALLOWED_WRITE_PARTITIONS` omits `init_boot` / `init_boot_a` / `init_boot_b` / `vendor_boot` / `vendor_boot_a` / `vendor_boot_b` needed for Android 13+ v4 devices (Tensor/Exynos/Dimensity).
- `installer/catalog.py` and `installer/extract.py` hardcode `pixel_factory`, `pixel_device_unique`, `radio-redfin-*.img`, `image-redfin-*.zip`, and `bdwlan*redfin.bin` instead of reading firmware manifest / extraction rules from `devices/<codename>/` (or supporting generic pulled/bundled firmware packs for non-Pixel devices).
- `installer/builder.py` still passes `--pixel5-buttons` unconditionally when `buttons` is configured and assumes Pixel-specific `NamiMetal.bundle` / firmware layouts without checking `device.toml` declarations.

## Goal

Running `./installer/ios27-installer build --device <codename> ...` and `flash --device <codename> ...` works cleanly for any device declared under `devices/<codename>/` (starting with `redfin`, `bramble`, `sunfish`, `flame`, plus synthetic v4 non-Qualcomm fixtures) with zero `redfin` hardcoding in `installer/*.py`, while keeping Pixel 5 (`redfin`) 100% backward-compatible and preserving all firmware-partition safety guards.

## Steps

1. **Device-driven `installer/device.py`:**
   - Replace `is_redfin` / `PIXEL_CODENAME` checks with `target_codename` / `matched_device` loaded from `DeviceProfile` (`device.toml`), still refusing any mismatch before pull or write.
   - Derive allowed writable partitions per `DeviceProfile.boot_header_version` (e.g. `boot*`, `userdata`, `ios27`, plus `init_boot*`/`vendor_boot*` only when declared by a v4 device pack; **never** allow ABL/XBL/TZ/modem/persist/super/etc. — keep `FORBIDDEN_PARTITION_RE` strict).
   - Parameterize TWRP read-only pull paths from the device's firmware manifest instead of hardcoding `bdwlan*redfin.bin`.
2. **Device-driven firmware catalog & extraction (`installer/catalog.py`, `installer/extract.py`):**
   - Move Pixel 5–specific firmware filenames (`bdwlan-redfin.bin`, `radio-redfin-*.img`, `crbtfw32.tlv`, etc.) into a declarative schema in `devices/<codename>/device.toml` (or `devices/<codename>/firmware.toml`) with a clean generic fallback for devices that supply a pre-extracted `fw/` tree or non-Pixel factory/OTA archive.
   - Support optional `metal_bundle` / GPU plugin name in `device.toml` (defaulting to `NamiMetal.bundle`) so non-Adreno devices can package their own Metal plugin bundle (e.g., `ExynosMetal.bundle`) without editing installer code.
   - Rename internal `pixel_factory` / `pixel_device_unique` slot IDs or accept device-neutral aliases (`stock_firmware` / `device_unique_fw`) while keeping backward compatibility with existing `redfin` configs/tests.
3. **Boot v2/v3/v4 flash & TWRP packaging (`installer/builder.py`, `installer/cli.py`):**
   - Wire `--device <codename>` consistently through `probe`, `pull`, `build`, `flash`, and `report`.
   - Ensure v4 builds emit and flash/ram-boot the right artifacts (`boot.img` + `init_boot.img` / `vendor_boot.img` where configured) and validate TWRP `update-binary` slot reset (`bootctl`) safely when `bootctl` is absent.
4. **Tests & docs:**
   - Expand `installer/tests/test_installer.py` to test `redfin` (regression), `bramble`/`sunfish`/`flame`, and a synthetic v4 non-Qualcomm device (wrong-device refusal, forbidden-partition refusal, v4 artifact emission, custom firmware manifest & Metal bundle).
   - Update `installer/README.md` and `docs/porting-to-your-device.md` with the generic multi-device installer workflow.

## Done when

- **host-only:** `pytest installer/tests/` passes across `redfin`, sibling Snapdragons (`bramble`, `sunfish`, `flame`), and a synthetic v4 non-Qualcomm fixture; zero `redfin`-specific hardcodes remain in `installer/{device,extract,catalog,builder,cli}.py`; `redfin` output remains compatible.
- **verified (driver/userland, optional):** `redfin` installer build dry-run matches expected cmdline/payload structure (`sweetrebootfb=0`, `KEXTS-MANIFEST.json`).

## Stop and report if

- Any change would weaken `FORBIDDEN_PARTITION_RE` or allow flashing firmware partitions (`abl`, `xbl`, `tz`, `modem`, `persist`, etc.).
- Existing `redfin` installer workflows or `SYS-49` release-build checks break.

## Result log
