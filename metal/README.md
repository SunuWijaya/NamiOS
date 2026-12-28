# NamiOS Adreno Metal Driver (`metal/`)

Standalone Adreno Metal driver (C++ PM4/GMEM/UBWC core + Mesa 25.0.7 AIR→NIR→ir3 compiler + modular Objective-C
`MTLDevice` plugin + NativeAdreno `0x4147` transport), evolved from HakiOS `hakios-metal` (forked at `2631f5d`, MIT —
see [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE)).

| Path | What |
|---|---|
| `core/` & `include/` | C++17 Adreno PM4/GMEM/UBWC command, render, compute, texture, shader cache, and framecap core |
| `plugin/` | Modular Objective-C Metal bundle (`HMPlugin*.m` + `Info.plist`; builds `NamiMetal.bundle` / `NamiMetalDevice`) |
| `compiler/` | Mesa 25.0.7 AIR→NIR frontend (`air/`), A6xx `ir3` / Darwin patches, `build-mesa.sh`, `gen-fixtures.sh` |
| `transport/` | `hakios::metal::Transport` over NativeAdreno ABI (`NativeAdrenoABI.h`, `native_adreno_transport.{hpp,cpp}`) + Linux host fake-GPU e2e tests (`transport/tests/`) |
| `tests/` | Linux host tests against a fake GPU (`core/fake_gpu.cpp`) |
| `bench/` | `hmbench`, `blurbench`, `hm-env.default`, `mkmetallib.py`, `mkseed.sh`, `hm-install.sh`, `build.sh` |
| `tools/` | Host & on-device compiler/sweep/seed tools (`hm-seed.cpp`, `drawbench.cpp`, `sweep.cpp`, `probe.cpp`, `kernels/`) |
| `build.sh` & `Makefile` | Host test runner + iOS arm64 static library, probe, and Metal plugin bundle build |

## Test and build

```sh
make -C metal test                       # the driver core
make -j4 -C metal/transport/tests all    # commands, compute and drawing through the kernel interface, against a fake GPU
```

This needs only a C++ compiler, no Apple SDK, and takes a few minutes the first time. Tests of the shader compiler itself need Mesa and are
skipped here; the `metal-mesa` build below runs them. The driver for the phone is built with
[`tools/agent/localbuild/build.sh`](../tools/agent/localbuild/README.md), from committed code:

```sh
tools/agent/localbuild/build.sh hmesa REF          # Mesa and the shader compiler: first time, or after a change in compiler/
tools/agent/localbuild/build.sh metal-mesa REF     # host tests, then NamiMetal.bundle in the result's bench/ folder
```

`tests/fixtures/a620/*_air.hpp` holds the compiler's expected output for the Adreno 620; `compiler_test` and stage 6 of the on-phone
probe compare against it. `tools/check-a6xx.py` needs a header that Mesa generates and is not part of these runs.

On the phone, `hm3dtest` draws real scenes through Metal and checks the pixels ([docs/tools.md](../docs/tools.md)).

## Supported GPUs

`ChipInfo` in [`include/hakios-metal/a6xx_compute.hpp`](include/hakios-metal/a6xx_compute.hpp) has one row per GPU. The driver picks it from
the chip ID that the kernel reports.

| GPU | Chip ID | State |
|---|---|---|
| Adreno 620 (Pixel 5, 4a 5G, 5a) | `0x0602xxxx` | Verified on the Pixel 5 |
| Adreno 618 (Pixel 4a) | `0x060108xx` | Values from Mesa, never run on a phone here |
| Adreno 640 (Pixel 4) | `0x060400xx` | Values from Mesa, never run on a phone here |
| Adreno 635 | `0x060305xx` | HakiOS's own GPU, not run here |

**To add one,** copy the nearest row, take the values from Mesa's `freedreno_devices.py` and the GPU memory size from Linux'
`a6xx_catalog.c`, and add the same chip to `xnu/src/bsd/dev/nami/qcom/nami_a6xx_catalog.h`. Wrong register values can hang the GPU, so try
a new row on an image booted from RAM.

The Adreno 620 differs from the 635 in ways that shape this driver: no LRZ feedback, no early preamble, no cubic texture filter in
hardware, and 64 instruction groups of program preload. Early depth rejection (LRZ) is on by default; `HM_LRZ=0` turns it off.

