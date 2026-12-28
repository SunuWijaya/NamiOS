# SYS-49: Releases take only builds that match main; no push while redfin.toml misses what done tasks installed

| | |
|---|---|
| State | done |
| Owner | claude |
| Branch | `task/SYS-49` (worktree `~/wt27/SYS-49`) |
| Priority | - |
| Value / complexity | 4/5 / 2/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-31, SYS-48, GPU-53, INS-03 |
| Learnings | `build` |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | none |

## Problem

`v27.3-alpha3` announced the Metal work of GPU-51 and GPU-53 and shipped the driver from before it. GPU-53 and INS-03 left their files on the phone as
test installs (`pa27 put`) and never recorded them in `state/redfin.toml`, and the packer takes its files from that record.

## Goal

A release cannot contain a build older than its source, and `main` cannot be pushed while the record misses what finished tasks installed.

## Steps

1. `installer/release_builds.py`: `mk-release.py` and `pack-oss --release` take only builds whose sources equal HEAD's.
2. `tools/agent/record-check.py`: compare the PC's log of installs and flashes with `state/redfin.toml`.
3. `tools/hooks/pre-push`: refuse a push of `main` when step 2 finds something. **Guardrail file: the owner applies the patch.**
4. Bring `state/redfin.toml` up to date, or the first push is refused.

## Done when

- packing with alpha3's Metal build is refused, packing with today's builds gives the alpha4 files (host-only)
- the hook is in place and `record-check.py` finds nothing

## Result log
- 2026-12-28 11:10 SYS-49/claude [r27-ins03-1 (5F3F5777)]: merged steps 1 and 2 (46fdf0ef), host-only: alpha3's Metal build is refused, today's builds give the same files as the alpha4 pack; record-check lists 4 stale entries (flashed image, NamiMetal, cache key, namictl). Next: owner applies ~/ios27-redfin-data/scratch-SYS-49/pre-push.patch, then update state/redfin.toml. Learning on the packer is in build [no new learnings: the mechanism (packer reads the installed record) was recorded in build under SYS-48 today]
- 2026-12-28 11:18 SYS-49/claude [r27-krn22-2 (0CF33956)]: merged to local main: state/redfin.toml now records the flashed r27-ins03-1, GPU-53's NamiMetal and cache key, INS-03's namictl; record-check.py passes on main. alpha4's Metal driver (metal-mesa/task_SYS-48-e787e5687c, d2fbbcbd) lies on the phone at /var/local/hmetal/alpha4/NamiMetal.bundle, NOT active: hm3dtest 81/0 offscreen, all 12 picture hashes equal to the installed driver (verified (driver); iOS UI unchecked). Left on the phone: those 3 files, no effect on iOS; undo with pa27 revert file:/var/local/hmetal/alpha4/... Rollback copy of the active driver: PF27/phone-kept/GPU-53. next: owner's yes to activate alpha4's driver, owner installs pre-push.patch (still not applied), owner's yes to publish alpha4 and push main
- 2026-12-28 11:23 SYS-49/claude [r27-krn22-2 (0CF33956)]: alpha4's Metal driver (metal-mesa/task_SYS-48-e787e5687c, sha d2fbbcbd) is ACTIVE on the phone, owner said yes. verified (userland) on r27-krn22-2: home, Settings (also scrolled) and Safari WebGL clean in pa27 shot --panel with UBWC scanout off, Maps clean in pa27 shot, Wi-Fi https 200, no CRASH or GPU fault after 3 backboardd restarts. ubwc_disp back to 1, test copy /var/local/hmetal/alpha4 removed. Undo: pa27 put phone-kept/GPU-53/NamiMetal.bundle/NamiMetal over it (NOT pa27 revert / .st-prev: that is the older GPU-47 driver). Recorded in redfin.toml, merged. v27.3-alpha4 published at e4c2cd39, alpha3 notes corrected. main not pushed: the owner has the KRN-22 session do that. next: owner installs pre-push.patch
- 2026-12-28 11:28 SYS-49/claude [r27-krn22-2 (0CF33956)]: merged: task/SYS-49 (cbb7078c). Owner installed the pre-push hook (a5fb25eb). host-only check: run directly on main without pushing, it refuses because redfin.toml says r27-ins03-1 while r27-krn22-2 is flashed. next (KRN-22): pa27 flashed r27-krn22-2 --manifest FILE, commit, then push [no new learnings: only the owner's hook install since the last close-out; its learnings were recorded then]
