# INS-06: Self-contained installer program for Windows, macOS and Linux with a kext manager

| | |
|---|---|
| State | paused |
| Owner | claude |
| Branch | `task/INS-06` (worktree `~/wt27/INS-06`) |
| Priority | high |
| Value / complexity | 5/5 / 4/5 |
| Phone use | light (one start of an image it built; not done yet) |
| Owner needed | yes: merge and push, GitHub Pages setting, a test on the phone |
| Depends on | INS-05 (the website; this branch contains it) |
| Related | SYS-54 (phone side of the kext query), INS-04 (other phones) |
| Learnings | `build`, `tooling`, `apfs` |
| Visual check | no (the installer's own window, not the phone) |
| Kernel changes | none |

## Problem

The installer needed Linux or WSL2 and eleven tools (`apfs-fuse`, `ipsw`, `debugfs`, `mtools`, `ldid`, ...). Swapping one kext meant the
command line. Owner, 28 December 2026: make it one self-contained program for every system, in the website's design, small enough to come from the
newest release, with the kext swapper in it and ready for a phone that tells which kexts it runs.

## Goal

One file per system (Windows, macOS arm64 and x64, Linux) that builds, installs and changes a NamiOS image with nothing else installed.

## Steps

1. Read AEA, APFS, ext4 and FAT in our own code; put the system together in memory; helper `tools/namitool`. Done.
2. Boot image reader and writer, kext manager, query client (UDP 5142, protocol in `tasks/SYS-54.md`). Done.
3. Window in the website's design, downloads of releases and platform-tools. Done.
4. Packaging, `selftest`, workflow `installer.yml`, website and guides. Done; the workflow has not run on GitHub yet.
5. Start an image built this way on the Pixel 5, then install it once from Windows.
6. After the merge: run `installer.yml` with the tag of the newest release, and open the macOS programs on a Mac.

## Done when

- A system built by the new code equals one by the old code, file by file (host-only: done, see the log).
- The packaged programs pass `selftest` on Windows, Linux and both kinds of Mac (macOS: only through the workflow).
- An image built by it starts on the phone and iOS works as before: verified (userland).
- The owner installed or swapped a kext with the program: human-verified.

## Stop and report if

- iOS misbehaves on the new image: the one deliberate difference is that Apple's 5,277 groups of hard links stay links.

## Result log

- **28 December 2026, host-only.** Old and new code built the same system from the same IPSWs: 254,261 files, one content difference
  (`libBKDM1.dylib`, only its ad-hoc signature), same owners; modes differ for 15 directories, 2 links and 96 firmware files.
  The old image also had 14,459 empty folders left in `private/var/staged_system_apps`. The finished APFS image reads back with 517,719 of 517,719
  entries equal, and all 88 pieces of the TWRP ZIP match it. 33 minutes on a busy PC, 2.2 GB of memory at most.
- The Linux (12.4 MB) and Windows (10.4 MB) programs build a bring-up image from the v27.3-alpha4 pack. Not tried: macOS, the phone.
- 2026-12-28 13:23 INS-06/claude [r27-sys52-3 (A98E20A7)]: Packaged installer done on task/INS-06 (4221bf10), contains INS-05 and main up to fce4c6a7. Host-only: old and new code build the same iOS tree (254,261 files, 1 differs by its ad-hoc signature only), APFS image and TWRP ZIP read back equal; Windows 11 program: selftest, bring-up build, window, file dialogs, quit; Linux program: selftest. Learnings read: build, tooling, apfs. Side effects on shared things: one UDP datagram to phone port 5142 (refused) from an early UI run, a few read-only adb/fastboot 'devices' calls from Windows; no pa27 lease used. Name check test_nami_names fails on main as well (.gitignore:31, test_report.py:30). C: is at 13 GB free after the comparison builds. NEXT: owner: merge+push, Pages setting, run installer.yml with the release tag; then an image built this way on the phone (not started yet), macOS untested, workflow never run, SYS-54 phone side.
- 2026-12-28 13:32 INS-06/claude [r27-sys52-3 (A98E20A7)]: task/INS-06 now 2c3754e6: main merged in (cleanly mergeable), self-test covers LZBITMAP. Host-only: 107 installer tests pass, Windows and Linux programs rebuilt and self-tested 5/5 (~/redfin27-work/scratch/ins06/pack). Not checked: macOS, the workflows, a full IPSW build on Windows, an image on the phone. Next: owner decides on merge + push, Pages source = GitHub Actions, installer.yml with the release tag; then SYS-54. [no new learnings: learnings of this task were recorded before the previous close-out; this only merges main and extends the self-test]
