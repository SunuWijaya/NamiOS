# Tools

Made by `tools/agent/tools-doc.py` from each file's own header: change the file, not this page, then run
`python3 -I tools/agent/tools-doc.py`. Run a tool with `--help`, or read its header, for how to use it.

## Read a saved log, trace or dump

They read files you already have, so they work without `pa27` and without a phone.

| Tool | What it does |
|---|---|
| [`tools/agent/logdigest.py`](../tools/agent/logdigest.py) | A short digest of a big log, so an agent reads ~30 lines instead of thousands. |
| [`tools/agent/scanout-agg.py`](../tools/agent/scanout-agg.py) | Frame timing between two klog times (seconds): vsyncs per frame, p50/p95, jitter, touch-to-latch delay, big-core use and vsync lock. |
| [`tools/agent/fps-parse.py`](../tools/agent/fps-parse.py) | One row from the lines between 'fpsbench-start RUN' and 'fpsbench-end RUN', per gesture phase |
| [`tools/agent/gpu-owners.py`](../tools/agent/gpu-owners.py) | Per-phase, per-process GPU busy from a klog (SWEET PHASE + SWEET GPU: 5s lines). |
| [`tools/agent/pace-k5.py`](../tools/agent/pace-k5.py) | xnu 1114 pacing ring (SWEET PACE: f lines from nami.display.pace\_dump=1) per fpsbench phase. |
| [`tools/agent/nfc-oslog.sh`](../tools/agent/nfc-oslog.sh) | Parse an iOS unified log pulled from the phone and list the NFC (nfcd / com.apple.nfc) lines with timestamps. |
| [`tools/agent/spindump-sym.py`](../tools/agent/spindump-sym.py) | Symbolicate an on-phone spindump report. |
| [`tools/agent/nami-trace.py`](../tools/agent/nami-trace.py) | Read a sweettrace file (phone/tools/sweettrace.c, kdebug: sched, IPC, interrupts and 0994's display/GPU/touch events) and show who wakes whom in the frame chain. |
| [`tools/agent/nami-cpu.py`](../tools/agent/nami-cpu.py) | CPU-side view of a sweettrace: where each CPU's time goes (thread / idle / interrupts), which cores the UI threads run on, how long they wait runnable before getting a core, how often they're ... |
| [`tools/agent/irq-pc.py`](../tools/agent/irq-pc.py) | CPU-01: where a thread spends its CPU, from the interrupted PC that every DBG\_MACH\_EXCP\_INTR start event carries (arg2 = pc, arg3 = 1 for user mode). |
| [`tools/agent/io-attrib.py`](../tools/agent/io-attrib.py) | Who does the disk I/O in a sweettrace (DSP-05). |
| [`tools/agent/wake-lat.py`](../tools/agent/wake-lat.py) | CPU-01: what a wake-up costs. |
| [`tools/agent/swtr-syscalls.py`](../tools/agent/swtr-syscalls.py) | System calls, failures and paths in a sweettrace file recorded with -S -c 3/1 (USR-13). |
| [`tools/agent/swtr-reduce.py`](../tools/agent/swtr-reduce.py) | Keep only what nami-trace.py needs for the frame chain of the given processes (default backboardd SpringBoard Preferences): all 0994 events, IPC kmsg info, the MACH\_IPC\_MSG\_SEND / RECV events |
| [`tools/agent/swtr_perfetto.py`](../tools/agent/swtr_perfetto.py) | One timeline of a sweettrace recording for ui.perfetto.dev (or chrome://tracing): open OUT.json there. |
| [`tools/agent/frame-causes.py`](../tools/agent/frame-causes.py) | Why frames slipped (>= 2 vsyncs) during gesture animations (GPU-28). |
| [`tools/agent/frames-export.py`](../tools/agent/frames-export.py) | Per-frame rows from nami-trace.py reports (the 'per-frame critical path' table) for the frame-budget dashboard: {label, i, t\_ms, interval\_ms, vsyncs, gpu\_ms, bb\_ms}. |
| [`tools/agent/anim-settle.py`](../tools/agent/anim-settle.py) | SpringBoard settle window (700 ms after each swipe's last TOUCH) split by phase: 'scroll' = a SpringBoard display link with interval 1 |
| [`tools/agent/session-analyse.py`](../tools/agent/session-analyse.py) | Slow-moment finder for a free-form UI session (pa session) or any sweettrace. |
| [`tools/agent/fatx.py`](../tools/agent/fatx.py) | Read-only FAT12/16 extractor (stdlib only). |
| [`tools/agent/prof/bb-frame.py`](../tools/agent/prof/bb-frame.py) | Per displayed backboardd frame: start (CA 0x003 on the display thread) -> deferred submit -> GPU done |
| [`tools/agent/prof/tsample-sym.py`](../tools/agent/prof/tsample-sym.py) | Symbolicated profile of a phone/tools/tsample dump (pa27 sh '/var/local/bin/tsample PROC N US [THREAD]' > TS.txt; pa27 get it). |
| [`tools/agent/prof/tsample-top.py`](../tools/agent/prof/tsample-top.py) | Summarize `tsample` output into top leaf/inclusive frames per loaded image. |
| [`tools/soc-args.py`](../tools/soc-args.py) | The SM7250 (lito) addresses the redfin port hard-codes, read back from a phone's own flattened device tree, so that they can be cross-checked (the HakiOS vayu port's soc.args convention). |
| [`tools/fdt.py`](../tools/fdt.py) | Read a flattened device tree (the live FDT from the phone). |
| [`tools/hfsx.c`](../tools/hfsx.c) | Read files out of an HFS+/HFSX volume without mounting it. |

## Look at a running phone

They reach the phone through `pa27` or the command server.

| Tool | What it does |
|---|---|
| [`tools/agent/klog.py`](../tools/agent/klog.py) | Read the running kernel's log ring through the file server's /dev/pmem. |
| [`tools/agent/klog-tail.py`](../tools/agent/klog-tail.py) | The last BYTES (default 65536) of the running kernel's log ring to stdout, with two small /dev/pmem reads instead of klog.py's 4 MiB |
| [`tools/agent/lastlog.sh`](../tools/agent/lastlog.sh) | The previous boot's klog from the reset-surviving copy in the alt\_ramoops carve-out (xnu 1311 stall-det, LASTLOG: 0xb8241000, two 2 MB slots, bsd/dev/nami/qcom/sweet\_ufs.c). |
| [`tools/agent/netlog-rx.py`](../tools/agent/netlog-rx.py) | Receive the kernel's NETLOG (xnu 1313 stall-det: every klog line as UDP 192.168.7.2 -> 192.168.7.1:6666, sent by the kernel itself over ue0) and write LOGDIR/netlog-\<date>-\<time>.txt, each line ... |
| [`tools/agent/crashdump.py`](../tools/agent/crashdump.py) | Save, list, and inspect crash dumps when the phone drops to fastboot. |
| [`tools/agent/pstk.py`](../tools/agent/pstk.py) | Pstack every phone process whose path contains NAME, symbolicate with ipsw + the iOS 27.3 (24C69) shared cache in ~/redfin27-work/dsc (or $DSC), write OUT. |
| [`tools/agent/wake-top.sh`](../tools/agent/wake-top.sh) | Symbolised nami.power.wake\_top (xnu 1310 kernel\_task wakeup profiler) from the phone. |
| [`tools/agent/pmu.py`](../tools/agent/pmu.py) | CPU performance counters of the phone (nami.power.pmu, bsd/dev/nami/qcom/sweet\_pmu.c, GPU-32) as rates. |
| [`tools/agent/nami-prof.py`](../tools/agent/nami-prof.py) | Profiles from the kernel sampler (xnu 0991, p prof) on redfin. |
| [`tools/agent/mdp-layers.py`](../tools/agent/mdp-layers.py) | The frame the display engine (MDP/DPU at 0x0ae00000) composes, from its own registers (read-only). |
| [`tools/agent/fb-shot.py`](../tools/agent/fb-shot.py) | Panel-buffer dump (/dev/pmem 0xa0000000, 1088x2340 BGRA, stride 4352; same layout as agent/tmp/fb2png.py) -> PNG |
| [`tools/agent/hand-trace.py`](../tools/agent/hand-trace.py) | Interactive start/stop real hand-swipe kdebug + klog trace (GPU-24). |
| [`tools/agent/labtrace.sh`](../tools/agent/labtrace.sh) | One exp-run.py trace on the phone (exp-run.py copies this file to /var/tmp/labtrace.sh over ssh and runs it with /bin/sh). |
| [`tools/agent/pa-session.sh`](../tools/agent/pa-session.sh) | Free-form UI session recorder (called as `pa session ...`; also runs on its own). |
| [`tools/agent/touch-replay.py`](../tools/agent/touch-replay.py) | Replay a recorded touch stream on the phone, sample for sample, with its own timing (GPU-28). |
| [`tools/agent/twrp-hfs.py`](../tools/agent/twrp-hfs.py) | List or copy files of the iOS 16 root (HFS+ on userdata) while the phone is in TWRP. |
| [`tools/agent/pwr-drain.sh`](../tools/agent/pwr-drain.sh) | PWR-03 repeatable battery drain & top-waker sampler (survives USB unplug). |
| [`tools/agent/namistate.sh`](../tools/agent/namistate.sh) | One machine-readable dump of the phone's managed state for tools/agent/state.py. |
| [`tools/agent/sym-setup.sh`](../tools/agent/sym-setup.sh) | Symbolication kit in WSL for iOS 27.3 (24C69): ipsw (blacktop) + arm64e dyld shared cache from the Cryptex/OS DMGs. |
| [`tools/agent/bt-spike.sh`](../tools/agent/bt-spike.sh) | What does iOS 27.3's Bluetooth stack (bluetoothd, BlueTool, wirelessproxd, ...) expect from the hardware? |
| [`tools/agent/usb-wedge-repro.sh`](../tools/agent/usb-wedge-repro.sh) | USB-01 reproducer for the USB-Ethernet bulk-IN wedge: N pulls of a SIZE MB random file over USB (pa27 get, ssh cat). |
| [`tools/agent/nfc-on.sh`](../tools/agent/nfc-on.sh) | Switch the NFC persona on (test settings, reset at reboot) and restart nfcd. |
| [`tools/agent/install-modem-rfc.sh`](../tools/agent/install-modem-rfc.sh) | Put the modem's per-board RF card (RFC) modules on the phone, so that the TFTP server in wland (phone/wifi/tftp.c) can serve them. |
| [`tools/agent/sweetmon/collector.py`](../tools/agent/sweetmon/collector.py) | sweetmon collector (PC/WSL side): keeps one connection to the phone's sweetmon daemon |
| [`tools/agent/sweetmon/fakephone.py`](../tools/agent/sweetmon/fakephone.py) | A fake sweetmon daemon (the phone side of docs/redfin/sweetmon.md) for testing the collector and the dashboard without the phone. |
| [`tools/agent/sweetmon/e2e-test.sh`](../tools/agent/sweetmon/e2e-test.sh) | collector.py against fakephone.py on loopback (usb=127.0.0.2, wifi=127.0.0.3), every API endpoint with curl, trace round trips compared with cmp. |
| [`tools/agent/prof/boot-count.sh`](../tools/agent/prof/boot-count.sh) | KRN-15. RAM-boots IMAGE N times through pa27 and classifies each boot: good  the modem's and the audio DSP's TrustZone calls returned, no stuck core up to klog time UNTIL\_S |
| [`tools/flame-cmd.py`](../tools/flame-cmd.py) | Send commands to the phone's command server (bsd/dev/nami/qcom/sweet\_usb.c, udp 192.168.7.2:5141) and show the results from the live log (udp 5140). |
| [`tools/redfin-recon.sh`](../tools/redfin-recon.sh) | Collect the Pixel 5 (redfin) facts the port needs but the kernel source can't give |
| [`tools/redfin-backup.ps1`](../tools/redfin-backup.ps1) | Back up every Pixel 5 (redfin) partition except userdata and super, from TWRP. |

## Benchmarks and A/B experiments

They drive the phone through a fixed script and compare results.

| Tool | What it does |
|---|---|
| [`tools/agent/redfin-fpsbench.sh`](../tools/agent/redfin-fpsbench.sh) | Fixed touch script over the kernel command server, then one row in logs/fpsbench2.tsv and the median/spread of all rows with the same LABEL (run it N times for "repeat N"). |
| [`tools/agent/bench-pace.py`](../tools/agent/bench-pace.py) | Frame consistency during interaction, from the kernel's per-frame pacing ring (xnu 1114/1118, nami.display.pace\_trace 13 + nami.display.pace\_dump=1 after each phase; redfin-fpsbench.sh v4 does both). |
| [`tools/agent/realuse-bench.py`](../tools/agent/realuse-bench.py) | 180 Hz owner-style continuous-gesture benchmark (GPU-23). |
| [`tools/agent/replay-bench.py`](../tools/agent/replay-bench.py) | A benchmark made of a real person's session (GPU-28): the touch stream recorded by `pa session` (touch-replay.py extract) is played back sample for sample by the kernel |
| [`tools/agent/transition-bench.py`](../tools/agent/transition-bench.py) | Lock/Home/NC/CC transition benchmark from the kernel's 5 s telemetry (GPU-07). |
| [`tools/agent/leg-ab.py`](../tools/agent/leg-ab.py) | CPU-01: interleaved A/B of one runtime sysctl while paging the Home screen, in one boot, about 15 s a leg (ABBA order). |
| [`tools/agent/sleep-ab.py`](../tools/agent/sleep-ab.py) | A/B windows of system sleep on the cable (tasks/PWR-24.md). |
| [`tools/agent/exp-run.py`](../tools/agent/exp-run.py) | Run a whole A/B experiment on the phone with no LLM in the loop (u-lab). |
| [`tools/agent/exp-agg.py`](../tools/agent/exp-agg.py) | One row per (experiment, variant, scene): medians over valid rounds (frames > 0). |

## GPU and shaders

| Tool | What it does |
|---|---|
| [`tools/agent/hm-trace.py`](../tools/agent/hm-trace.py) | Read hakios-metal's HM\_TRACE dumps (ws-hm-trace) and say where the time went. |
| [`tools/agent/hm-passes.py`](../tools/agent/hm-passes.py) | Per-pass / per-encoder GPU breakdown from hakios-metal's HM\_PERF kdebug events in a sweettrace file. |
| [`tools/agent/rd-summary.py`](../tools/agent/rd-summary.py) | One submission's command stream (an hm HM\_RD\_DUMP or Turnip FD\_RD\_DUMP .rd / .rd.gz), summarised per render pass, so that hm and Turnip drawing the same frame can be compared line by line |
| [`tools/agent/prof/prof.sh`](../tools/agent/prof/prof.sh) | GPU-01 per-pass profile: HM\_TRACE=2 + draw timestamps, a ring dump before/after each scene, pulled to OUT |
| [`tools/agent/prof/prof-an.py`](../tools/agent/prof/prof-an.py) | Per scene: frames' GPU, passes by signature, draws by (program, area class). |
| [`tools/agent/prof/mainpass.py`](../tools/agent/prof/mainpass.py) | Per HM\_TRACE dump, GPU time per frame (p50, p90) and of the full-screen passes with 8 or more draws, split by GMEM and direct (sysmem) rendering. |
| [`tools/agent/prof/frame.py`](../tools/agent/prof/frame.py) | One frame of a HM\_TRACE dump, the one at GPU-time quantile Q (0.5 median, 1 slowest): its passes with their GPU times, and with a third argument every draw. |
| [`tools/agent/prof/drawcost.py`](../tools/agent/prof/drawcost.py) | Per draw index of the big passes (WxH, default 1125x2436, >= N draws, default 40) in an HM\_TRACE=2 + HM\_TRACE\_DRAW\_TS=1 trace |
| [`tools/agent/prof/framecap.py`](../tools/agent/prof/framecap.py) | Parse and analyze NamiMetal binary per-call frame captures (.hmcap). |
| [`tools/agent/prof/repeats.py`](../tools/agent/prof/repeats.py) | Which render passes of a framecap draw the same pixels as in the frame before? |
| [`tools/agent/prof/perfrun.sh`](../tools/agent/prof/perfrun.sh) | Set the GPU counter selection, run each hmbench workload (60 frames), print the counters' deltas per workload (named). |
| [`tools/agent/prof/texmatrix.sh`](../tools/agent/prof/texmatrix.sh) | hmbench5 (hmbench with --src/--rt/--size) over the source-texture kinds and render targets CoreAnimation uses, at its display pass size (1125x2436); one RESULT line per cell -> stdout |
| [`tools/agent/prof/mosaic.sh`](../tools/agent/prof/mosaic.sh) | 2-second on-device pixel-exact GPU regression gate (no backboardd restart). |
| [`tools/agent/prof/smoke.sh`](../tools/agent/prof/smoke.sh) | ~12 min of use after a graphics change -- the v4 bench once, the Metal apps |
| [`tools/agent/prof/abshots.sh`](../tools/agent/prof/abshots.sh) | Pixel check of an env switch. |
| [`tools/agent/prof/abshots-ctl.sh`](../tools/agent/prof/abshots-ctl.sh) | Noise control for abshots.sh -- one restart with KEY=V and the display linear, then two App Library screenshots a few seconds apart (same process, same setting): what differs between them is noise. |
| [`tools/agent/prof/abshots-diff.py`](../tools/agent/prof/abshots-diff.py) | Per pair, pixels that differ, the largest channel difference, and the box they lie in (the status bar's clock changes between shots: a box at the top is that). |
| [`tools/agent/prof/ir3sweep.sh`](../tools/agent/prof/ir3sweep.sh) | Build (if needed) and run ir3sweep on WSL against the local hmesa host build, targeting Adreno 620 (0x06020000) by default with zero phone interaction. |
| [`tools/agent/prof/ir3sweep.cpp`](../tools/agent/prof/ir3sweep.cpp) | Zero-phone host-side AIR -> NIR -> ir3 shader cost sweep for Adreno 620 (0x06020000). |
| [`tools/agent/prof/ir3sweep-diff.py`](../tools/agent/prof/ir3sweep-diff.py) | Compare two `ir3sweep.sh --tsv` runs. |
| [`tools/agent/prof/stagedis.cpp`](../tools/agent/prof/stagedis.cpp) | Disassemble NamiMetal .stage cache entries (compiler.cpp stageCacheBlob: magic, Stage, words) and print each stage's inputs, outputs, register footprint and wave size. |
| [`tools/metallib.py`](../tools/metallib.py) | List a .metallib's functions or extract one function's AIR bitcode. |
| [`tools/agent/re/metal-api-gap.py`](../tools/agent/re/metal-api-gap.py) | Metal selectors Apple's driver has and NamiMetal does not, with who calls them on iOS 27.3. |

## Programs that run on the phone: diagnostics

Built by `phone/tools/build.sh`.

| Tool | What it does |
|---|---|
| [`phone/tools/build.sh`](../phone/tools/build.sh) | SYS-03: the iOS 16 (ios-redfin phone/tools, 2026-12-16) on-phone debugging tools, rebuilt for iOS 27.3 with the localbuild toolchain (ios-cc, iPhoneOS27 SDK), signed ad hoc |
| [`phone/tools/a2s.c`](../phone/tools/a2s.c) | Shared-cache addresses (from pstack, any process: one slide per boot) to image and nearest symbol via dladdr, after loading the frameworks a renderer uses. |
| [`phone/tools/dirtyprobe.c`](../phone/tools/dirtyprobe.c) | Do a file's pages come clean after they are written back? |
| [`phone/tools/imgdump.c`](../phone/tools/imgdump.c) | The code of a shared-cache library as it is in memory, for disassembly on the PC, and symbol lookups. |
| [`phone/tools/membw.c`](../phone/tools/membw.c) | CPU memory bandwidth (reads and copies of buffers far larger than the caches), to see where the DDR clock sits (RPMh BCM MC0/SH0 votes). |
| [`phone/tools/memlat.c`](../phone/tools/memlat.c) | Load-to-use latency (random pointer chase, 64-byte lines) and one-thread read bandwidth per buffer size, with the core each round ran on. |
| [`phone/tools/memwarn.c`](../phone/tools/memwarn.c) | System memory pressure by hand (kern.memorypressure\_manual\_trigger, development kernels). |
| [`phone/tools/mgask.c`](../phone/tools/mgask.c) | What MobileGestalt answers on this phone, as an app would see it. |
| [`phone/tools/pdcread.c`](../phone/tools/pdcread.c) | Ask the modem which carrier configuration (MCFG / "MBN") it has selected and which ones it stores. |
| [`phone/tools/pdptest.c`](../phone/tools/pdptest.c) | Checks for the pdp\_ip cellular interfaces of xnu patch 1075 (sweetbb & 0x10). |
| [`phone/tools/pimg.c`](../phone/tools/pimg.c) | The images dyld has loaded into PID (load address + path), from the task's dyld\_all\_image\_infos. |
| [`phone/tools/pmem.c`](../phone/tools/pmem.c) | 32-bit peek/poke of physical addresses (registers included) through /dev/pmem (boot-arg sweetpmem=1). |
| [`phone/tools/pmemsnap.c`](../phone/tools/pmemsnap.c) | A screenshot of the surface the display scans, without the read's own black lines (ws-cam-lines). |
| [`phone/tools/pstack.c`](../phone/tools/pstack.c) | Every thread's pc/lr and frame-pointer backtrace, plus the shared cache slide, for symbolication on the Mac (tools/flame-pstack.sh does both). |
| [`phone/tools/psx.c`](../phone/tools/psx.c) | Processes on iOS without /proc (toybox ps needs it). |
| [`phone/tools/pvm.c`](../phone/tools/pvm.c) | A vmmap -summary of sorts (redfin ws-cam-leak). |
| [`phone/tools/qmilisten.c`](../phone/tools/qmilisten.c) | Offer one QMI service to the modem for a while and print what the modem asks of it. |
| [`phone/tools/scaleshift.c`](../phone/tools/scaleshift.c) | Where the scaler (IOSurfaceAccelerator) puts a picture, in source pixels, against a centre-aligned scale. |
| [`phone/tools/sctl.c`](../phone/tools/sctl.c) | Read or write one sysctl (toybox has no sysctl; Apple's is not on the image). |
| [`phone/tools/simpin.c`](../phone/tools/simpin.c) | SIM PIN client for wland's PIN socket (cell.c, pin=1), for unattended test cycles. |
| [`phone/tools/surfinuse.c`](../phone/tools/surfinuse.c) | IOSurfaceIsInUse probe for xnu 1258 (nami.display.surf\_inuse). |
| [`phone/tools/sweetmon.c`](../phone/tools/sweetmon.c) | Low-overhead monitor daemon for the redfin port (design and wire protocol: docs/redfin/sweetmon.md). |
| [`phone/tools/sweetstate.c`](../phone/tools/sweetstate.c) | The parts of the state dump (phone/tools/sweetstate.sh) a shell cannot do. |
| [`phone/tools/sweettrace.c`](../phone/tools/sweettrace.c) | Record a kdebug trace for the frame-pacing analysis (tools/agent/nami-trace.py). |
| [`phone/tools/tprobe.c`](../phone/tools/tprobe.c) | Does time pass the same way for everyone on the phone? |
| [`phone/tools/tsample.c`](../phone/tools/tsample.c) | A sampling profiler for one process (iOS has no `sample`). |
| [`phone/tools/autolock.m`](../phone/tools/autolock.m) | Settings > Display & Brightness > Auto-Lock without the UI, through ManagedConfiguration as Settings does (MCProfileConnection, setting "maxInactivity"; profiled stores it and tells SpringBoard). |
| [`phone/tools/avplay.m`](../phone/tools/avplay.m) | Does a file play through the stock AVPlayer, and does its video come out? |
| [`phone/tools/dylibtest.m`](../phone/tools/dylibtest.m) | Load a library in this process and walk what libobjc made of it (tools/dsc-relink.py, FS-07). |
| [`phone/tools/esptest.m`](../phone/tools/esptest.m) | One of Apple's Espresso networks on the CPU engine and on the GPU engine, compared layer by layer, so that a wrong kernel is found by name. |
| [`phone/tools/hm3dtest.m`](../phone/tools/hm3dtest.m) | The Metal features a 3D engine leans on, each drawn or copied offscreen and read back, on one plug-in bundle loaded into this process alone. |
| [`phone/tools/icostress.m`](../phone/tools/icostress.m) | Draw app icons over and over in this process, as iconservicesagent does, and count the ones that differ. |
| [`phone/tools/lsreg.m`](../phone/tools/lsreg.m) | LaunchServices registration on the phone (no uicache on iOS). |
| [`phone/tools/mic_test.m`](../phone/tools/mic_test.m) | Records the default input through iOS (AudioQueue, 48 kHz mono S16) and says what it heard. |
| [`phone/tools/mpstest.m`](../phone/tools/mpstest.m) | MetalPerformanceShaders' network kernels, one at a time, against the same arithmetic on the CPU, on one plug-in bundle loaded into this process alone. |
| [`phone/tools/nettest.m`](../phone/tools/nettest.m) | Is there internet, layer by layer: DNS (getaddrinfo, via mDNSResponder), TCP to port 80, then an HTTPS GET through NSURLSession (CFNetwork + TLS, what apps use). |
| [`phone/tools/openapp.m`](../phone/tools/openapp.m) | Launch an app by bundle id through FrontBoard (no icon tap needed). |
| [`phone/tools/oslog.m`](../phone/tools/oslog.m) | Stream the unified log (there is no `log` on iOS), like `log stream`. |
| [`phone/tools/oslogshow.m`](../phone/tools/oslogshow.m) | Read the \*persisted\* unified log (like `log show`), not the live stream. |
| [`phone/tools/prefs.m`](../phone/tools/prefs.m) | read/write CFPreferences through cfprefsd (no `defaults` on iOS). |
| [`phone/tools/scaletest.m`](../phone/tools/scaletest.m) | A drawn picture scaled into a pixel buffer by each route the image frameworks use, and what arrived. |
| [`phone/tools/scap.m`](../phone/tools/scap.m) | What iOS shows, drawn again by the render server into a surface of its own: works with UBWC scanout on and restarts nothing |
| [`phone/tools/scapburst.m`](../phone/tools/scapburst.m) | Looks for parts of the screen that flash. |
| [`phone/tools/uiprobe.m`](../phone/tools/uiprobe.m) | On-device UI target & static/moving detector via AXRuntime. |
| [`phone/tools/visiontest.m`](../phone/tools/visiontest.m) | Vision requests on one drawn picture, their results as hashes, so that two runs under different HM\_\* variables can be compared: a network that ran on the GPU rightly gives the same numbers every time. |
| [`phone/tools/vtdecode.m`](../phone/tools/vtdecode.m) | Can this phone decode video, how fast, and in hardware or software? |
| [`phone/tools/vtenc_test.c`](../phone/tools/vtenc_test.c) | A VTCompressionSession the way a recording makes one, through whatever encoder VideoToolbox picks |

## Programs that run on the phone: parts of the port

| Tool | What it does |
|---|---|
| [`phone/tools/imsdcm.c`](../phone/tools/imsdcm.c) | Stand in for Android's imsdatadaemon so that the modem's own IMS (VoLTE) can get its data connection (TEL-06). |
| [`phone/tools/netsvc.m`](../phone/tools/netsvc.m) | Make a configured interface a network service iOS uses: publishes it in configd's dynamic store, as IPConfiguration would for a configured interface, so IPMonitor makes it primary |
| [`phone/tools/xtrafetch.m`](../phone/tools/xtrafetch.m) | Download Qualcomm/Google XTRA3 GNSS predicted-orbit data directly on-device and ask the kernel GNSS bridge (1307, nami.net.loc\_reload) to re-read /var/local/loc.on. |
| [`phone/namictl/namictl.c`](../phone/namictl/namictl.c) | The root helper behind SweetControl.app. |
| [`phone/namictl/build.sh`](../phone/namictl/build.sh) | ws-n-ctl: SweetControl.app (settings menu) and its setuid helper namictl, into phone/namictl/out. |
| [`phone/audio/audio_plugin.c`](../phone/audio/audio_plugin.c) | RedwoodAudio.driver: the output device of iOS on this machine. |
| [`phone/audio/build.sh`](../phone/audio/build.sh) | Build RedwoodAudio.driver (CoreAudio HAL plug-in) for iOS 27.3 (arm64e + 8-byte LC\_SYMTAB.stroff + ad-hoc signed). |
| [`phone/bt/bluetool.c`](../phone/bt/bluetool.c) | A stand-in for /usr/sbin/BlueTool on redfin (WCN3998, not a Broadcom chip). |
| [`phone/bt/build.sh`](../phone/bt/build.sh) | Build bluetool (BlueTool stand-in) for iOS 27.3 (arm64e + 8-byte LC\_SYMTAB.stroff + ad-hoc signed) into phone/bt/out. |
| [`phone/haptics/SweetHaptics.m`](../phone/haptics/SweetHaptics.m) | NamiHaptics.dylib: UIKit haptic feedback and the system vibrate sound on redfin's DRV2624 motor. |
| [`phone/haptics/build.sh`](../phone/haptics/build.sh) | Build NamiHaptics.dylib for iOS 27.3 (arm64e + 8-byte LC\_SYMTAB.stroff + ad-hoc signed) into phone/haptics/out. |
| [`phone/fps/SweetFPS.m`](../phone/fps/SweetFPS.m) | NamiFPS.dylib (DSP-02, ported from ios-redfin phone/fps/SweetFPS.m): Rewrites UIKit / app 60 fps CADisplayLink requests onto Pixel 5's 90 Hz display heartbeat on iOS 27.3. |
| [`phone/fps/heic_vt.c`](../phone/fps/heic_vt.c) | Route CMPhoto HEIC decoding through VideoToolbox software decompression instead of VideoToolbox's tile decoder on iOS 27.3 (24C69). |
| [`phone/fps/build.sh`](../phone/fps/build.sh) | Build NamiFPS.dylib for iOS 27.3 (arm64e + 8-byte LC\_SYMTAB.stroff + ad-hoc signed) into phone/fps/out. |
| [`phone/ios27-shims/sweet_backlight_shim.c`](../phone/ios27-shims/sweet_backlight_shim.c) | SpringBoard display-mode completion & idle-timer bring-up shim for iOS 27.3. |
| [`phone/ios27-shims/sweet_cb_barrier.c`](../phone/ios27-shims/sweet_cb_barrier.c) | Bounds -[CBXpcConnection \_sendBarrier] to 100 ms when bluetoothd is silent. |
| [`phone/ios27-shims/sweet_mad_shim.c`](../phone/ios27-shims/sweet_mad_shim.c) | Mobileactivationd `-[DeviceType should_hactivate]` bring-up shim for iOS 27.3. |
| [`phone/ios27-shims/sweet_poster_shim.c`](../phone/ios27-shims/sweet_poster_shim.c) | PosterBoard CollectionsPoster fallback shim when Metal is inactive. |
| [`phone/ios27-shims/build.sh`](../phone/ios27-shims/build.sh) | Cross-compile the iOS 27.3 bring-up ObjC runtime shims for arm64 iOS and ad-hoc sign with ldid. |
| [`phone/store/runmobile.c`](../phone/store/runmobile.c) | Run a command as the mobile user (501) from a root shell. |
| [`phone/store/sapd-wrap.c`](../phone/store/sapd-wrap.c) | Lightweight root wrapper for /var/local/sapd/sapd-ios.real (iOS 27.3 USR-13). |
| [`phone/store/sweetfp.c`](../phone/store/sweetfp.c) | Sweetfpdecrypt — App Store FairPlay binary decryptor for ios27-redfin. |
| [`phone/store/sweetfpcd.c`](../phone/store/sweetfpcd.c) | Namifpcd — instant kqueue (EVFILT\_VNODE) FairPlay decrypt daemon for iOS 27.3 App Store installs. |
| [`phone/store/appleid-construct.m`](../phone/store/appleid-construct.m) | Materialize primary com.apple.account.AppleAccount from an already-authenticated com.apple.account.idms account in Accounts3.sqlite |
| [`phone/store/sweet_icloud_shim.m`](../phone/store/sweet_icloud_shim.m) | Standalone iCloud NAC/Absinthe, Settings, cdpd & Clean Sign-Out shim (USR-19). |
| [`phone/store/sweet_mescal_shim.m`](../phone/store/sweet_mescal_shim.m) | Minimal iOS 27.3 App Store / Mescal / Keychain shim (USR-13). |
| [`phone/store/build.sh`](../phone/store/build.sh) | Cross-compile USR-13 store helpers (sapd-ios wrapper, appleid-construct, sweet\_mescal\_shim.dylib) for iOS 27.3 arm64e. |
| [`phone/store/build-nac-deps.sh`](../phone/store/build-nac-deps.sh) | Cross-compile standalone ARM64 NAC dependencies for iOS 27.3 (arm64 non-PAC) |
| [`phone/store/build-sap-deps.sh`](../phone/store/build-sap-deps.sh) | Cross-compile clean-room Store SAP-200 + KBSYNC dependencies for iOS 27.3 (arm64 non-PAC) |
| [`phone/store/mkfpfixture.py`](../phone/store/mkfpfixture.py) | Build a fake FairPlay-encrypted app bundle to test sweetfpdecrypt. |

## Build a kernel, kexts and a boot image

| Tool | What it does |
|---|---|
| [`tools/agent/localbuild/setup.sh`](../tools/agent/localbuild/setup.sh) | Toolchain for local builds, as the user (the apt packages come from the phone agent's build-apt). |
| [`tools/agent/localbuild/build.sh`](../tools/agent/localbuild/build.sh) | Local builds on Linux. build.sh TARGET [REF]       TARGET shim / userland / xnu / xnu-tree / metal / hmetal / hmesa / metal-mesa / hmetal-mesa / ios27-userland;  REF branch or commit |
| [`tools/agent/localbuild/lb.sh`](../tools/agent/localbuild/lb.sh) | Local builds of the redfin port in WSL (Linux), without a Mac or GitHub's macOS runners. |
| [`tools/agent/localbuild/xnu.sh`](../tools/agent/localbuild/xnu.sh) | The SWEET kernel (xnu-12377.121.6 in REPO/xnu/src, DEVELOPMENT ARM64 SWEET) on Linux. |
| [`tools/agent/localbuild/env.sh`](../tools/agent/localbuild/env.sh) | Sourced by setup.sh and build.sh: where everything lives on the build host. |
| [`tools/agent/localbuild/tc.py`](../tools/agent/localbuild/tc.py) | Run one step of UniXNU's scripts/linux/setup-toolchain.py as the user, into our prefix (no root, no /usr/bin shims). |
| [`tools/agent/localbuild/diag.sh`](../tools/agent/localbuild/diag.sh) | Scratch commands that the agent action build-diag runs in the build environment; edit it for the question at hand. |
| [`tools/build-device-kexts.py`](../tools/build-device-kexts.py) | Build all drop-in `.kext` bundles selected in `devices/<device>/kexts.toml` from the central `kexts/` registry and validate them together against a zero-driver `NAMI_NO_DRIVERS=1` base kernel |
| [`tools/mk-nami-kext.py`](../tools/mk-nami-kext.py) | Compile one or more C/C++ NamiOS driver sources into a standalone relocatable ARM64 Mach-O `.kext` binary |
| [`tools/nami-kext-link.py`](../tools/nami-kext-link.py) | Host-side drop-in kext prelinker & validator for NamiOS (SYS-29). |
| [`tools/mk-release.py`](../tools/mk-release.py) | One-command reproducible NamiOS OSS Release Packager (SYS-31). |
| [`tools/build-site.py`](../tools/build-site.py) | Build the project website (GitHub Pages) from site/, the device packs, the kext registry and the GitHub releases. |
| [`tools/mkadt.py`](../tools/mkadt.py) | Build the minimal Apple Device Tree that SWEET xnu-12377 needs to boot iOS 27.3 on redfin (Pixel 5). |
| [`tools/mkpayload.py`](../tools/mkpayload.py) | Pack an xnu kernel Mach-O + ADT into the payload the sweet shim boots. |
| [`tools/lz4py.py`](../tools/lz4py.py) | Pure-Python LZ4 frame (de)compression for the shim slot of boot images (no lz4 module or binary needed). |
| [`tools/gen-board.py`](../tools/gen-board.py) | Generate (or verify) xnu/src/pexpert/pexpert/arm64/nami\_board\_gen.h from devices/\<codename>/device.toml. |
| [`tools/fdt-to-device.py`](../tools/fdt-to-device.py) | Generate a starter NamiOS device pack (device.toml, kexts.toml, device.conf, pull-soc.sh) from a phone's pulled Linux Flattened Device Tree (/sys/firmware/fdt). |
| [`tools/adt.py`](../tools/adt.py) | Apple Device Tree (ADT) tools. |
| [`tools/adt-mesa.py`](../tools/adt-mesa.py) | Add (or remove) IODeviceTree:/arm-io/mesa in an existing flat ADT (SweetMesa / Touch ID persona, opt-in). |
| [`tools/unpack_bootv2.py`](../tools/unpack_bootv2.py) | Unpack an Android boot image header v0-v2 into kernel/ramdisk/second/dtb + header.txt. |
| [`tools/qemu-smoke.py`](../tools/qemu-smoke.py) | SYS-24: Repeatable host-only QEMU virt smoke test for driverless NamiOS (NAMI\_NO\_DRIVERS=1). |
| [`tools/agent/mkimage.py`](../tools/agent/mkimage.py) | A bootable redfin image, made locally (WSL) by repacking BASE (default r47a) with another kernel (u-lab; the phone agent's `mkimage` action runs this). |

## Build the iOS root

| Tool | What it does |
|---|---|
| [`tools/mkios27root-wsl.sh`](../tools/mkios27root-wsl.sh) | Build the iOS 27.3 (24C69, iPhone12,3 / D421AP) root image for Pixel 5 (`sda20` / `ios27`, 45.11 GiB) natively in WSL/Linux as native APFS |
| [`tools/mkapfs.py`](../tools/mkapfs.py) | Build an APFS container image from directory trees (for sweet\_apfs R/O and R/W volumes). |
| [`tools/apfs-grow.py`](../tools/apfs-grow.py) | Offline APFS container growth and verification tool (FS-07 Step 4). |
| [`tools/remotezip.py`](../tools/remotezip.py) | List or extract single members of a remote zip (e.g. an IPSW) via HTTP range requests. |
| [`tools/ios_profile.py`](../tools/ios_profile.py) | iOS build profiles (SYS-35): where the kernel's in-memory patches of iOS userland go, per iOS build. |
| [`tools/dsc_reader.py`](../tools/dsc_reader.py) | Read-only view of a split arm64e dyld shared cache (iOS 27, slide info v5): memory by address, pointer slots, images, sections and exports. |
| [`tools/dsc-relink.py`](../tools/dsc-relink.py) | Turn one dylib of a (pac-stripped) dyld shared cache back into a Mach-O that dyld can load from disk. |
| [`tools/fix-ios27-macho.py`](../tools/fix-ios27-macho.py) | Align LC\_SYMTAB.stroff to 8 bytes (required by Darwin 25/iOS 27 dyld), optionally tag cpusubtype = 0x80000002 |
| [`tools/launchd-add-job.py`](../tools/launchd-add-job.py) | Add (or replace) one LaunchDaemons job in a copy of the phone's launchd.plist. |
| [`tools/launchd-fips-noverify.py`](../tools/launchd-fips-noverify.py) | Give launchd's embedded Boot task "fips" (/usr/libexec/cc\_fips\_test) the -N option; --no-reboot-task removes RebootOnSuccess from Boot task NAME. |
| [`tools/ios27root/gen-launchd-plist.py`](../tools/ios27root/gen-launchd-plist.py) | The Pixel 5 iOS 27.3 (24C69) /System/Library/xpc/launchd.plist, from the stock one. |
| [`tools/pacstrip/pacstrip.c`](../tools/pacstrip/pacstrip.c) | Make arm64e code run on a CPU without pointer authentication or FEAT\_LRCPC |
| [`tools/pacstrip/fips26.py`](../tools/pacstrip/fips26.py) | Corecrypto's FIPS self test passing again on the rewritten dyld shared cache. |
| [`tools/namitool/namitool.c`](../tools/namitool/namitool.c) | The part of building an iOS system that is too slow for Python, in one small program with no library behind it, for Linux, macOS and Windows (tools/namitool/build.py builds all of them). |
| [`tools/namitool/build.py`](../tools/namitool/build.py) | Build namitool, the installer's native helper, for this computer or for every system the installer runs on. |

## Check the repository

| Tool | What it does |
|---|---|
| [`tools/validate-repo.py`](../tools/validate-repo.py) | Validate repository integrity, patch sequences, and script syntax. |
| [`tools/layer-audit.py`](../tools/layer-audit.py) | Keep the NamiOS kernel layers separable (AGENTS.md "Keep layers separable"; task SYS-12). |
| [`tools/check-nami-abi.py`](../tools/check-nami-abi.py) | Static ABI versioning coverage audit for NamiOS driver registration interfaces (SYS-23). |
| [`tools/xnu-diff-audit.py`](../tools/xnu-diff-audit.py) | Audit XNU kernel diff hygiene and rebaseability against stock Apple XNU. |
| [`tools/docs-gen.py`](../tools/docs-gen.py) | Make a device's status page out of its device.conf (the HakiOS vayu port's convention), so the status is said in one place. |
| [`tools/agent/secret-scan.py`](../tools/agent/secret-scan.py) | Scan repo text, staged changes, or a commit range for accidental PII, secrets, and private files. |
| [`tools/agent/nami_names.py`](../tools/agent/nami_names.py) | Old names (Sweet\*, kern.sweet\_\*, HakiosMetal, phone/hmetal/...) \<-> NamiOS names (AGENTS.md "NamiOS names"). |
| [`tools/agent/tools-doc.py`](../tools/agent/tools-doc.py) | Make docs/tools.md: every script and phone program of the repo, grouped by what it is for. |

## The maintainer's setup

Parts of `pa27` and `ctx27`: task tracking, locks and shared state. Contributors do not need them. `pa27 help` and `ctx27 help` list the commands.

| Tool | What it does |
|---|---|
| [`tools/agent/pa`](../tools/agent/pa) | The phone agent as a direct command (native Linux/WSL). |
| [`tools/agent/phone-agent.sh`](../tools/agent/phone-agent.sh) | Lets Claude drive the phone from this WSL session through the shared project folder. |
| [`tools/agent/ctx.py`](../tools/agent/ctx.py) | Read the ios27-redfin code in small, exact pieces (the code-side twin of `pa27 digest`). |
| [`tools/agent/palock.py`](../tools/agent/palock.py) | Deadlock-free resource-scoped POSIX locks, crash-safe barriers, and short TTL leases for WSL `pa`. |
| [`tools/agent/phonelog.py`](../tools/agent/phonelog.py) | What was done to the phone, by whom, and which kernel is really running. |
| [`tools/agent/state.py`](../tools/agent/state.py) | The redfin phone's desired state (state/redfin.toml, in git) against what is on the phone. |
| [`tools/agent/record-check.py`](../tools/agent/record-check.py) | Does state/redfin.toml still say what finished tasks left on the phone? |
| [`tools/agent/track.py`](../tools/agent/track.py) | Task checkpoints and learnings, committed straight to main so every session sees them at once. |
| [`tools/agent/train.py`](../tools/agent/train.py) | Phase 3 ephemeral multi-patch kernel train packer, coalescer, ctx ref publisher, and bounded auto-bisect. |
| [`tools/agent/testrunner.py`](../tools/agent/testrunner.py) | Phase 3 declarative multi-agent build + overlay/train + partitioned test runner (`pa test`). |
| [`tools/agent/pa-cap.py`](../tools/agent/pa-cap.py) | Pa's output cap. Everything goes to FILE; stdout gets at most MAX lines (head + tail, lines cut to 300 chars) and the path when anything was cut. |
| [`tools/agent/pa-tidy.py`](../tools/agent/pa-tidy.py) | Find what can be archived in the project folder and WSL, and (only with --apply) move it to an attic. |
| [`tools/agent/pf-env.sh`](../tools/agent/pf-env.sh) | Source optional local workspace config (~/.config/ios27-redfin/env) without overriding explicit PF27/IOS27\_PF. |
| [`tools/agent/pf_env.py`](../tools/agent/pf_env.py) | Load local workspace settings (PF, WIFI\_HOST) from env or ~/.config/ios27-redfin/env. |
| [`tools/agent/mirror-ios16-learnings.py`](../tools/agent/mirror-ios16-learnings.py) | Copy ios-redfin's (iOS 16.7) docs/learnings into docs/learnings/ios16/ of this checkout. |
| [`tools/agent/gemini-watch.py`](../tools/agent/gemini-watch.py) | Block until the owner's Gemini browser tab needs attention, then print why (one JSON line) and exit 0. |