## Cache maintenance

These GPUs do not see the CPU's caches, so somebody has to write them back and discard them.

- **Buffers the driver makes** are write-combined and need nothing.
- **IOSurfaces** are the kernel's job. `nami.gpu.surf_coh` is 2 by default: the kernel cleans a surface before the GPU uses it, but only if the CPU
  wrote to it, and `IOSurfaceLock` waits for the GPU and then discards the CPU's stale copy. 1 does the same without waiting for the GPU.
  With 0 the driver does it all for every submission, which is correct but slow. `nami.gpu.surf_coh_stats` shows how much was skipped.
- **Other memory shared with an app** keeps the app's cached mapping, and the driver cleans it around each submission.

## On the phone

The kernel's IOAccelerator (`NamiAccelerator`, registry name `IOAcceleratorES`) names the plug-in: `MetalPluginName` =
`NamiMetal`, class `NamiMetalDevice`. Metal.framework loads `/System/Library/Extensions/NamiMetal.bundle` in every process
that uses Metal. There is one driver and no fallback,
so a driver that crashes in backboardd or SpringBoard has nothing to fall back to. Try a new build on a RAM-booted image.

`plugin/HMPluginEnv.m` + `hm_env_parse.h` set each process up before the core reads its settings:

| path (/var/local/hmetal/...) | what |
|---|---|
| `env` | the one settings file. `KEY=V` backboardd only; `*:KEY=V` every process; `NAME[,NAME2]:KEY=V` those processes (`getprogname`). A key set in the process's own environment wins. Live copy: `state/redfin.toml`; template for new images: `bench/hm-env.default` (keep them the same) |
| `luma-boost` | `1`: CoreAnimation's luma boost pass on; absent or other: off (default). backboardd looks every 2 s |
| `cache/` | compiled stages, written by backboardd (`HM_PREWARM=1`); a read-only seed for the others, whose own cache is `$DARWIN_USER_CACHE_DIR/hakios-metal-cache` |
| `cache/src/`, `cache/bc/` | (`HM_CACHE_MANIFEST=1`) what each stage was made from, so the pre-warm can remake it after a key change. Phone-only data (Apple bitcode): never commit it |
| `cache-seed/` | read-only stages for every process, looked in after `cache/` (`HAKIOS_METAL_CACHE_SEED`); made by `bench/mkseed.sh compile` or `harvest` |

`HM_CA_DEEP_FB`, `HM_CA_FB_COMPRESSION` and `HM_CA_IOSURFACE_COMPRESSION` = 0 keep CoreAnimation from making the deep and
compressed surfaces this GPU cannot use; backboardd also reads `CA_BACKDROP_SCALE` and `CA_DISABLE_THROTTLE`.

**Install with `pa27 put`** (a copy, then a rename; `bench/hm-install.sh` does the same for a whole build folder with its
cache seed), never over the file in place. A Mach-O overwritten while processes map
it keeps the kernel's signature blob of the old file: new pages fail their hashes (`CODE SIGNING: cs_invalid_page ...` in
the klog), the process loses CS_VALID, and its first TCC request aborts it.

**Names that stayed:** the core is still the `hakios-metal` library (`include/hakios-metal/`, namespace `hakios::metal`,
`HAKIOS_METAL_*` and `HM_*` settings, `HMPlugin*.m`), after the MIT project it comes from. The driver's klog lines still
start with `HakiosMetal[process pid ...]`: tools parse that tag.

Several processes at once: each opens its own client (IOAcceleratorES type 0x4147) with its own 4 GiB GPU window (64
windows) and buffers from the one kernel pool. All submit to the one ring, so another process's earlier work (a surface it
drew) is ordered before ours. A surface made elsewhere is imported as the caller's own pages
("Cache maintenance" above). The stage cache writes `.tmp` + rename, so nobody reads half a file.

## hmbench and blurbench (`bench/`)

`hmbench --device hm` runs one Metal workload into a BGRA8 1080x2340 IOSurface: W1 an empty command buffer, W2 a clear pass,
W3 40 textured blended quads, W4 200 small draws, W5 and up full-screen layers (see the top of `hmbench.m`). It loads
`/System/Library/Extensions/NamiMetal.bundle`; `HMB_BUNDLE=PATH` tries another build without installing it. Lines:
`RESULT dev wl draws enc_us us/draw commit_us done_ms gpu_ms fps1 fps3 checksum`. `blurbench` times QuartzCore's narrow blur
passes the same way.

