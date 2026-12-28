# KRN-22: Mark the boot slot successful so an installed NamiOS keeps booting without a PC

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/KRN-22` (worktree `~/wt27/KRN-22`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (an installed phone may stop starting after a few power-ons) / 3/5 |
| Phone use | medium (read-only first; the write test needs the owner) |
| Owner needed | yes: approval for the partition-table write, and for the flashed-boot test |
| Depends on | nothing (step 4 needs the owner) |
| Related | INS-03 (Restart), HK-05 (slot reset in `pa27`), INS-01, SYS-24 (storage guards), FS-07 |
| Learnings | `boot` (iOS 16: `ios16/boot` L3), `apfs`, `kernel`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/KRN-22` in `xnu/src` (`core/nami_blkdev.c`, `qcom/nami_ufs.c`; new switch `nami.storage.<leaf>`) |

## Problem

The Pixel bootloader takes one try from the active slot at each boot until the system reports the slot successful; at 0 the slot
counts as unbootable. NamiOS never reports it.

- On the maintainer's phone `pa27` hides this: it runs `fastboot --set-active` when 2 or fewer tries are left, 212 times in
  `logs/journal.jsonl` up to 2026-12-28 (RAM boots use up tries too, `ios16/boot` L3).
- `installer/` never resets or marks the slot.
- CowiOS (iOS 16 on the same phone) reports that phones stopped booting without the PC after a few power-ons, and fixed it in
  `xnu/src/bsd/dev/cow_slot.inc` (github.com/mubixbyte/cowios, `ac5be2bf`; APSL 2.0). We have not seen it happen on an installed NamiOS.

## Goal

An installed NamiOS keeps starting by itself, however often it is switched on. No other partition data can change.

## Steps

1. Confirm it: with the owner's flashed image, read `slot-retry-count`, `slot-successful` and `slot-unbootable` in fastboot before
   and after normal power-ons. No reset by `pa27` in between. Do not run the count down to 0.
2. Read only: find `boot_a`/`boot_b` in the GPT and log their attributes. CowiOS uses bit 50 active, 51-53 tries, 54 successful,
   55 unbootable; compare with fastboot's answers. It assumes LUN 0 for `boot_*`: check, do not assume.
3. Write path, off by default. `nami_blkdev` and `ufs_write_blocks_locked` refuse every write outside the root partition on
   purpose. Do not loosen them: add one separate function that can only change those bits of the active `boot_X` entry. It checks
   signature, header CRC, table CRC and entry size first, does nothing unless exactly one slot is active, updates entries and
   header CRCs, flushes, reads back and compares. One GPT copy at a time, and the second only if the first verified, so a power
   cut always leaves one good copy. Host tests on a GPT image, including a cut after every write.
4. **Owner's yes needed** for the first write on the phone. Back up both GPT copies first (outside git).
5. When to mark: only for a boot from the slot, not a RAM boot (find out how to tell them apart; if that is impossible, say so),
   and only once iOS is up and stable, for example 60 s after the first frame.
6. Installer: also reset the tries when it flashes over fastboot (`--set-active` of the slot it wrote), so a new install starts with
   all tries. Find out what TWRP installs can do.

### Trade-off to put to the owner

Once a slot is marked, the bootloader probably no longer falls back to fastboot by itself when a flashed kernel hangs; holding
Volume Down still gets there. Ask whether flashing a new build should clear the mark (`--set-active` does) so that each new
build has to prove itself.

## Done when

- **host-only:** GPT tests pass, and the ordinary write guards still refuse every block outside the root partition.
- **verified (driver):** klog shows the bits written and read back, and fastboot reports the slot successful.
- **verified (userland):** more normal power-ons in a row than there are tries, without `pa27` resetting the slot, all reach iOS.

## Stop and report if

- The two GPT copies disagree, a CRC is wrong, or the attribute bits do not match what fastboot says.
- Anything but the active boot entry's attribute bits and the CRCs would have to change.

