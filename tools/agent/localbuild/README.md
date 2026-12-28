# Local builds on Linux

Builds the kernel, boot shim, Metal driver and phone programs on Linux or WSL2, without a Mac. The last tested system is Ubuntu
26.04 on WSL2.

```bash
tools/agent/localbuild/build.sh TARGET [REF]
```

> **`REF` is a branch or commit and defaults to `main`. Only committed code is built.** From a task branch, always name it, or you
> build `main` by accident.

## Targets

| Target | Builds |
|---|---|
| `xnu` | The kernel with all drivers in it, `kernel.development.nami.gz` |
| `xnu` with `NAMI_NO_DRIVERS=1` | The base kernel that drop-in kexts are linked onto |
| `shim` | The boot shim, `shim-Image.lz4`, and two test images that start only the shim |
| `hmesa` | Mesa 25.0.7 and the Metal shader compiler. Needed once before `metal-mesa`, and again after a change in `metal/compiler/` |
| `metal-mesa` (same as `hmetal-mesa`) | The Metal driver with host tests; `NamiMetal.bundle` is in the result's `bench/` folder |
| `metal` (same as `hmetal`) | The Metal library and its tests without the shader compiler |
| `userland` | SSH, shell and phone tools |
| `ios27-userland` | Everything NamiOS puts into the iOS file system. Needs the mounted iOS system image and pinned files from the maintainer's machine |
| `xnu-tree` | A kernel from another git tree (`XNU_TREE_URL`) |

Kexts have their own tool, `tools/build-device-kexts.py`: see [the kext guide](../../../docs/building-and-releasing-kexts.md).

## Set up once

1. **Packages:** the list is `BUILD_APT` in [`phone-agent.sh`](../phone-agent.sh). `lb.sh env` shows what is missing.
2. **Apple SDKs:** `xtool setup` unpacks the iPhoneOS and macOS SDKs from an Xcode `.xip` that you download yourself. They are not in
   this repository.
3. **Toolchain:** `bash tools/agent/localbuild/setup.sh all`. It builds a patched clang, which is the slow part (about 30 to 40 minutes on 16
   threads), Apple's linker, `mig`, `iig`, `ldid` and Rust, without root. For the kernel alone, `setup.sh xnu-tools` is enough.
4. **Your clone:** builds fetch from `~/ios27-redfin`. If yours is elsewhere, set `REPO_URL=/path/to/clone`.

| Folder | What | Change it with |
|---|---|---|
| `~/redfin27-build/` | Sources, work folders, compiler cache | `BR` |
| `~/redfin27-build/toolchain/` | Toolchain (`~/redfin-build/toolchain/` is used if it exists) | `TC` |
| `~/ios27-redfin-data/builds/` | Results | `PF27` |

## Build a kernel

```bash
# all drivers built in
tools/agent/localbuild/build.sh xnu task/MY-BRANCH

# base kernel for kexts
NAMI_NO_DRIVERS=1 LB_SUFFIX=-nodrivers tools/agent/localbuild/build.sh xnu task/MY-BRANCH
```

`LB_SUFFIX` is added to the name of the result folder. **Without it, the base kernel overwrites the full kernel of the same commit.**

A first build takes a few minutes. After that only changed files are compiled, usually in well under a minute.

| Setting | Effect |
|---|---|
| `XNU_CLEAN=1` | Start from scratch. Needed after a change in `config/MASTER*` |
| `XNU_KEEP_GOING=0` | Stop at the first error |
| `JOBS=N` | Number of parallel compilers. Use fewer if memory is short |
| `PA_CCACHE=0` | Do not use the compiler cache |

Two full kernels can build at the same time, in `work/xnu-slot-0` and `work/xnu-slot-1`; a third waits. The base kernel always builds in
`work/xnu-nodrivers`, **which all branches share**: kexts compile against the headers of whatever was built there last.

## Results

Each build gets a folder `builds/<TARGET>/<REF>-<commit>/`:

| File | What |
|---|---|
| `BUILD.txt` | Commit, time and `result ok` or `result FAILED`. Look here first |
| `build.log` | The full log |
| `SHA256SUMS` | Checksums of the results |
| `errors.txt`, `errors-context.txt`, `tail.txt` | Kernel only, after a failure: the compiler errors, the same with context, and the end of the log |
| `COMPILER.txt`, `KLOG_PA.txt` | Kernel only: compiler and flags, and where the kernel log lies in memory |
| `PRIVATE-OVERLAY.txt` | Kernel only: private patches applied on top; `none` in a normal clone |

Try a kernel in QEMU before you put it on a phone: `python3 tools/qemu-smoke.py --kernel FILE` (base kernel only).

On the maintainer's machine, `pa27 build TARGET REF` starts the same build in the background.

## How the kernel build works

- [UniXNU](https://github.com/UniXNU/UniXNU) provides the Linux ports of Apple's build tools. `env.sh` pins the commit. Our clang adds
  `__builtin_xnu_type_*`, which XNU needs and other clangs lack.
- `xnu.sh` exports `xnu/src/` at `REF` and copies only changed files into the work folder, so `make` stays incremental. A few edits
  that only Linux needs are made there and logged as `linux:`. They never reach git.
- XNU's headers and small support libraries are built once into `work/xnu-sdk` and shared by all builds.
- **The kernel must run on the oldest supported core,** the Cortex-A55. Clang would choose Apple M1 for this target and use
  instructions these phones do not have, which crashes at the first log message. So everything is built with `-mcpu=generic`, and
  a check after linking fails the build if it finds an instruction those cores lack.
- iOS programs are linked with the linker that `xtool` ships, because Ubuntu's cannot read the iOS 27 SDK. They are signed with `ldid`.

## Files

| File | What |
|---|---|
| `build.sh` | One build: fetches `REF`, picks a work folder, builds, stores the result |
| `xnu.sh` | The kernel build itself |
| `setup.sh`, `tc.py` | Build the toolchain, all or in steps: `unixnu probe llvm cctools mig iig hostcc shims ldid rust` |
| `env.sh` | Paths, pinned versions, compiler cache |
| `lb.sh` | Wrapper used by `pa27`; `lb.sh env` reports what is installed |
| `bin/` | Stand-ins for Apple's `xcrun`, `codesign`, `nm`, `strip` and others |
| `ios27-bootstrap.sha256` | Checksums of the pinned files that `ios27-userland` imports |
| `diag.sh`, `patch-skip-allow.txt` | Leftovers: a scratch script, and a list used only for old branches with `xnu/patches/` |
