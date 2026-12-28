# Working on NamiOS: rules for every contributor and coding agent

NamiOS runs iOS 27.3 (`24C69`) on Android phones: a kernel (xnu-12377.121.6), a boot shim, a Metal driver, an installer, and
one data pack per phone in `devices/`. The reference phone is the Pixel 5 (`redfin`).

## Which files apply to you

- **You are contributing** (your own clone, your own phone or none): this file and [`CONTRIBUTING.md`](CONTRIBUTING.md). Ignore
  `MAINTAINER.md`, `pa27`, `ctx27`, `tasks/` and "the owner" wherever you meet them: they belong to the maintainer's setup.
- **You are on the maintainer's machine** (`~/.config/ios27-redfin/env` exists, or you came in through `redfin27-mcp`): this file
  **and [`MAINTAINER.md`](MAINTAINER.md)**. Read `MAINTAINER.md` in full before your first command: the phone, the working trees
  and the approvals are shared with other sessions. Until you have read it: no push, no flash, no phone command, no
  deleting, no kernel build.

## Hard rules

- **Keep out of git:** Apple files (IPSWs, DMGs, AEA, ADTs extracted from IPSWs, shared caches,
  kernelcaches, translated shaders), Google/Qualcomm images and firmware, device dumps/serials/IMEIs,
  Wi-Fi credentials, and Apple ID info. The `pre-commit` hook runs `tools/agent/secret-scan.py --staged` once
  `git config core.hooksPath tools/hooks` is set; in a clone without that, run it yourself before committing.
- **Never bypass the git hooks** (`--no-verify`, another `core.hooksPath`), and never weaken a check to get past it.
- **Phones: start from RAM first** (`fastboot boot`, which writes nothing to the boot slot). Never flash ABL, XBL, TZ, modem or
  other firmware partitions, and never relock the bootloader: that can brick a phone for good. Do not flash, wipe or
  repartition anyone's phone without that person's clear yes to that step.
- **Kernel only, never modify iOS userland** (owner, 2026-12-23): make iOS work by changing the kernel or what the
  kernel presents (drivers, device tree properties, sysctls, boot-args), so that stock userland picks it up. Do not
  change iOS preferences, plists, caches or Apple binaries on the phone, even reversibly, without asking the owner
  first. Unmodified Apple files the kernel redirects to are fine (SYS-05: the stock iPhone SE dyld cache).
  `tools/xnu-diff-audit.py --check` before a merge counts modified lines in Apple's *kernel* files; its line budgets
  are advisory. Nothing counts userland changes, so say in the checkpoint if a task made any.
- **Kernel changes:** commit directly in `xnu/src/`. Keep the `xnu-12377.121.6-base` tag intact so
  `git diff xnu-12377.121.6-base -- xnu/src/` stays clean.
- **Code from elsewhere** needs a compatible licence and its attribution in `CREDITS.md`. Never paste decompiled Apple code into
  git; describe how the thing works instead.

## NamiOS names and architecture

The project was `ios27-redfin` and is now **NamiOS** (`SYS-10`, 26 December 2026). Use the new names in code, commits,
tasks, checkpoints and learnings. Design and layers: `docs/namios-architecture.md`.

**Look a name up, never guess it:** `python3 tools/agent/nami_names.py NAME` (either way), `... --check [FILE...]`
(old names left), `... --rewrite FILE...` (replaces them; read the diff). On the maintainer's machine that is `pa27 names`.

| What | Name | Where |
|---|---|---|
| Kernel switches | `nami.<sub>.<leaf>`, `<sub>` = `board gpu display power sched ufs usb net audio cam input sec debug` (Bluetooth, cellular and GNSS are `net`; torch and video are `cam`). Nothing new under `kern.*` | nodes in `core/nami_sysctl.{c,h}`: `SYSCTL_INT(_nami_gpu, OID_AUTO, leaf, ...)` |
| IOKit classes | `Nami*`, except classes iOS looks up by an Apple name (`AppleCLCD`, `IOAcceleratorES`) | `xnu/src/iokit/Kernel/arm/nami/` |
| Drivers | new files `nami_*.c` / `Nami*.cpp` | `xnu/src/bsd/dev/nami/{core,qcom,periph}/`, `xnu/src/osfmk/platform/nami/` |
| Kernel guard | `#if defined(ARM64_BOARD_CONFIG_NAMI)` in new code (`..._SWEET` is defined with it and stays in old code) | |
| Kernel build | `MACHINE_CONFIG=NAMI`, `MASTER.arm64.nami.MacOSX`, `kernel.{development,release}.nami` | |
| Metal driver | `NamiMetal.bundle`, class `NamiMetalDevice`; the only driver, with no fallback | `metal/` (`core include plugin compiler transport tests bench tools`) |
| On the phone | `namictl`, `namifpcd`, `NamiFPS.dylib`, `NamiHaptics.dylib` | `phone/` |
| Device facts | addresses, IRQs, SMMU stream IDs, default boot-args, CPU cluster types | `devices/<codename>/device.toml`, packed into `/chosen/nami-board` in the ADT at image build time (`tools/mkadt.py`) and read via `nami_soc_{pa,irq,stream}()` at boot; `tools/gen-board.py` emits only the generic key schema (`nami_board_gen.h`); never hardcoded in a driver |
| Drop-in kexts | 17 modular `.kext` bundles (2 generic OSS base `NamiCoreCrypto`/`NamiAMFI`, 7 `Qcom*` IP blocks, 8 optional `Nami*` peripheral ICs) | Declared in `devices/<codename>/kexts.toml`, compiled via `tools/build-device-kexts.py` (`pa27 kexts`), prelinked via `tools/nami-kext-link.py`, released via `tools/mk-release.py` |