## Result log
- 2026-12-28 10:52 KRN-22/antigravity [r27-ins03-1 (5F3F5777)]: Paused before Step 4 (awaiting owner approval for first on-device GPT write). Read learnings: boot L1-L3, ios16/boot L1-L3, apfs, kernel, tooling. Step 1 (verified on Pixel 5, r27-ins03-1): fastboot --set-active=a resets retry=3; RAM boot decrements 3->2 (T1), TWRP RAM boot 2->1, and normal flashed slot boot via namictl reboot decrements 2->1 (T2 + FDT /chosen/bootargs) without hitting 0. Step 2 (verified read-only via TWRP dd): boot_a (sda6) & boot_b (sda7) are on UFS LUN 0 (4096 B sectors, 31211520 blks, 32x128 B entries); pri/bak headers & entry tables match (pri_crc=0xfb3e5a41, bak_crc=0x09210c45, ent_crc=0xbe1d018c) with Qualcomm ABL quirk bak_hdr.ent_lba=2 while physical backup entries sit at LBA 31211518; boot_a=0x000f000000000000 & boot_b=0x00c2000000000000 match fastboot bit-for-bit. Step 3 (host-only, commit task/KRN-22 90e59521): added OFF-by-default GPT slot-mark path (nami.storage.slot_mark=0 default, slot_info RD, slot_mark_now 2=dry-run/1=write gated on slot_mark=1) via ABI v2 nami_blkdev_ops.write_gpt_block without loosening nami_blkdev_check_write or ufs_write_blocks_locked; backup-first one-copy-at-a-time with flush+read-back verify; host tests PASS including power-cut after every write, real Pixel 5 GPT dump in-memory verify, QcomSoC.kext standalone build (1.9s), check-nami-abi, layer-audit, kext-sync, xnu-diff-audit. Steps 5-6 prep: FDT /chosen/bootargs androidboot.bootreason distinguishes RAM vs slot boot; TWRP has live bootctl + boot@1.1 HAL; added fastboot --set-active=<slot> in installer/device.py + pytest (29 passed). Left Pixel 5 awake on r27-ins03-1 with zero GPT writes and no temp overrides.
- 2026-12-28 11:01 KRN-22/antigravity [r27-ins03-1 (5F3F5777)]: Step 4 DONE (verified driver + fastboot + reboot persistence): backed up Pixel 5 primary/backup GPT outside git (~/ios27-redfin-data/recon/krn22/gpt_pre_step4_{pri,bak}.bin), built & RAM-booted r27-krn22-1 (task/KRN-22 90e59521, kern.uuid CA2C7DE4, full layer-audit ok, 0 panics). Confirmed slot_mark=0 default refuses slot_mark_now=1 (EPERM) and dry-run (=2) predicted exact CRCs. Executed owner-approved Step 4 write (slot_mark=1, slot_mark_now=1): 0x0017000000000000 -> 0x005f000000000000 (bak=1 pri=1, ent_crc=0xe94159de pri_crc=0x1b94346f bak_crc=0xe98b626b, 22 ms), idempotent second call (already=1 bak=0 pri=0), reverted slot_mark=0. Fastboot confirmed slot-successful:a:yes, slot-retry-count:a:3, slot-unbootable:a:no. Subsequent RAM boot (r27-krn22-1, no slot-reset) and normal flashed slot boot (namictl reboot -> r27-ins03-1) both kept slot-successful=yes and slot-retry-count=3 without decrementing. Paused for owner decision on Step 5/6 trade-off (whether flashing a new build should clear successful) before implementing Step 5 auto-trigger.
- 2026-12-28 11:13 KRN-22/antigravity [r27-krn22-2 (0CF33956)]: Steps 5 & 6 + Option A pa27 updates implemented & RAM-boot verified on r27-krn22-2 (task/KRN-22 a890826f, kern.uuid 0CF33956, 0 panics, 0 CRASH, merge-check ok, full layer-audit ok). Step 5: added vendor-neutral nami_display_notify_frame_presented()/nami_display_frame_count() in core/nami_display.{c,h} hooked from NamiFramebuffer.cpp, plus fail-closed one-shot nami_blk_slot_auto_thread() (default slot_mark=1, delay=60s after first frame; skips RAM/bootloader boots, missing FDT bootreason, read-only root, and already-marked slots). Verified live on r27-krn22-2 RAM boot: nami.storage.slot_mark=1, delay=60s, frames=1244 matching fb_frames, auto=skipped:ram-boot(reboot,bootloader), boot_a untouched at 0x005f (t3,s1,u0). Step 6 & pa27 Option A: added TWRP bootctl set-active-boot-slot in installer/twrp.py and installer/device.py (29 pytest pass), updated tools/agent/phonelog.py slot-check to preserve slot-successful=yes on normal RAM boots and support --reset on flash-boot (phone-agent.sh), with 16/16 test_hk05+test_nami_abi passing. Left r27-krn22-2 running awake on Pixel 5; ready for owner approval to merge task/KRN-22 (activating pa27 updates) and flash r27-krn22-2 for the final 4-reboot Option A userland verification. [no new learnings: Steps 5 & 6 implementation and RAM-boot verification built directly on boot L4-L6 mechanisms already recorded earlier in KRN-22]
- 2026-12-28 11:33 KRN-22/antigravity [r27-krn22-2 (0CF33956)]: merged: task/KRN-22 (4ea26a61) + flashed r27-krn22-2 (kern.uuid 0CF33956) recorded in state/redfin.toml. Verified (host-only + driver + userland): Option A flash-boot ran --set-active=a (successful=no, retry=3), flashed r27-krn22-2 saw first frame at 39.690s and automatically marked boot_a successful at 99.753s (60.063s later: 0x0017->0x005f, bak=1 pri=1, ent_crc=0xe94159de pri_crc=0x1b94346f bak_crc=0xe98b626b). 4 consecutive normal slot reboots (namictl reboot, > 3 tries, zero fastboot/pa27 resets) all reached iOS with auto=skipped:already-successful and boot_a=0x005f (t3,s1,u0), 0 panics, 0 crashes. Left Pixel 5 awake on flashed r27-krn22-2. [no new learnings: End-to-end auto-mark and 4-reboot userland verification confirmed boot L4-L6 mechanisms already recorded in KRN-22]