- It makes the device as Metal.framework does (NSBundle, `-initWithAcceleratorPort:`), then sends what `MTLAddDevice` would:
  `initLimits`, `initGPUFamilySupport`, `initFeatureQueries`.
- Shaders are the driver's own AIR (`tools/kernels/`), packed by `bench/mkmetallib.py`: no Apple metallib. The metallib header
  must be iOS's (platform 1, 2.7, os 0x82).
- `bench/ca-variants.py` reads QuartzCore's `default.metallib` and `default.pipelinelib` copied off the phone and shows which
  pre-specialised variant a pipeline label picks. It was written for the older single-file plug-in.

## Stage cache (hm-cache)

The key a stage is filed under is the bitcode, its function constants, IBO_BASE, the known buffer (a specialisation's
configuration) and `hm-stage-format N mesa VERSION+PATCHES` (compiler.cpp `HAKIOS_METAL_CACHE_FORMAT`, BUMP BY HAND when
codegen, a lowering, the AIR front end's output or the Stage/Kernel layout changes; the Mesa id comes from build.sh).
Compute kernels (compileAir: ycbcr_decode, xr_decode, apps' compute pipelines) are filed the same way since hm-int3, IBO_BASE
= kKernelCacheTag ("KRNL"); their manifests are re-made by compileAir in the pre-warm and in hm-seed. Format 2 = hm-int3.
A plug-in or core rebuild that changes no codegen keeps the cache. `HM_CACHE_KEY=build` = the old per-build key.
Switches (all core env, set in `/var/local/hmetal/env`): `HM_CACHE_VERIFY=N` (1 in N hits compiled again in the
background; "hm-cache: STALE ..." when it differs, the file replaced), `HM_STAGE_MEMO=1` (+`HM_STAGE_MEMO_MB=48`),
`HM_CACHE_MANIFEST=1`, `HM_COMPILE_SPLIT=1` (background threads on their own ir3 compiler: the render thread never waits
behind one). Host tool `out/bench/seed/hm-seed` (`build CACHE SEED`, `time LIB FN ...`, `compile`, `rewarm`).

## HM_PERF: profiling events for sweettrace (ws-hm-perf)

Default off: `HM_PERF` unset or `0` is the old behaviour byte for byte (no stamp, no extra GPU command, no event).
Set it in `/var/local/hmetal/env` (e.g. `HM_PERF=0xf`) and restart the process. Events are kdebug, class 0x21
subclass 0xA6 (debugid `0x21A6xxxx`, code << 2), recorded by `sweettrace`; `include/hakios-metal/perf.hpp` has the format.

| Bit | What |
|---|---|
| 1 | CP_ALWAYS_ON_COUNTER at each Metal encoder's start and end (end after CP_WAIT_FOR_IDLE; with a GMEM pass open, at its close), one queue buffer a command buffer. Completion: code 1 HM_ENC (start/end ticks, `kind<<56 \| seq<<16 \| encoder`, label FNV-1a), code 2 HM_LABEL (once a hash), code 3 HM_CB (the existing per-CB stamps, seq, kernel fence), code 7 HM_CAL (GPU ticks, mach_absolute_time, transport ns) at each calibration. GPUStartTime/GPUEndTime (and kernelStart/EndTime) become the GPU's own times. |
| 2 | code 4 HM_PASS as each draw pass closes: sysmem/GMEM, bins, samples, size, colour count, depth/stencil, load/store bits. |
| 4 | code 5 HM_SHADER for each stage/kernel compileStage/compileAir hands out (ir3 stats when compiled now, bit 63 set; Kernel fields for cache/memo hits). |
| 8 | the counters in sysctl `nami.gpu.gpuperf_regs` (`G:C@slot=0xLO ...`, at most 15, re-read once a second) read with each stamp; code 6 HM_CTR deltas (index in bits 56-63, `~0` unused). |

Bits 2 and 4 alone add no GPU command. Encoders merged into one pass, parallel render sub-encoders and buffers appended
to another are not split: they share their pass's stamps or have none.