**Which layer new kernel code belongs to:** `core/` = works on any phone (iOS compatibility, APFS, services iOS expects);
`qcom/` = a block of the Qualcomm chip; `periph/` = a separate chip on the board (charger, amplifier, NFC, touch);
`devices/<codename>/` = data only. Pixel 5 numbers in `core/` are a bug.

**Keep layers separable** (owner, 2026-12-27; new or changed kernel code. Do not refactor old code only for this: `SYS-12`
does that in order). It keeps drivers swappable, portable to a new XNU base, and buildable as kexts later:
- **Calls go one way.** `qcom/`, `periph/`, and `iokit/Kernel/arm/nami/qcom/` may call `core/` and general `iokit/`.
  `core/`, `osfmk/platform/nami`, general `iokit/`, and Apple's files must not call a driver by name: let the driver
  register a callback (or `NAMI_STARTUP_ENTRY` / `NAMI_IOKIT_PUBLISH_ENTRY`), and handle "no driver present"
  (guide: `docs/namios-architecture.md` §2.1).
- **Place code by what it knows.** Code that speaks a Qualcomm protocol (QMI, QRTR, APR) or touches a chip's registers goes
  in `qcom/` or `periph/`, even if it serves a general iOS feature.
- **New hardware addresses, interrupt numbers and SMMU stream IDs go in `device.toml`,** not in a driver (queried via
  `nami_soc_{pa,irq,stream}()`; `0` is a valid stream ID). Register offsets inside a block may stay in the driver.
- **A driver copes with missing hardware:** it logs one line and does not start. It does not panic.
- **Keep changes to Apple's files to a small hook,** with the logic in our own files.
- **Drivers use functions Apple exports to kexts** (`xnu/src/config/*.exports`), the public lists (`BSDKernel`, `IOKit`,
  `Libkern`, `Mach`) before `Private` and `Unsupported`. Look there before writing a helper. For anything else, add a real
  function (not a macro or inline) to `core/nami_kpi.{c,h}` with a comment saying why (and list any new `core/` symbol
  called by kexts in `tools/nami-core.exports`). XNU's own macros (`SYSCTL_INT`, `LCK_GRP_DECLARE`, `TUNABLE`,
  `kalloc_type`) are fine.
- **Keep drop-in kext packaging in lockstep (`SYS-29`/`SYS-31`/`SYS-33`/`SYS-34`/`SYS-38`/`SYS-39`):**
  - Every driver source tagged `config_nami_{drivers,corecrypto,amfi}` in `xnu/src/{bsd,iokit,libkern}/conf/files*` MUST
    also be listed in `kexts/**/kext.toml` and `devices/redfin/kexts.toml` under its matching kext (verified by `python3 tools/build-device-kexts.py --all-devices --check-sync`).
  - Zero `qcom -> periph` direct calls: route peripheral callbacks through versioned `NAMI_ABI_HEADER` ops tables in
    `core/` (`NAMI_OPS_INIT`, checked by `python3 tools/check-nami-abi.py --check`) so every peripheral IC kext stays
    independently optional and swappable.
  - When changing drivers, `core/nami_kpi.*`, `core/nami_kext.*`, or `devices/redfin/kexts.toml`, run
    `python3 tools/build-device-kexts.py --device redfin` (or add `--only <KextName>` for a 1–3 s incremental check) to verify standalone `.kext` compilation and
    prelinking against `NAMI_NO_DRIVERS=1`.
  - **Fast kext-only edit-boot-merge loop (`SYS-39`):** for branches that edit only external kext sources (zero
    base-kernel changes), commit cleanly, rebuild just the edited kext into your pack directory (`pa27 kexts --only <KextName>`,
    which preserves sibling provenance in `kexts-manifest.json`), pack onto a cached `NAMI_NO_DRIVERS=1` kernel with
    `MKIMAGE_KEXTS=DIR pa27 mkimage ...` (verifies `.kext` SHA-256s and embeds `KEXTS-MANIFEST.json`), boot `verified`,
    check `pa27 merge-check <ID>`, and run `python3 tools/layer-audit.py --check --kexts DIR --base main` (verifies
    source `hw` + `.kext` Mach-O `kpi`/prelink + zero `qcom -> periph` without needing a full monolithic `xnu-slot-0`
    build). Dirty (`dirty: true`) kexts and mixed base+kext edits with an older base kernel are refused.

