# SYS-47: Bring the README, build, kext, porting and tool guides in line with the code as of 28 December 2026

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-47` (worktree `~/wt27/SYS-47`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (first thing contributors read) / 2/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-29, SYS-38, SYS-39, SYS-41 to SYS-46 |
| Learnings | `build`, `tooling` |
| Visual check | no |
| Kernel changes | none |

## Problem

The guides describe the code as it was before SYS-39 to SYS-46 and the merges of 27 and 28 December: old file names, wrong kext
dependencies, an example driver that does not compile, a local build guide from the iOS 16 project, and a README that lists finished work as
open.

## Goal

Every maintained Markdown file agrees with `main` of 28 December 2026 and is easy to follow. Dated records (learnings, result logs, the GPU
audit) stay as they are. No code changes.

## Steps

1. Rewrite: `README.md`, the kext guide, `kexts/README.md`, the porting guide, the local build guide, the architecture, `xnu/README.md`,
   `docs/README.md`.
2. Update: `metal/README.md`, `installer/README.md`, `CONTRIBUTING.md`, `AGENTS.md`, `devices/redfin/device.conf`, and smaller files with dead paths.
3. Run the commands the guides show, as far as they need no phone.

## Done when

- host-only: links and file names resolve; `validate-repo.py`, kext sync, ABI and layer audits and the tests pass; the example kext
  compiles from the text of the guide, links against the base kernel, and QEMU boots with it.

## Stop and report if

- A guide can only be made true by changing code.

## Result log
- 2026-12-28 10:31 SYS-47/claude [r27-ins03-1 (5F3F5777)]: merged: task/SYS-47 (3a2e2114). Read learnings build, tooling. Rewrote README, kext guide, kexts/README, porting guide, localbuild README, architecture, xnu/README, docs/README; updated metal, installer, CONTRIBUTING, AGENTS (venus names), device.conf + redfin.md, smaller docs. host-only: links, validate-repo, kext sync, ABI, layer-audit source-only, xnu-diff-audit, 70 installer and 78 tools tests pass; example kext from the guide compiles, links and boots in QEMU; QEMU --cpus 8, --cpu max, --el2 pass; bramble bring-up image builds. Open, code not docs: kext SDK lacks XNU headers; make -C metal test does not link without Mesa. Phone not used, nothing pushed.
