# NamiOS installer

Builds a NamiOS image from **your own** iOS 27.3 (`24C69`) and phone files, and puts it on your phone. It has a web page and a command
line, and does the same through both.

- **Phones:** the Google Pixel 5 (`redfin`) is the one that works. For the others in [`devices/`](../devices) the installer can build images,
  but nobody has started them yet. Choose one with `--device <codename>`.
- **No Apple, Google or Qualcomm files are included,** here or in the releases. You bring them, and everything is built on your
  computer.
- **Installing erases the partition you choose.** `userdata` holds everything in Android. Back it up first.

---

## Quick Start

### Option 1: web page (recommended)

```bash
./installer/ios27-installer ui
# or: python3 -m installer ui
```

This starts a local server on `http://127.0.0.1:8766` and opens the installer in your browser:
1. **Drag & drop** your proprietary files/folders (or link existing paths with zero copy).
2. *(Optional)* Connect your phone over USB (rooted Android or TWRP) and click **Pull Firmware & Calibration** to copy its firmware, sensor calibration and modem data. This only reads from the phone.
3. Pick **Single-Boot (`userdata`, recommended)** or **Dedicated Partition (`ios27`)** and click **Build Flashable Image**.
4. Flash via **TWRP** (`*-twrp.zip`), test safely in RAM (`fastboot boot`), or flash directly over USB.

### Option 2: command line

```bash
# 1. Print the exact list of files you need to get and where to put them
#    (for another phone, add --device <codename> to any command)
./installer/ios27-installer guide

# 2. Check your inputs folder, host tools, and free disk space
./installer/ios27-installer check --inputs ~/ios27-redfin-installer/inputs

# 2b. New phone: a small boot image without any Apple or vendor file. It shows the kernel's log; it cannot start iOS.
#     Guide: docs/porting-to-your-device.md
./installer/ios27-installer --device bramble build --bringup --output ~/ios27-redfin-installer/out-bramble
#     Phones with boot header v2 (flame, sunfish) also need the device tree you pulled from the phone:
./installer/ios27-installer --device flame build --bringup --dtb /tmp/flame.dtb --output ~/ios27-redfin-installer/out-flame
./installer/ios27-installer --device bramble flash --mode ram-boot --output ~/ios27-redfin-installer/out-bramble

# 3. (Optional) Copy firmware, calibration and modem data from your phone in TWRP. Only reads.
./installer/ios27-installer pull-device --out ~/ios27-redfin-installer/inputs/pixel5-pulled

# 4. Build the TWRP ZIP and boot.img (no root needed)
./installer/ios27-installer build --inputs ~/ios27-redfin-installer/inputs --output ~/ios27-redfin-installer/out
#    With a pack of driver kexts (a folder or an archive from a release):
./installer/ios27-installer build --inputs ~/ios27-redfin-installer/inputs --kexts ./namios-kexts-redfin-v27.3.tar.gz --output ~/ios27-redfin-installer/out

# 5. Safe RAM-only test boot (writes NOTHING to flash)
#    Note: the same boot.img sets sweetrebootfb=0 for normal installs, so Restart after a RAM test
#    boots whatever OS is currently in the phone's boot slot (not fastboot).
./installer/ios27-installer flash --mode ram-boot --output ~/ios27-redfin-installer/out

# 6. Copy the TWRP ZIP to your Pixel 5 in TWRP, or flash directly over USB
./installer/ios27-installer flash --mode push-twrp-zip --output ~/ios27-redfin-installer/out
# Or direct USB install (asks for confirmation; streams directly from the TWRP ZIP):
./installer/ios27-installer flash --mode flash-full --output ~/ios27-redfin-installer/out

# 7. Delete leftover work files (a build does this itself unless you pass --keep-work)
./installer/ios27-installer clean
```

Add `--dry-run` to `flash` to see what it would do without touching the phone.

> **Kexts and kernel must match.** A release's kexts belong to that release's base kernel. The installer checks the interface version and
> refuses a kext that does not fit.

### Munch (Xiaomi POCO F4 / Redmi K40S — experimental)

```sh
NAMI_DEVICE=munch ./installer/ios27-installer check --inputs ~/munch-inputs
NAMI_DEVICE=munch ./installer/ios27-installer build --inputs ~/munch-inputs \
  --output ~/munch-out --work ~/munch-work --size-gb 32 \
  --no-touchid --no-twrp-zip --keep-apfs --dtb /path/to/live-munch.dtb
```

