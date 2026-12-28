# SYS-48: Kext SDK that compiles on its own, Metal tests link without Mesa, README features kexts

| | |
|---|---|
| State | done |
| Owner | claude |
| Branch | `task/SYS-48` (worktree `~/wt27/SYS-48`) |
| Priority | - |
| Value / complexity | 3/5 / 2/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-29, SYS-31, SYS-47 |
| Learnings | `build` |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | none |

## Problem

Found while rewriting the docs (SYS-47):

- `nami-kext-sdk` (releases up to `v27.3-alpha3`) cannot compile any kext. XNU's headers are missing, and `nami_board.h` lies in a
  folder that is not searched.
- `make -C metal test` does not link without `MESA=1`: `compiler_test.cpp` uses `cacheSealed()`, which only the Mesa build defined.
- The rewritten README hardly mentions kexts, the project's main idea.

## Goal

The SDK alone builds the same `.kext` as a repository with a kernel build, and contains only files that may be passed on.

## Steps

1. `tools/mk-nami-kext.py --export-sdk`: add XNU's installed `Kernel.framework` headers and the top level of `EXTERNAL_HEADERS`; leave out
   files under corecrypto's licence and anything from Apple's macOS SDK; refuse to export without a kernel build.
2. Move the cache checksum in `metal/core/compiler_cache.cpp` out of the Mesa guard.
3. README, kext guide, `metal/README.md`.

## Done when

- a kext built from an unpacked SDK is byte-identical to the normal one (`tools/tests/test_nami_kext.py`), host-only
- `make -C metal test` passes, and `metal-mesa` still does, host-only

## Result log

2026-12-28, all host-only:

- The SDK holds 1961 headers (3.4 MB packed). C and C++ kexts built from an unpacked SDK, without repository or kernel build, are byte-identical
  to normal ones, pass `nami-kext-link.py check`, and QEMU boots with them.
- Of the `Kernel.framework` headers that compile alone after a kernel build, 18 do not with the SDK: 17 need `corecrypto`, and
  `sys/kern_memorystatus_freeze.h` needs a private header.
- `tools/mk-release.py` made a full pack that passed its denylist and secret scan.
- `make -C metal test`: 530 tests, 0 failed. With Mesa (`metal-mesa`): 531 and 262 tests, 0 failed, and the bundle for the phone builds.
- 2026-12-28 10:52 SYS-48/claude [r27-ins03-1 (5F3F5777)]: merged: task/SYS-48 (f17ce5f4). Read learnings build. host-only: kexts built from an unpacked kext SDK are byte-identical to normal ones and boot in QEMU; mk-release full pack passes its audits; make -C metal test 530 tests and metal-mesa 531 + 262 tests, 0 failed. README, kext guide and metal/README updated. Nothing on the phone. Releases up to v27.3-alpha3 keep the incomplete SDK until a new one is published
