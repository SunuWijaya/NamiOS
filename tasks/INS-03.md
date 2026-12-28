# INS-03: Restart on an installed NamiOS boots NamiOS again instead of stopping in fastboot

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/INS-03` (worktree `~/wt27/INS-03`) |
| Priority | tier 1 of 4 |
| Value / complexity | 4/5 (every installed phone stops in fastboot when the user chooses Restart) / 1/5 |
| Phone use | light (one installer-built image; Restart, shut down) |
| Owner needed | yes (approval to flash the test image; otherwise RAM boot only) |
| Depends on | nothing |
| Related | KRN-22 (boot slot), KRN-21, KRN-19 (`namictl reboot` unmount stall), INS-01, SYS-44 (moves the reboot code behind an ops table) |
| Learnings | `tooling`, `boot` (iOS 16: `ios16/boot` L2), `kernel` |
| Visual check | no |
| Kernel changes | none expected: installer, `phone/namictl/`, `tools/agent/phone-agent.sh`, docs |

## Problem

`nami.power.reboot_fastboot` defaults to 1 (`core/nami_pmic.c:14`), so `NamiPlatformExpert.cpp` (`sweet_halt_restart`)
sends every normal restart to the bootloader. That is right for the maintainer's RAM boots and wrong for an installed phone.
Boot-arg `sweetrebootfb=0` changes it, but nothing sets it: `git grep rebootfb` finds only the kernel, not
`devices/*/device.toml` or `installer/`. Found by reading the code on 2026-12-28 (host-only, not tried on a phone).

A panic always goes to fastboot, whatever the switch says. Leave that as it is in this task.

## Goal

Restart on a phone installed with the installer starts NamiOS again. The maintainer's RAM-boot workflow does not change.

## Steps

1. Add `sweetrebootfb=0` to the normal installer build only (`installer/catalog.py` `build_cmdline`, called at
   `installer/builder.py:1413`). Not in the shared `[boot.defaults]` of `device.toml`: `pa27` images use those and need 1.
   Keep the bring-up image (`build_bringup_cmdline`) at 1. The user's `extra_bootargs` must still win.
2. The same `boot.img` serves `--mode ram-boot`: after a RAM test, Restart then boots whatever is in the slot. Say so in
   `installer/README.md`.
3. `namictl`: add `reboot-normal`, `reboot-fastboot` (set the sysctl, then reboot) and `poweroff`; keep `reboot` as it is.
   CowiOS has the same three in `phone/sweetctl/sweetctl.c`, commit `fa4bf29d` (MIT, github.com/mubixbyte/cowios); credit it
   in `CREDITS.md` if code is copied. Check that iOS 27.3 powers off with `reboot(RB_HALT)`.
4. The Wi-Fi fallback of `pa27 to-fastboot` (`tools/agent/phone-agent.sh`, about line 396) runs `namictl reboot` and counts on the
   default. Make it ask for fastboot explicitly, and still work with an older `namictl` on the phone.
5. Installer unit tests: the normal command line has the argument, the bring-up one does not, an override wins.

## Done when

- **host-only:** installer tests pass; the command line stays under the 591-byte limit.
- **verified (userland):** with an installer-built image, Settings/`namictl reboot-normal` restarts into the boot slot,
  `reboot-fastboot` lands in fastboot, `poweroff` turns the phone off. `pa27 to-fastboot` still works over Wi-Fi.

## Stop and report if

- A normal restart needs the test image in the boot slot: that is a flash, so ask the owner for that image first.

## Result log
- 2026-12-28 03:03 INS-03/antigravity [r27-sys40-8 (F8C188F9)]: host-only complete on task/INS-03 (f0986b71); read learnings tooling L6/L10, kernel L5/L21, ios16/boot L2. Added sweetrebootfb=0 to normal build_cmdline() only (redfin 561 B, redfin+TouchID 587 B <= 591 B; bring-up and devices/*/device.toml untouched; sweetrebootfb/namirebootfb extra_args override wins), documented --mode ram-boot restart behavior in installer/README.md, added namictl reboot-normal/reboot-fastboot/poweroff (built arm64 Mach-O cleanly via phone/namictl/build.sh), updated phone-agent.sh Wi-Fi to-fastboot fallback with old-namictl compatibility, and verified 70/70 installer pytest + 17/17 hk05/agt11 + sys11_board_adt + dash fallback tests. Paused before phone testing: SYS-40/antigravity is active on Pixel 5 and boot-slot flash verification requires explicit owner approval.
- 2026-12-28 10:25 INS-03/antigravity [r27-ins03-1 (5F3F5777)]: Rebased task/INS-03 onto main d7bcd086 (commit 30258801), 70/70 installer pytest pass, rebuilt & deployed /var/local/bin/namictl (sha d3b1a001524d7797, mode 4755 root:wheel; backup at /var/local/bin/namictl.st-prev, left on phone; undo: mv /var/local/bin/namictl.st-prev /var/local/bin/namictl). Built r27-ins03-1 (sha256 dde3dba97da1ebf5881c508977baa54e2ffa23d492e838c531bf4c1641b242b5, 587-byte installer cmdline with sweetrebootfb=0, kernel builds/xnu/task_GPU-51-15de69c84c uuid 5F3F5777-6E15-3D31-A635-B37A18341C9E). Verified (userland, RAM-boot): (1) r27-ins03-1 booted verified with nami.power.reboot_fastboot=0, (2) namictl reboot-fastboot from 0 -> fastboot 0A061FDD4000DV, (3) plain namictl reboot from 0 -> restarted into boot slot r27-sys07-4 (2699075C), (4) namictl set 1 + namictl reboot-normal -> restarted into boot slot r27-sys07-4 (2699075C), (5) Wi-Fi 192.168.1.90 phone-agent.sh fallback from 0 -> fastboot 0A061FDD4000DV. Phone left running verified on RAM-booted r27-ins03-1; boot slot untouched (r27-sys07-4). Paused before flashing r27-ins03-1 or running poweroff: MAINTAINER.md requires direct approval from the owner's own message in this chat (not relayed by another agent) before pa27 approve flash-boot / flash-boot, and poweroff requires a human Power-button press afterwards.
- 2026-12-28 10:33 INS-03/antigravity [r27-ins03-1 (5F3F5777)]: Verified (userland) complete on flashed boot slot r27-ins03-1 (sha256 dde3dba97da1ebf5881c508977baa54e2ffa23d492e838c531bf4c1641b242b5, kern.uuid 5F3F5777-6E15-3D31-A635-B37A18341C9E, owner approved in chat, flashed via pa27 flash-boot r27-ins03-1, recorded in pa27 flashed). Confirmed: (1) flashed r27-ins03-1 booted cleanly from boot_a by itself with nami.power.reboot_fastboot=0 (kern.boottime 842b326b); (2) plain namictl reboot restarted cleanly back into flashed r27-ins03-1 (new kern.boottime f22b326b, nami.power.reboot_fastboot=0, 90 Hz display, Metal on hm, USB+Wi-Fi up) instead of fastboot; (3) namictl poweroff cleanly unmounted APFS and triggered PM8150 PS_HOLD shutdown (PON_PBS 0x8c5=0x02 POFF_SEQ, 0x8c7=0x80 PS_HOLD); USB VBUS then cold-booted r27-ins03-1 via PON1 (0x8c0=0x40, 0x8c4=0x80) so Pixel 5 is back up and verified (kern.boottime 722c326b). Task branch task/INS-03 (30258801, rebased on main d7bcd086, 70/70 pytest pass, zero kernel changes) ready for review and merge.
- 2026-12-28 10:34 coordinator/antigravity [r27-ins03-1 (5F3F5777)]: merged: task/INS-03 (30258801) verified (userland) live on Pixel 5 flashed boot_a (r27-ins03-1, 5F3F5777-6E15-3D31-A635-B37A18341C9E): normal Restart loops back into NamiOS, namictl reboot-fastboot/reboot-normal/Wi-Fi fallback/poweroff verified [no new learnings: INS-03 already recorded boot & poweroff learnings in d35c871f and da627612]