Supply your own inputs locally (never committed):
- `~/munch-inputs/fw-munch/gpufw/` — `a650_gmu.bin`, `a650_sqe.fw`, `a650_zap.mdt`, `a650_zap.b02`
- `~/munch-inputs/fw-munch/fw/modem/bd_l11rgl.elf` (optional `fw/adsp*`, `hexagon/`, `fpc/` trees)
- the NamiOS OSS pack and the iOS 27.3 `iPhone12,3` (`24C69`) IPSW

The live munch DTB (`--dtb`) lives outside this repository and is never committed. This path outputs the raw
APFS rootfs and a header v1 (gzip + appended DTB, no AVB) boot image; there is no DSU writer yet, so it is not
yet installable or bootable to iOS userland. Host verification: the 32 GiB rootfs and boot image built on WSL
and the first XNU payload RAM boot reached BSD root mount (kernel log captured).

---

## What you need to bring

| File | Required? | Where to get it | What it provides |
|---|---|---|---|
| **iOS 27.3 IPSW (`iPhone12,3` / iPhone 11 Pro, build `24C69`)** | **Required** | Official Apple IPSW (`iPhone12,3,iPhone12,5_27.3_24C69_Restore.ipsw`) | OS rootfs, SystemOS & AppOS Cryptexes, `D421AP` DeviceTree |
| **Stock firmware for your phone** (Pixel 5 `redfin`) | **Required** | Official Google Pixel 5 factory image ZIP (`redfin-up1a.*-factory-*.zip`) from `developers.google.com/android/images#redfin`, **or** pull directly from your Pixel 5 via USB | Adreno 620 GPU, Hexagon ADSP, CS35L41 amps, WCN3990 Wi-Fi, WCN3998 BT, MPSS modem + 59 RFCs, IPA, VoLTE MCFG, Venus video, Camera ICP, FPC Touch ID TA, Sensors/ACDB |
| **Open-Source NamiOS Build Pack** | **Required** | A `namios-oss-*.tar.gz` from [Releases](https://github.com/DenialOfGravity/NamiOS/releases), **or** found by itself if you built NamiOS on this computer | `kernel.*.nami` (the kernel, for every phone), boot shim, `NamiMetal.bundle` (Mesa 25.0.7), RedwoodAudio, `NamiHaptics.dylib`, `NamiFPS.dylib`, `namictl`, `namifpcd`, iOS 27 shims, `bluetool`, shell/SSH tools, `pacstrip` |
| **Calibration and modem data of your own phone** | Recommended | Pull read-only from your own Pixel 5 in TWRP (`pull-device` / Web UI button) — cannot be downloaded | `modemst1`/`modemst2`/`fsg`/`fsc` (IMEI & cellular NV), `/persist/sensors` factory calibration, `/persist/data` (QSEE), `soc0` |
| **iOS 27.3 Touch ID IPSW (`iPhone14,6` / iPhone SE 3rd gen, `24C69`)** | Optional | Official Apple IPSW (`iPhone14,6_27.3_24C69_Restore.ipsw`) | Extracts and relinks `/usr/lib/libBKDM1.dylib` (1.4 MB) + `biometrickitd.mesa` so the rear fingerprint sensor works as Touch ID |
| **Driver kexts (`*.kext`)** | **Needed if the pack's kernel has no drivers** (the kernel in a full release pack), otherwise optional | `namios-kexts-<phone>-*.tar.gz` from the same release, or [build them](../docs/building-and-releasing-kexts.md) | The hardware drivers, linked into `boot.img` |
| **SSH Public Key (`*.pub`)** | Optional | Your `~/.ssh/id_ed25519.pub` (auto-detected if present) | Root/mobile SSH over USB Ethernet (`192.168.7.2`) |
| **TWRP Image (`twrp-*-redfin.img`)** | Optional | Official TWRP for Pixel 5 (`twrp.me/google/googlepixel5.html`) | One-click `fastboot boot` into TWRP from the installer |

---

## What your computer needs (Linux or WSL2)

The build needs no `sudo`:
- Python 3.11+ (stdlib only — no `pip` dependencies)
- [`apfs-fuse`](https://github.com/sgan81/apfs-fuse) + `fusermount3` (read-only mount of Apple APFS DMGs)
- [`ipsw`](https://github.com/blacktop/ipsw/releases) (AEA `.dmg.aea` decryption + `DeviceTree.im4p` decompression)
- `rsync`, `e2fsprogs` (`debugfs`), `mtools` (`mcopy`, `mdir`)
- `gcc` + `libssl-dev` (only if compiling `tools/pacstrip/pacstrip.c` on the fly)
- `ldid` (only needed when building with the optional `iPhone14,6` Touch ID IPSW)
- `adb` + `fastboot` (only needed for USB device pull or direct flashing)
- At least **55 GiB** free disk space in the work/output directory

Run `./installer/ios27-installer check` to verify every tool and check disk space automatically.

---

## What you get, and what is protected

A build for the Pixel 5 makes (other phones have their own codename in the names):
- `namios-redfin-24C69-<partition>-twrp.zip` — Standard TWRP-flashable ZIP containing `META-INF/com/google/android/update-binary`, AVB-signed `boot.img`, and chunked gzip APFS slices (streams directly to UFS without filling `/tmp` RAM and skips empty zero regions).
- `namios-redfin-24C69-<partition>-boot.img` — AVB-signed v3 Pixel 5 boot image (for safe RAM-only `fastboot boot` testing or direct flashing). Normal installer builds pass `sweetrebootfb=0` so Restart on an installed NamiOS boots NamiOS again instead of stopping in fastboot. Because the same `boot.img` is used by `--mode ram-boot`, choosing Restart after a RAM-only test boots whatever is currently in the boot slot (use `namictl reboot-fastboot`, `--extra-bootarg sweetrebootfb=1`, or `--bringup` if you want Restart to return to fastboot).
- `namios-redfin-24C69-<partition>.apfs.img` — Native R/W APFS rootfs image (`iOSRoot27`).
- *(Optional `--sparse`)* `namios-redfin-24C69-<partition>.simg` — Android sparse image for direct `fastboot flash`.

The raw `.apfs.img` is 36 GiB, so it is deleted after the ZIP is made unless you pass `--keep-apfs`. A `--bringup` build makes only
`namios-<codename>-bringup-boot.img`.

**The installer protects your phone like this:**

- The TWRP ZIP and the USB installer check that the phone is the one the image was built for before they write.
- They only ever write `boot`, `boot_a`, `boot_b`, `userdata` and `ios27`. The bootloader, `tz`, `modem`, `vendor`, `persist` and the modem's
  own data are never written.
- They never relock the bootloader.

---

## When a boot fails

A black screen, a restart or a hang: connect the phone over USB and run

```bash
# phone in fastboot mode: starts your recovery image from memory (nothing is installed) and reads the logs through it
./installer/ios27-installer report --recovery twrp-3.7.1_12-1-redfin.img
# phone already in TWRP, in a rooted Android, or running NamiOS
./installer/ios27-installer report
# a log you already have: a serial console, a netlog capture, or a dump of the partition's last blocks
./installer/ios27-installer report --from serial.txt
```

It writes one Markdown file with how far the boot got, the crash message, which hardware and drivers were found, the
versions, and the logs. Add `--screen "what the phone showed"`, because some failures leave nothing else. For another phone
than the Pixel 5, add `--device <codename>`.

- **The phone is only read.** Do it before the next NamiOS boot: every boot overwrites the previous one's logs.
- **Private data is removed before the file is saved.** Once iOS runs, only lines of known kernel subsystems are kept.
  Serial numbers, IMEI, network and Bluetooth addresses, Wi-Fi names, e-mail addresses, positions, app names and your own
  user and computer name are taken out. Nothing is sent. Read the file, then attach it to a GitHub issue yourself.
- **"The kernel log never reached the phone's storage"** means that the kernel stopped before its storage driver ran. Boot
  the same image twice in a row, without starting a recovery in between (it overwrites the RAM), then run the command again: the
  second start may save the first one's log. A kernel that stops in its very first moments leaves nothing there either.
- **"No log was found"** means that the shim did not run, or cannot use this phone's storage. Then the screen is the only
  source: see [step 5 of the porting guide](../docs/porting-to-your-device.md#step-5-when-it-stops).

---

## Making a release pack

So that others need not compile anything, pack what you built. A full release (driverless kernel, shim, kexts, SDK, Metal driver, phone tools,
licence texts, manifest, checksums):

```bash
python3 tools/mk-release.py --out dist/release-v27.3 --tag v27.3 --device redfin --build-kexts
```

It takes only builds that match the committed source, and says what to rebuild if one is older. The single archive below takes the
builds you installed on your phone instead:

```bash
./installer/ios27-installer pack-oss --output dist/namios-oss.tar.gz
./installer/ios27-installer pack-oss --generic-kernel KERNEL --kexts-dir DIR --include-kext-sdk --output dist/namios-oss.tar.gz
```

Both take only an allowed list of files built from this repository and refuse known Apple, Google, Qualcomm and device-private files. Neither
uploads anything. More in the [kext guide](../docs/building-and-releasing-kexts.md#7-release).
