# Learnings: build

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa27 learn build --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-15 18:42 · AGT-01/antigravity · r27-55 (B371D859) · observed
xnu-12377 makedefs/MakeInc.rule unconditionally passes -MJ $(@:o=o.json), causing ccache to reject 99.96% of compiles as uncacheable unless xnu-clang-ccache strips -MJ <arg>. Also interactive shells source ~/.config/ios-redfin/env (exporting PF=/mnt/d/ClaudeProjects/iOS_Pixel5), so ios27-redfin tools must isolate PF27/~/ios27-redfin-data from inherited iOS 16 PF.
Evidence: ccache -sv ~/redfin27-build/ccache (0/17454 hits); /proc/13429/environ (2026-12-15)
- confirmed 2026-12-16 14:51 by AGT-02/claude on r27-73 (002308F4)

### L2 · 2026-12-17 01:40 · GPU-09/claude · r27-84 (FFA23322) · observed
A weak stub in xnu/src/bsd/dev/sweet_krn04_stubs.c must keep the kind (function or variable) and the ABI of the real symbol. The linker resolves a name with no strong definition to the stub, whatever its type, and does not warn. On main-f0d1755 the stubs defined sweet_pace_sched and sweet_pace_tick_abs as void functions in __TEXT_EXEC, while sweet_fb_sysctl.c and SweetFramebuffer.cpp declare them as extern uint32_t/uint64_t and write them (adr x10,_sweet_pace_sched; str w9,[x10] in sysctl_sweet_pace_trace). Any write of kern.sweet_pace_trace, even 0, therefore stores into read-only kernel text and panics; that is why fpsbench v4 (perf L4) panicked. The pace stubs also had wrong parameters (sweet_pace_wake_read(out[8]) memset 64 bytes over the caller's 3 locals). The real definitions had never been ported from ios-redfin sched_prim.c 5183-5285. To check a stub, run 'llvm-nm -m' on the kernel: a name declared as a variable must show (__DATA,...), not (__TEXT_EXEC,__text) weak external. A regex pass over the 108 function stubs found no other name declared extern as a variable elsewhere.
Evidence: llvm-nm -m / llvm-objdump of builds/xnu/main-f0d1755bc6 kernel (_sweet_pace_sched fffffe0007702480 __TEXT_EXEC weak; str w9,[x10] at sysctl_sweet_pace_trace+0xe0); task/GPU-09 8d42d1c build task_GPU-09-8d42d1c357: _sweet_pace_sched/_sweet_pace_tick_abs now __DATA,__common

### L3 · 2026-12-17 18:40 · KRN-05/gemini · r27-93 (F3F52735) · observed
When tools/agent/localbuild/bin/xnu-clang-ccache strips -MJ <file>.o.json so ccache can cache xnu-12377 compiles (build L1), MakeInc.kernel:245 still runs sed over every <file>.o.json in *.filelist to build compile_commands.json and fails on any newly added translation unit unless the wrapper creates a stub .o.json on rc=0.
Evidence: builds/xnu/task_KRN-05-83b5daba0c/tail.txt (sed: can't read sweet_{task_helpers,emulate,vproxy}.o.json) vs builds/xnu/task_KRN-05-31bb8ca54b (result ok in 9 s); task/KRN-05 31bb8ca

### L4 · 2026-12-23 07:58 · GPU-32/claude · r27-gpu32-3 (AF98B793) · observed
Incremental xnu builds ignore a change of config/MASTER.arm64.sweet.MacOSX: the build reports ok but links objects compiled with the old options, or a mix that fails at link. A config change needs a clean build (XNU_CLEAN=1 in the systemd user environment before pa27 build, unset after).
Evidence: GPU-32: first lean build still called recount_enter_user; clean build dropped it and shrank the kernel 22.7 -> 20.5 MB

### L5 · 2026-12-26 16:47 · SYS-10/antigravity · r27-sys10-1 (5BE4EE67) · observed
xnu/src/bsd/sweet_hfs (options SWEET_HFS, 78 files) is unused on iOS 27.3 APFS roots and can be omitted cleanly via XNU_CLEAN=1 (build L4); removing it shrinks kernel.development.sweet.gz from 7.2 MB to 7.0 MB and brings bsd/conf/files from 128 down to 88 modified lines under xnu-diff-audit.py.
Evidence: task/SYS-10 62dc04f9; builds/xnu/task_SYS-10-3a8bcb725c booted verified as r27-sys10-1 (5BE4EE67, APFS root, panic 0, CRASH 0)

### L6 · 2026-12-26 17:00 · SYS-10/antigravity · r27-sys10-2 (CBA65576) · observed
options CONFIG_NAMI_BRINGUP_DEBUG (enabled in BSD_DEV/BSD_DEBUG, off in BSD_RELEASE) gates the bring-up debug servers sweet_files.c, sweet_poke.c, and sweet_pmem.c; sweet_mem.c must stay standard because it provides live GPU/IOSurface coherency switches (kern.sweet_surf_coh, sweet_ui90_on), not debug tools. Also pexpert/pexpert/arm64/nami_board_gen.h wraps C-only string and ULL macros in #ifndef ASSEMBLER because SWEET.h is included from assembly.
Evidence: task/SYS-10 4c55fdf5; XNU_CLEAN=1 build builds/xnu/task_SYS-10-4c55fdf5d1 ok in 145s; xnu-diff-audit.py --check PASS

### L7 · 2026-12-26 17:14 · SYS-10/antigravity · r27-sys10-3 (AE0905D9) · observed
MACHINE_CONFIG=NAMI (MASTER.arm64.nami.MacOSX, pexpert/arm64/NAMI.h, output kernel.<cfg>.nami) defines -DARM64_BOARD_CONFIG_NAMI -DARM64_BOARD_CONFIG_SWEET -DCONFIG_NAMI=1 in makedefs/MakeInc.def; libkern/conf/Makefile.template also checks CURRENT_MACHINE_CONFIG for BearSSL include paths. Custom XNU drivers now live under bsd/dev/nami/{core,qcom,periph}/, osfmk/platform/nami/, and iokit/Kernel/arm/nami/ with shared -I paths in {bsd,iokit,osfmk}/conf/Makefile.template.
Evidence: task/SYS-10 aa309d04..e7d1af8f; builds/xnu/task_SYS-10-e7d1af8f27/kernel.development.nami.gz (ISA check ok) booted verified as r27-sys10-3 (AE0905D9, panic 0, CRASH 0, minimal 8-flag cmdline); xnu-diff-audit.py --check PASS

### L8 · 2026-12-26 18:58 · SYS-10/claude · r27-sys10-7 (94AF8382) · observed
build.sh ios27-userland needs two things outside the repo or it fails after compiling: the stock launchd.plist from a mounted 24C69 system DMG (apfs-fuse ~/redfin27-work/pwr25-sys/141-81209-101.dmg ~/redfin27-work/mnt-sys, gone after a WSL restart) and six pinned bootstrap binaries under IOS27_BOOTSTRAP_HOME. The same pinned files are in var/local/bin of any earlier builds/ios27-userland/*/ whose build was ok, laid out by the ORIGIN column of ios27-bootstrap.sha256.
Evidence: SYS-10 2026-12-26: builds a6faa2327c FAILED twice (no stock launchd.plist, missing pinned dash), then ok with copies from task_SYS-04-a52fbe4bfd

### L9 · 2026-12-27 01:52 · SYS-12/claude · r27-gpu57-1 (8CA14EF0) · observed
Apple's kext export lists (xnu/src/config/*.exports) are a much steadier interface than kernel-internal functions: of 209 Apple symbols the qcom/ and periph/ drivers use, 154 are in the public lists (BSDKernel, IOKit, Libkern, Mach) and 17 in Private/Unsupported, and all 171 were already exported in xnu-8796.141.3 (iOS 16 era), 10063, 11215, 11417 and 12377.1.9. Same name does not prove same behaviour or struct layout. Our drivers compile with XNU_KERNEL_PRIVATE, so SYSCTL_*, LCK_*_DECLARE and kalloc_type macros expand to unexported functions (_sysctl_register_oid_early, _lck_mtx_startup_init, _kalloc_ext): that comes from the build mode, not from the driver's code.
Evidence: SYS-12: llvm-nm on xnu-slot-0 objects against config/*.exports of the public apple-oss-distributions/xnu tags; tools/layer-audit.py --list kpi

### L10 · 2026-12-27 03:42 · SYS-12/antigravity · r27-sys12-s24b (19F77229) · observed
Moving or adding files in xnu/src/bsd/conf/files on an incremental build slot (~/redfin27-build/work/xnu-slot-*) leaves stale build/xnu.obj/DEVELOPMENT_ARM64_NAMI/bsd/DEVELOPMENT/Makefile, Makedep, and per-file .d/.o depfiles pointing at the old paths, failing make with 'No rule to make target ...'. Removing only bsd/DEVELOPMENT/Makefile, Makedep, and the moved files' .o/.d fixes the build in ~30 s without needing XNU_CLEAN=1.
Evidence: SYS-12 step 2 incremental build in xnu-slot-0 (f8889459) failed with No rule to make target bsd/dev/nami/core/flame_sta.c; removing bsd/DEVELOPMENT/{Makefile,Makedep} and moved .o/.d rebuilt cleanly in 29 s

### L11 · 2026-12-27 04:42 · SYS-12/antigravity · r27-sys14-3 (8619A0AA) · observed
XNU's iokit/ build emits C++ dependency files as <Name>.cpd (not <Name>.d) alongside <Name>.cpo, so moving .cpp files in iokit/conf/files.arm64 leaves stale iokit/DEVELOPMENT/{Makefile,Makedep,<Name>.cpd,<Name>.cpo} rules that fail incremental slot builds with 'No rule to make target' (extending build L10). Also iokit/IOKit/IOLib.h expands the public exported kext macros IOMallocData/IOMallocZeroData to _IOMalloc_internal under XNU_KERNEL_PRIVATE (like kalloc_data -> _kalloc_ext), and on XNU_TARGET_OS_OSX ifnet_allocate_extended() in bsd/net/kpi_interface.c automatically promotes exported init.framer = ether_frameout to ether_frameout_extended.
Evidence: task/SYS-12 66855eec..cb3bc767: task_SYS-12-0463f5ebdd failed on stale Sweet{Framebuffer,Accelerator,M2Scaler,Venus}.cpd until removed; IOLib.h:299-303; kpi_interface.c:398; task_SYS-12-f7b795d139 ok in 27s

### L12 · 2026-12-27 05:06 · SYS-12/antigravity · r27-sys12-final2 (358130A0) · observed
pa27 mkimage NAME KERNEL_DIR without a BASE argument defaults to the boot-slot flashed fallback (currently pre-SYS-13 r27-pwr27-1), whose shim does not pass live FDT (NAMIFDT) to XNU. On post-SYS-16 kernels, booting without NAMIFDT leaves sweet_gpool.c with 0 MB GPU pool below 4 GiB, causing scanout/FastRPC/sound allocs to fail and devicerecoverytool to trigger a userspace restart (~72s); pass an FDT-shim base (e.g. r27-sys14-3 or r27-sys12-final2) until an FDT-shim build is flashed.
Evidence: r27-sys12-final (base r27-pwr27-1: 0 MB GPU pool, devicerecoverytool restart at 72s in netlog-20261227-045751.txt) vs r27-sys12-final2 (same kernel e74d94ae on base r27-sys14-3: 7 scanout slots, 0 panics/CRASH, full UI/net/audio/TouchID)

### L13 · 2026-12-27 12:13 · SYS-22/antigravity · r27-sys19-1 (439F8EA9) · observed
NAMI_NO_DRIVERS=1 tools/agent/localbuild/build.sh xnu REF compiles into $WORK/xnu-nodrivers while taking xnu-slot-0.lock, and writes its output to the same $PF27/builds/xnu/<REF>-<sha>/ directory as a normal build—overwriting the full kernel.development.nami.gz (~7.35 MB) with the driverless one (~6.26 MB). Always re-run a normal build.sh xnu REF afterwards before pa27 mkimage or layer-audit.py --check so the bootable artifact and newest build slot contain all drivers.
Evidence: task/SYS-22 978f3b56: NAMI_NO_DRIVERS=1 build overwrote builds/xnu/task_SYS-22-978f3b5655/kernel.development.nami.gz (6257022 B, sha 61d5e291) after normal build (7349912 B, sha a8646f5e); re-running normal build.sh restored 7349912 B (a8646f5e) in 14 s and layer-audit passed.

### L14 · 2026-12-27 16:05 · SYS-30/antigravity · r27-sys30-1 (8BFE1FF2) · observed
XNU builds each component (bsd, osfmk, iokit) into a flat per-component object directory (build/xnu.obj/*/<comp>/DEVELOPMENT/<stem>.o), so distinct subdirectories under xnu/src/bsd/dev/nami/ (e.g. core/ vs qcom/ or periph/) cannot share the same file stem; drivers whose subsystem already has a core/nami_<subsys>.c must use layer-qualified basenames (qcom/nami_qcom_*.c, periph/nami_periph_*.c) and a clean build (XNU_CLEAN=1) after renames so stale old .o/.cpo files do not remain for tools/layer-audit.py
Evidence: task/SYS-30 222e9d4e..0457f707: 6 collisions (qcom/nami_qcom_{cpufreq,gpu,pmu,sensors}.c, periph/nami_periph_{haptic,nfc}.c); XNU_CLEAN=1 build ok in 51s and layer-audit.py --check call:0 kpi:0 hw:5/0

### L15 · 2026-12-27 18:54 · SYS-33/antigravity · r27-sys32-1 (BCCC7018) · observed
Each XNU component Makefile (bsd/conf/Makefile, iokit/conf/Makefile, libkern/conf/Makefile) invokes SETUP/config/doconf separately, so  (-nami-no-drivers under NAMI_NO_DRIVERS=1) must be forwarded in every component Makefile whose conf/files uses optional config_nami_* options; omitting it in libkern/conf/Makefile silently linked config_nami_corecrypto objects into xnu-nodrivers while bsd/ and iokit/ omitted theirs, causing a duplicate register_crypto_functions() panic when NamiCoreCrypto.kext loaded.
Evidence: task/SYS-33 d7035258: xnu-nodrivers libkern/DEVELOPMENT/config.DEVELOPMENT_ARM64 had options CONFIG_NAMI_CORECRYPTO and llvm-nm showed _nami_corecrypto_startup/_br_aes_ct_* until  was added to xnu/src/libkern/conf/Makefile:26, after which xnu-nodrivers had 0 crypto/AMFI symbols

### L16 · 2026-12-27 19:35 · SYS-33/antigravity · r27-sys33-1 (F4D37094) · observed
Passing LB_SUFFIX=-nodrivers alongside NAMI_NO_DRIVERS=1 to tools/agent/localbuild/build.sh xnu REF writes the driverless kernel to builds/xnu/<SAFE>-<sha>-nodrivers/ while compiling in $WORK/xnu-nodrivers, leaving builds/xnu/<SAFE>-<sha>/ and xnu-slot-0 (full-driver objects needed by layer-audit.py) untouched and preserving a stable kernel UUID for merge-check. After FS-07 moved iOS 27 rootfs from ios27 to userdata (flashed r27-pwr27-userdata still carries the pre-SYS-13 non-FDT shim), repacking post-SYS-13 kernels with pa27 mkimage requires a post-SYS-13 FDT-shim BASE (e.g. r27-sys32-1 or r27-sys33-1) plus a ufsroot=userdata cmdline file (r27-pwr27-userdata/r27-pwr27-userdata.cmdline, or r27-sys33-1 as BASE going forward).
Evidence: r27-sys33-1 (F4D37094, builds/xnu/task_SYS-33-d7035258ab-nodrivers, base r27-sys32-1 + r27-pwr27-userdata.cmdline) booted verified on Pixel 5 with 4 drop-in kexts and ufsroot=userdata while xnu-slot-0 kept task_SYS-33-d7035258ab clean for layer-audit.py --check; refines build L12 and L13

### L17 · 2026-12-27 21:31 · SYS-04/claude · r27-tel08-1 (44737499) · observed
The driverless kernel's work directory (~/redfin27-build/work/xnu-nodrivers) is one directory for every session, and pa27 kexts compiles against its EXPORT_HDRS whatever commit those came from. If another session builds a driverless kernel between your kernel and your kexts, the kexts compile against that session's headers: a new nami_board_gen.h key fails as 'undeclared identifier NAMI_PA_...; duplicate case value', but a changed struct or ops table would compile and be wrong. Build the kernel and its kexts under one hold of heavy-build.lock and cmp EXPORT_HDRS/pexpert/pexpert/arm64/nami_board_gen.h with the worktree's before pa27 kexts.
Evidence: SYS-04 27 Dec 2026 21:31: kexts for f647d4ac failed on NAMI_PA_CAM_CSID0/CAM_IFE0 after task/SYS-36's driverless build replaced the headers (0 matches in EXPORT_HDRS, 2 in the worktree)

### L18 · 2026-12-27 21:37 · SYS-04/claude · r27-tel08-1 (44737499) · observed
pa27 kexts prelinks every kext and says VERIFIED even when a driver defines a sysctl that core/ already has: each kext has its own symbol scope, so nothing compares nami.* names across base kernel and kexts. The full-driver build (build.sh xnu REF without NAMI_NO_DRIVERS) links everything together and stops with 'duplicate symbol _sysctl__nami_<node>_<leaf>'. So after adding a nami.* switch to a driver, run the full-driver build before booting a kext image, and look in core/nami_flags.c first: it already holds the switches userland libraries read (camera, Venus, audio).
Evidence: SYS-04 27 Dec 2026: 247cf077 passed pa27 kexts 17/17 VERIFIED with nami.cam.ife in both nami_flags.c and qcom/nami_ife.c; the full build of the same commit failed in LD kernel.development.nami

### L19 · 2026-12-28 01:18 · SYS-42/antigravity · r27-sys40-1 (517243E1) · observed
Headers placed in xnu/src/osfmk/arm64/ are not visible to pexpert/arm/*.c compilation units unless explicitly added to EXPORT_MD_LIST in xnu/src/osfmk/arm64/Makefile, because pexpert compiles against staged EXPORT_MD_DIR headers rather than raw osfmk source directories; omitting an entry fails pexpert/arm/{pe_fiq,pe_serial}.o with fatal error: 'arm64/<name>.h' file not found even when osfmk/platform/nami/*.c compiles cleanly.
Evidence: task/SYS-42 builds/xnu/task_SYS-42-5bec109695-nodrivers/errors.txt vs clean build task_SYS-42-8d26df2429-nodrivers after adding nami_fbcon.h and nami_gic_spi.h to xnu/src/osfmk/arm64/Makefile EXPORT_MD_LIST

### L20 · 2026-12-28 03:58 · SYS-43/antigravity · r27-sys43-1 (1A315FFA) · observed
Under XNU_KERNEL_PRIVATE=1 (used by monolithic XNU and in-tree kexts), vm_kern_xnu.h redirects kmem_alloc/kmem_free to unexported *_guard helpers, while Apple's xnu/src/config/Unsupported.exports exports _kmem_alloc:_kmem_alloc_external and _kmem_free:_kmem_free_external directly in kernel.development.nami; calling kmem_alloc_external/kmem_free_external avoids custom nami_kpi_kmem_* shims.
Evidence: SYS-43 (f5b47471): all 17 kexts + NAMI_NO_DRIVERS=1 + full xnu-slot-0 build and prelink cleanly with 0 kpi violations in layer-audit.py

### L21 · 2026-12-28 10:31 · SYS-47/claude · r27-ins03-1 (5F3F5777) · observed
nami-kext-sdk (tools/mk-nami-kext.py --export-sdk, shipped in releases) holds only the headers of bsd/dev/nami/core, nami_board*.h and kpi-exports.txt. mk-nami-kext.py --sdk DIR then compiles with -nostdinc and only those folders, so every kext stops at the first system header ('stdbool.h' file not found): the SDK alone cannot build a kext. Kernel.framework headers come only from a local kernel build (~/redfin27-build/work/xnu-sdk), which is the default when --sdk is left out.
Evidence: main d7bcd086: --sdk on an exported SDK fails for tools/tests/sample_kext/nami_sample_kext.c; without --sdk a panel kext compiles and nami-kext-link.py check passes; include_flags_for_tree() in tools/mk-nami-kext.py
- CONTRADICTED 2026-12-28 10:52 by SYS-48/claude on r27-ins03-1 (5F3F5777): since SYS-48 the exported SDK holds XNU's Kernel.framework headers and compiles kexts alone; SDKs in releases up to v27.3-alpha3 still do not

### L22 · 2026-12-28 10:31 · SYS-47/claude · r27-ins03-1 (5F3F5777) · observed
make -C metal test without MESA=1 does not link: metal/tests/compiler_test.cpp calls comp::cacheSealed, which metal/core/compiler_cache.cpp defines only under HAKIOS_METAL_MESA. metal/build.sh runs that suite with MESA=1, so the metal-mesa target does not show it. The transport suites (make -C metal/transport/tests all) do not need Mesa.
Evidence: main d7bcd086: undefined reference to hakios::metal::comp::cacheSealed at compiler_test.cpp:2052; transport_test 23 tests and e2e 262 tests with 0 failed checks
- CONTRADICTED 2026-12-28 10:52 by SYS-48/claude on r27-ins03-1 (5F3F5777): since SYS-48 cacheSealed is defined outside the HAKIOS_METAL_MESA guard; make -C metal test links and passes (530 tests)

### L23 · 2026-12-28 10:52 · SYS-48/claude · r27-ins03-1 (5F3F5777) · observed
The XNU headers a kernel build installs in work/xnu-sdk are not all redistributable, so the kext SDK takes only Kernel.framework from there: usr/include/TargetConditionals.h is copied from Apple's macOS SDK (xnu.sh step_xnu-sdk), and EXTERNAL_HEADERS/corecrypto is under Apple's Internal Use License. A kext needs neither: Kernel.framework, the top level of EXTERNAL_HEADERS and an own TargetConditionals.h compile C and IOKit C++ kexts byte-identically; only headers that include corecrypto (libkern/crypto/*, sys/cprotect.h) are lost.
Evidence: SYS-48 537228d6: test_unpacked_sdk_builds_the_same_kext_on_its_own; per-header clang comparison of 1144 headers, 975 compile with both, 18 only with xnu-sdk

### L24 · 2026-12-28 11:03 · SYS-48/claude · r27-ins03-1 (5F3F5777) · observed
mk-release.py / pack-oss take NamiMetal.bundle and the phone tools from the builds that state/redfin.toml records as installed on the phone, not the newest ones, so a stale record silently ships old binaries. Before a release, compare NamiMetal's sha256 with the current metal-mesa build, or pass --pf27 a folder that holds only the wanted builds (then the packer falls back to the newest match in builds/{shim,hmetal-mesa,ios27-userland}).
Evidence: v27.3-alpha3's NamiMetal a968245c = builds/metal-mesa/4703684602 (GPU-47), although GPU-51 and GPU-53 were merged; discover_local_oss_sources() in installer/oss_pack.py

### L25 · 2026-12-28 11:57 · INS-05/claude · r27-krn22-2 (0CF33956) · observed
The whole boot-image packing chain (mkpayload.py with nami-kext-link.py, AOSP mkbootimg.py, avbtool add_hash_footer) is plain-stdlib Python and runs unchanged in Pyodide/WebAssembly, so a web page can link kexts onto the base kernel; the only non-reproducible input is mkadt.py's 256-byte os.urandom random-seed in /chosen. The NAMIKEXT manifest inside a finished boot.img (64-byte header, 240-byte entries) lists every kext's name, version and ABI, but holds no checksum, and the kexts in it are already relocated: a swap needs the original .kext files.
Evidence: Pyodide 314.0.8 in node, v27.3-alpha4 kernel + 17 kexts: mkpayload 1.1-1.3 s; with the same ADT, native and wasm boot.img both sha256 a21be16313ef72c4

### L26 · 2026-12-28 13:23 · INS-06/claude · r27-sys52-3 (A98E20A7) · observed
The disk images of an iOS 27.3 IPSW (*.dmg.aea, AEA1 profile 1) carry their key wrapped in their own header: field com.apple.wkms.fcs-response holds enc-request and wrapped-key (HPKE base mode, DHKEM P-256, HKDF-SHA-256, AES-256-GCM, empty info and aad), and com.apple.wkms.fcs-key-url names the PKCS #8 private key that Apple serves to anyone, by a redirect to cdn-apple.com. The members lie uncompressed in the ZIP, so they can be decrypted in place without unpacking the IPSW first.
Evidence: installer/aea.py, tools/namitool (task/INS-06 0487b33a): same DMG bytes as the ipsw tool for both 24C69 IPSWs

### L27 · 2026-12-28 13:23 · INS-06/claude · r27-sys52-3 (A98E20A7) · inferred
Apple's system image has 5,277 groups of hard links (26,733 names; the largest group has 6,208). An rsync without -H, as in the installer before INS-06 and tools/mkios27root-wsl.sh, turns them into separate copies, so images built that way have only 132 groups. bsd/miscfs/apfs reads and writes sibling records, so links can stay links; no image with all of them has started on the phone yet.
Evidence: comparison of old and new trees, tasks/INS-06.md result log; apfs_fsw.c sib_put/sib_del