Enforced automatically: `tools/hooks/agent-check.py` runs `layer-audit.py --check --source-only`,
`check-nami-abi.py --check`, and `build-device-kexts.py --device redfin --check-sync` on Stop whenever `xnu/src/` or
`devices/*/kexts.toml` changes, and `tools/hooks/pre-merge-commit` runs the full `layer-audit.py --check` (`hw`,
`call`, `kpi`, about 1 s against the newest full-driver `xnu` build), `check-nami-abi.py --check`, and
`build-device-kexts.py --device redfin --check-sync` before any merge into `main`. Run them yourself after a kernel
build to catch violations early. `layer-audit.py` fails only on uses not in `tools/layer-audit.allow`; if one has to
stay, for example in a hot path, add its line with a "# why".

**Old names that are still right — and how to retire them gradually** (owner, 2026-12-27; do not copy old names into
new code, and do not launch unrelated repo-wide renames inside feature branches):
- **Opportunistic touch-driven cleanup (boy-scout rule):** whenever a task edits a file, feel free to migrate legacy
  internal `sweet_*()` symbols, comments/docstrings, sysctl help strings, and `sweet*=` boot-args (`nami*=` is already
  dual-accepted alongside `sweet*=`) in the code you touch, updating all in-repo callers in the same task.
- **Only migrate together with every parser/caller in the same commit:** klog tags (`SWEET ...`, `HakiosMetal[...]`,
  which `pa27` and trace/bench scripts parse — update regexes to match `(?:NAMI|SWEET)` or `NAMI` alongside any tag
  change) and on-phone userland paths (`sweet_*_shim.dylib`, `sweetmon`/`sweettrace`/`sweetstate`, `/var/local/sweetctl/`
  — migrate when redeploying that tool/shim, leaving a symlink/fallback during transition).
- **Keep as-is for now:**
  - `kern.sweet_venus_{on,kernel,hevc,hevc10}` and the `SweetVenus` base class symbol (inside `NamiVenus.cpp`): the video
    plug-ins in `phone/video` and `phone/camera` read them, so rename them only together;
  - the Metal core's `hakios-metal` library, `HAKIOS_METAL_*` and `HM_*` settings, and attribution in `CREDITS.md` and `metal/NOTICE`;

**Records keep the names of their day:** learnings, result logs, `tasks/archive/` and dated reports. Translate what you
take from them with `nami_names.py`. Line numbers in a brief belong to the commit it names, not to `main`.

## Verification levels

Say how each claim was checked:

- **host-only**: builds, unit tests, audits, `tools/qemu-smoke.py`.
- **verified (driver)**: a kernel probe, sysctl, klog line or register read on a real phone shows the driver is up. Necessary but
  not sufficient: haptics, camera and torch all passed driver probes while none of them yet worked from iOS.
- **verified (userland)**: seen working from iOS itself: the app, daemon, framework or UI does the thing. The preferred standard.
- **human-verified**: a person confirmed it hands-on (felt the haptic, heard the audio, saw the camera preview).

Do not call something "working" or "done" at driver level only: write "driver-verified, iOS side unchecked".

## Docs & Tracking

- `docs/learnings/INDEX.md` — live topic index of hard-won iOS 27.3 bring-up hints (`pa27 learnings`): search it before
  working out how a daemon, driver or ABI behaves;
  `docs/learnings/README.md` — what a learning is; `docs/learnings/ios16/` — read-only iOS 16.7 mirror
  (`tools/agent/mirror-ios16-learnings.py`)
- `docs/namios-architecture.md` — NamiOS layers, naming and porting to other phones
- `docs/ios27-bringup.md` — iOS 27.3 vs 16.7 gap analysis and architecture notes
- `devices/redfin/device.conf` — subsystem status table
- `docs/porting-to-your-device.md`, `docs/building-and-releasing-kexts.md` — guides for a new phone and for drivers;
  `tools/agent/localbuild/README.md` — building the kernel, shim and Metal driver
- `tasks/INDEX.md` — active bring-up roadmap and task list
- `xnu/README.md` — kernel source & base tag conventions
- `tools/mcp/README.md` — `redfin27-mcp` Linux-native OAuth 2.1 HTTP MCP server for **remote** agents (port `8788`, wraps `pa27`/`ctx27`); local WSL agents should call `pa27` and repo tools directly
