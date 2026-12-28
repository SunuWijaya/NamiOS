# SYS-41: Multi-phone porter tooling: Mach-O ramlog VAs in mkpayload, fdt-to-device generator, and multi-device installer with bring-up mode

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-41` (worktree `~/wt27/SYS-41`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task SYS-41` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/SYS-41` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

(say how each item is checked: human-verified = the owner confirmed it; verified (userland) = seen working from iOS;
verified (driver) = probe/sysctl/klog only. MAINTAINER.md "Verification levels")

## Stop and report if

## Result log
- 2026-12-28 00:58 SYS-41/antigravity [r27-sys40-1 (2699075C)]: merged: task/SYS-41 (15e94021). host-only (zero xnu/src edits): (1) tools/mkpayload.py parses 64-bit Mach-O LC_SYMTAB directly in pure Python to populate _sweet_log_ring/_sweet_log_total ramlog VAs (dropping no-op nm stubs in mkimage.py and installer/builder.py; verified against task_SYS-07-bfb84fe864 and 4/4 test_mkpayload_ramlog.py); also generalized --gpufw beyond redfin's 4 filenames; (2) tools/fdt-to-device.py generates validated devices/<codename>/{device.toml,kexts.toml,device.conf,pull-soc.sh} from a pulled Linux DTB (3/3 test_fdt_to_device.py covering SM8250 3-cluster E/M/P and SM7250 split-memory/17-kext registry checks); (3) installer/ adds --device everywhere, --bringup zero-proprietary RAM-boot mode, --dtb for Android boot header v2, and expected_device guards across probe/pull/flash/report (70/70 pytest, 62/62 tools/tests, validate-repo, tools-doc, gen-board, layer-audit, check-nami-abi, build-device-kexts --all-devices --check-sync all pass).
