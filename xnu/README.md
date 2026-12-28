# The NamiOS kernel source

`xnu/src/` is Apple's open-source **`xnu-12377.121.6`** (APSL-2.0) with our changes as normal git commits. There are no patch files.
The tag `xnu-12377.121.6-base` marks Apple's original. **Never move or delete it:** everything below compares against it.

```sh
git diff --stat xnu-12377.121.6-base -- xnu/src/
python3 tools/xnu-diff-audit.py --summary
```

How to build: [tools/agent/localbuild/README.md](../tools/agent/localbuild/README.md). How the parts fit together:
[docs/namios-architecture.md](../docs/namios-architecture.md).

## Where our code lives

| Folder in `xnu/src/` | What |
|---|---|
| `bsd/dev/nami/core/` | Works on any phone: iOS 27 compatibility, APFS, the interfaces drivers plug into (`nami_*.h`), device-tree reader, kext loader, the `nami.*` switches |
| `bsd/dev/nami/qcom/` | Blocks of a Qualcomm chip: power, pins, buses, UFS, USB, GPU, Wi-Fi, Bluetooth, modem, audio, camera, video |
| `bsd/dev/nami/periph/` | Separate chips: panel, touch, amplifiers, haptics, NFC, fingerprint, charger, buttons, torch |
| `iokit/Kernel/arm/nami/` | IOKit classes that iOS talks to (`Nami*`, or Apple's own names where iOS looks for one) |
| `iokit/Kernel/arm/nami/qcom/` | IOKit classes that drive Qualcomm hardware: display, GPU, scaler, video |
| `osfmk/platform/nami/` | Early boot, scheduling, idle, interrupts, profiling |
| `config/MASTER.arm64.nami.MacOSX`, `pexpert/pexpert/arm64/NAMI.h` | The machine configuration, `MACHINE_CONFIG=NAMI` |
| `pexpert/pexpert/arm64/nami_board_gen.h` | Names of the board properties, without any values. Made by `tools/gen-board.py`: do not edit it |

Files are called `nami_*.c` and `Nami*.cpp`. A few keep an older name (`qcom/flame_{wlan,sta}.c`, `core/redwood_*.c`), and many C symbols
still start with `sweet_`. `python3 tools/agent/nami_names.py NAME` translates old names.

Driver files carry `optional config_nami_drivers` in `*/conf/files*` (cryptography and code signing have `config_nami_corecrypto` and
`config_nami_amfi`). `NAMI_NO_DRIVERS=1` leaves all of them out, and they are then added as [kexts](../kexts/README.md).

## How much we changed

On `main`, 28 December 2026: 406 files added (+268,221 lines, including third-party code), **107 of Apple's files changed (+2,432 / −115)**, none deleted.

| Topic | Files | + | − | What |
|---|---:|---:|---:|---|
| `build` | 24 | 290 | 32 | Makefiles, configuration, file lists, building on Linux |
| `arm64-platform` | 26 | 864 | 24 | Start-up, interrupts, traps, memory mapping, serial port |
| `iokit-hooks` | 10 | 276 | 8 | IOKit matching and start-up, C++ runtime |
| `crypto` | 0 | 0 | 0 | Nothing: `NamiCoreCrypto` registers through Apple's own interface |
| `mach` | 16 | 393 | 10 | Mach messages, scheduler, debugging |
| `vm-shared-region` | 4 | 62 | 4 | Shared cache and memory rules for iOS programs |
| `bsd-process` | 18 | 355 | 20 | Start and stop, iOS 27 system calls, processes, threads |
| `vfs-amfi-sandbox` | 9 | 192 | 17 | File system, code signing, sandbox hooks |

## Rules for Apple's files

They keep a move to Apple's next XNU release possible.

1. **Put code in our own files.** In one of Apple's files, add only a short hook that calls it.
2. **Aim for at most 100 changed lines per Apple file.** Four are above that today: `start.s`, `sched_clutch.c`, `bsd/conf/files` and
   `machine_routines.c`.
3. **Guard hooks** with `#if defined(ARM64_BOARD_CONFIG_NAMI)` or `CONFIG_NAMI`. Use `!defined(HAS_APPLE_PAC)` and similar for things true
   of any non-Apple ARM chip. `CONFIG_NAMI_BRINGUP_DEBUG` is for debugging servers. Older code says `ARM64_BOARD_CONFIG_SWEET`, which the build
   defines as well.
4. **Never delete one of Apple's files.** Switch it off in `config/MASTER*` or `*/conf/files*`.

## Check before merging

```sh
python3 tools/xnu-diff-audit.py --check                              # the tree as it is now
python3 tools/xnu-diff-audit.py --target HEAD --summary --check      # the last commit, short
python3 tools/xnu-diff-audit.py --export-patches /tmp/xnu-patches    # one patch per topic
python3 tools/layer-audit.py --check                                 # after a full kernel build
python3 tools/check-nami-abi.py --check
python3 tools/build-device-kexts.py --all-devices --check-sync
```

`xnu-diff-audit.py --check` **fails** if one of Apple's files was deleted, if a changed file belongs to no topic (add a rule to the script),
or if a topic no longer applies to Apple's original. The numbers of files and lines are only reported, unless you add
`--strict-budgets`.
