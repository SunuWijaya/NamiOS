#!/usr/bin/env python3
"""Compile one or more C/C++ NamiOS driver sources into a standalone relocatable
ARM64 Mach-O `.kext` binary (`ld -arch arm64 -kext -r`), validating `NAMI_KEXT_META`
and enforcing the strict NamiOS KPI export allowlist (SYS-29).

Usage:
  python3 tools/mk-nami-kext.py -o OUT.kext [options] SRC1.c [SRC2.cpp ...]
  python3 tools/mk-nami-kext.py --export-sdk OUT_SDK_DIR
"""
from __future__ import annotations

import argparse
import concurrent.futures
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent


def _load_module(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def _load_linker():
    return _load_module("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")


def find_toolchain() -> tuple[Path, Path]:
    """Locate the NamiOS XNU clang and cctools ld64 matching tools/agent/localbuild/env.sh."""
    tc_env = os.environ.get("TC")
    if tc_env:
        tc = Path(tc_env)
    elif (Path.home() / "redfin-build" / "toolchain").is_dir():
        tc = Path.home() / "redfin-build" / "toolchain"
    else:
        tc = Path.home() / "redfin27-build" / "toolchain"

    clang = Path(os.environ.get("XNU_CLANG", str(tc / "llvm" / "bin" / "clang")))
    ld = Path(os.environ.get("XNU_LD", str(tc / "CommandLineTools" / "usr" / "bin" / "ld")))
    if not clang.is_file():
        raise FileNotFoundError(f"XNU clang not found at {clang} (run localbuild setup or set XNU_CLANG)")
    if not ld.is_file():
        raise FileNotFoundError(f"cctools ld64 not found at {ld} (set XNU_LD)")
    return clang, ld


def is_nami_kext_sdk(sdk_dir: Path | None) -> bool:
    return sdk_dir is not None and (sdk_dir / "nami-kext-sdk.json").is_file()


def default_xnu_sdk() -> Path:
    if "XNU_SDK_DIR" not in os.environ and is_nami_kext_sdk(REPO_ROOT):
        return REPO_ROOT  # these tools run from an unpacked nami-kext-sdk
    return Path(os.environ.get("XNU_SDK_DIR", str(Path.home() / "redfin27-build" / "work" / "xnu-sdk")))


def default_xnu_build_dir() -> Path | None:
    env_dir = os.environ.get("NAMI_XNU_BUILD_DIR")
    if env_dir and Path(env_dir).is_dir():
        return Path(env_dir)
    for name in ("xnu-nodrivers", "xnu-slot-0", "xnu-slot-1"):
        cand = Path.home() / "redfin27-build" / "work" / name
        if (cand / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            return cand
    return None


def include_flags_for_tree(
    repo_root: Path,
    xnu_sdk: Path | None,
    in_tree: bool = False,
    xnu_build_dir: Path | None = None,
) -> list[str]:
    """Build compiler -I flags targeting public Kernel.framework + nami/core (or in-tree EXPORT_HDRS)."""
    flags: list[str] = []
    # Standalone exported nami-kext-sdk layout
    if is_nami_kext_sdk(xnu_sdk):
        inc_base = xnu_sdk / "include"
        if not (inc_base / "Kernel.framework").is_dir():
            raise FileNotFoundError(f"{xnu_sdk} has no XNU headers (exported before SYS-48): use a newer nami-kext-sdk")
        for sub in (
            "nami/core",
            "nami/qcom",
            "nami/periph",
            "pexpert",
            "Kernel.framework/PrivateHeaders",
            "Kernel.framework/Headers",
            "usr/local/include",
            "usr/include",
            "EXTERNAL_HEADERS",
        ):
            p = inc_base / sub
            if p.is_dir():
                flags += ["-I", str(p)]
        return flags

    xnu_src = repo_root / "xnu" / "src"
    for p in (
        xnu_src / "bsd" / "dev" / "nami" / "core",
        xnu_src / "bsd" / "dev" / "nami" / "qcom",
        xnu_src / "bsd" / "dev" / "nami" / "periph",
        xnu_src / "iokit" / "Kernel" / "arm" / "nami",
        xnu_src / "iokit" / "Kernel" / "arm" / "nami" / "qcom",
        xnu_src / "iokit" / "Kernel" / "arm" / "hid",
    ):
        if p.is_dir():
            flags += ["-I", str(p)]

    if in_tree:
        bdir = xnu_build_dir or default_xnu_build_dir()
        if bdir is not None and (bdir / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
            exphdrs = bdir / "build" / "xnu.obj" / "EXPORT_HDRS"
            for comp in ("bsd", "osfmk", "libkern", "iokit", "pexpert", "libsa", "security", "san"):
                p = exphdrs / comp
                if p.is_dir():
                    flags += ["-I", str(p)]
            ext = xnu_src / "EXTERNAL_HEADERS"
            if ext.is_dir():
                flags += ["-I", str(ext)]
            for extra in (
                bdir / "dst" / "usr" / "local" / "include" / "kernel",
                bdir / "fake-kdk" / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A" / "PrivateHeaders",
            ):
                if extra.is_dir():
                    flags += ["-I", str(extra)]
            return flags
        # Fallback if EXPORT_HDRS is absent
        for p in (xnu_src / "bsd", xnu_src / "osfmk", xnu_src / "iokit", xnu_src / "libkern", xnu_src / "pexpert"):
            if p.is_dir():
                flags += ["-I", str(p)]

    if (xnu_src / "pexpert").is_dir():
        flags += ["-I", str(xnu_src / "pexpert")]

    if xnu_sdk is not None and xnu_sdk.is_dir():
        for p in (
            xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "PrivateHeaders",
            xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Headers",
            xnu_sdk / "usr" / "local" / "include",
            xnu_sdk / "usr" / "include",
        ):
            if p.is_dir():
                flags += ["-I", str(p)]

    ext = xnu_src / "EXTERNAL_HEADERS"
    if ext.is_dir():
        flags += ["-I", str(ext)]
    return flags


# Apple's corecrypto licence forbids passing its files on, so no header under it may enter the SDK.
NO_REDISTRIBUTION = b"Internal Use License"
# Refused by name in every release (installer/oss_pack.py PROPRIETARY_DENY_RE); no driver needs them.
SKIPPED_HEADERS = ("fairplay",)


def _copy_headers(src_dir: Path, dst_dir: Path, *, recurse: bool) -> int:
    """Copy the redistributable headers of src_dir (symlinks as files) and return how many.

    Private e-mail addresses (net/bpf.h credits people by theirs) are taken out: the release audit refuses them.
    """
    rules = dict(_load_module("nami_secret_scan", TOOLS_DIR / "agent" / "secret-scan.py").TEXT_RULES)
    n = 0
    for h in sorted(src_dir.rglob("*.h") if recurse else src_dir.glob("*.h")):
        data = h.read_bytes()
        if h.name.startswith(SKIPPED_HEADERS) or NO_REDISTRIBUTION in data:
            continue
        dst = dst_dir / h.relative_to(src_dir)
        dst.parent.mkdir(parents=True, exist_ok=True)
        text = rules["personal-email"].sub("address removed", data.decode("latin-1"))
        dst.write_bytes(text.encode("latin-1"))
        n += 1
    return n


def export_nami_kext_sdk(dest_dir: Path, repo_root: Path = REPO_ROOT, xnu_sdk: Path | None = None) -> dict:
    """Export a self-contained, redistributable `nami-kext-sdk` directory.

    It holds NamiOS's and XNU's kernel headers, the KPI export list, the kext tools and the licences. XNU's headers are
    the ones a kernel build installs (`xnu_sdk`, default `default_xnu_sdk()`), so one must have run. Only
    Kernel.framework is taken from there: usr/include also holds files of Apple's proprietary macOS SDK.
    """
    nkl = _load_linker()
    xnu_sdk = xnu_sdk or default_xnu_sdk()
    kfw = xnu_sdk / "System" / "Library" / "Frameworks" / "Kernel.framework" / "Versions" / "A"
    for need in (kfw / "PrivateHeaders", kfw / "Headers"):
        if not any(need.glob("*/*.h")):
            raise FileNotFoundError(
                f"XNU's kernel headers are not in {need}: build a kernel once (tools/agent/localbuild/build.sh xnu) "
                "or set XNU_SDK_DIR"
            )
    if dest_dir.exists():
        shutil.rmtree(dest_dir)
    inc = dest_dir / "include"
    xnu_src = repo_root / "xnu" / "src"

    # NamiOS core headers and board schema, laid out as include_flags_for_tree() searches them
    nami_headers = _copy_headers(xnu_src / "bsd" / "dev" / "nami" / "core", inc / "nami" / "core", recurse=False)
    pexp_dst = inc / "pexpert" / "pexpert" / "arm64"
    pexp_dst.mkdir(parents=True)
    for h in sorted((xnu_src / "pexpert" / "pexpert" / "arm64").glob("nami_board*.h")):
        shutil.copyfile(h, pexp_dst / h.name)
        nami_headers += 1

    # XNU's own headers (APSL-2.0, some BSD and MIT) and our TargetConditionals.h
    xnu_headers = 0
    for sub in ("PrivateHeaders", "Headers"):
        xnu_headers += _copy_headers(kfw / sub, inc / "Kernel.framework" / sub, recurse=True)
    xnu_headers += _copy_headers(xnu_src / "EXTERNAL_HEADERS", inc / "EXTERNAL_HEADERS", recurse=False)
    sdk_files = repo_root / "tools" / "kext-sdk"
    shutil.copyfile(sdk_files / "TargetConditionals.h", inc / "EXTERNAL_HEADERS" / "TargetConditionals.h")
    nami_headers += 1

    # Export KPI allowlist (open-source Apple APSL config/*.exports symbol list)
    exports = nkl.dump_kpi_export_list(xnu_src / "config")
    (dest_dir / "kpi-exports.txt").write_text("\n".join(exports) + "\n", encoding="utf-8")

    # Host kext tools, so that kexts can be built and checked with the SDK alone
    tools_dst = dest_dir / "tools"
    tools_dst.mkdir()
    for tname in ("mk-nami-kext.py", "nami-kext-link.py"):
        shutil.copy2(repo_root / "tools" / tname, tools_dst / tname)

    shutil.copyfile(sdk_files / "README.md", dest_dir / "README.md")
    for rel in ("LICENSE", "xnu/src/APPLE_LICENSE"):
        lic = dest_dir / "licenses" / rel
        lic.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(repo_root / rel, lic)

    manifest = {
        "schema_version": 1,
        "kpi_abi_version": nkl.read_header_kpi_abi_version(repo_root),
        "headers": nami_headers + xnu_headers,
        "xnu_headers": xnu_headers,
        "kpi_exports": len(exports),
    }
    (dest_dir / "nami-kext-sdk.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def compile_kext(
    sources: list[Path],
    output: Path,
    *,
    sdk_dir: Path | None = None,
    xnu_build_dir: Path | None = None,
    kernel_path: Path | None = None,
    exports_dir: Path | None = None,
    dep_kexts: list[Path] | None = None,
    bundle_meta: tuple[str, str] | None = None,
    include_dirs: list[Path] | None = None,
    defines: list[str] | None = None,
    extra_cflags: list[str] | None = None,
    in_tree: bool = False,
    check_meta: bool = True,
    check_kpi: bool = True,
    jobs: int = 0,
    verbose: bool = False,
) -> dict:
    nkl = _load_linker()
    clang, ld = find_toolchain()
    if sdk_dir is None:
        sdk_dir = default_xnu_sdk()
    if exports_dir is None and is_nami_kext_sdk(sdk_dir):
        exports_dir = sdk_dir / "kpi-exports.txt"
    if in_tree and xnu_build_dir is None:
        xnu_build_dir = default_xnu_build_dir()

    base_flags = [
        # Standalone (!in_tree) kexts target arm64-apple-ios26.0 so xnu-sdk's
        # OSMetaClass.h sets APPLE_KEXT_VTABLE_PADDING=0 (matching NamiOS's USR-13
        # iOS vtable layout, zero _RESERVED* slots). In-tree builds set
        # XNU_KERNEL_PRIVATE where OSMetaClass.h already forces padding=0.
        "-target", "arm64-apple-macos26.0" if in_tree else "arm64-apple-ios26.0",
        "-mcpu=generic",
        "-march=armv8.2-a+crypto",
        "-mbranch-protection=none",
        "-UXNU_BUILT_WITH_BTI",
        "-mkernel",
        "-nostdlibinc" if in_tree else "-nostdinc",
        "-O2" if in_tree else "-Os",
        "-fno-common",
        "-fno-builtin",
        "-fno-strict-aliasing",
        "-fno-stack-protector",
        "-mno-outline-atomics",
        "-fno-asynchronous-unwind-tables",
        "-ftrivial-auto-var-init=zero",
        "-fsigned-bitfields",
        "-fno-c++-static-destructors",
        "-mllvm", "-disable-atexit-based-global-dtor-lowering",
        "-Wno-error=incompatible-pointer-types",
        "-Wno-comment",
        "-Wno-unknown-warning-option",
        "-DKERNEL=1",
        "-DKERNEL_PRIVATE=1",
        "-DPRIVATE=1",
        "-DAPPLE=1",
        "-DARM64_BOARD_CONFIG_NAMI=1",
        "-DARM64_BOARD_CONFIG_SWEET=1",
        "-DSWEET=1",
        "-DCONFIG_NAMI=1",
        "-D__ARM_ARCH_8_2__=1",
        "-Darm64",
        "-D__arm64__=1",
        "-D__ARM64__=1",
        "-DARM64=1",
        "-DLP64=1",
        "-DPAGE_SIZE_FIXED=1",
        "-DDEVELOPMENT=1",
    ]
    if in_tree:
        base_flags += [
            "-D__API__=v4",
            "-DXNU_TARGET_OS_OSX",
            "-DXNU_PLATFORM_MacOSX",
            "-DXNU_KERNEL_PRIVATE=1",
            "-D__MACHO__=1",
            "-Dvolatile=__volatile",
            "-DCURRENT_MACHINE_CONFIG_LC=nami",
            "-DMACH",
            "-DMACH_BSD",
            "-DIOKIT",
            "-DIOKITCPP",
            "-DLIBKERNCPP",
            "-DDRIVER_PRIVATE",
            "-D_KERNEL_BUILD",
            "-DKERNEL_BUILD",
        ]
    inc_flags = include_flags_for_tree(REPO_ROOT, sdk_dir, in_tree=in_tree, xnu_build_dir=xnu_build_dir)
    for inc in include_dirs or []:
        inc_flags += ["-I", str(inc)]
    for d in defines or []:
        base_flags += [f"-D{d}"]
    if extra_cflags:
        base_flags += list(extra_cflags)

    bsd_dev = (
        xnu_build_dir / "build" / "xnu.obj" / "DEVELOPMENT_ARM64_NAMI" / "bsd" / "DEVELOPMENT"
        if xnu_build_dir is not None
        else None
    )
    iokit_dev = (
        xnu_build_dir / "build" / "xnu.obj" / "DEVELOPMENT_ARM64_NAMI" / "iokit" / "DEVELOPMENT"
        if xnu_build_dir is not None
        else None
    )

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="nami-kext-build-") as td:
        tmp = Path(td)
        compile_sources = list(sources)
        if bundle_meta is not None:
            bname, bver = bundle_meta
            meta_src = tmp / "__nami_bundle_meta.c"
            meta_src.write_text(
                '#include "nami_kext.h"\n'
                f'NAMI_KEXT_META("{bname}", "{bver}");\n',
                encoding="utf-8",
            )
            compile_sources.insert(0, meta_src)

        def _compile_one(item: tuple[int, Path]) -> Path:
            idx, src = item
            if not src.is_file():
                raise FileNotFoundError(f"source file not found: {src}")
            obj = tmp / f"obj_{idx:03d}_{src.stem}.o"
            cmd = [str(clang)] + list(base_flags)
            is_cpp = src.suffix in (".cpp", ".cc", ".cxx", ".mm")
            if in_tree:
                if is_cpp:
                    if iokit_dev is not None and (iokit_dev / "meta_features.h").is_file():
                        cmd += ["-I", str(iokit_dev), "-include", str(iokit_dev / "meta_features.h")]
                    cmd += ["-I", str(REPO_ROOT / "xnu" / "src" / "iokit")]
                else:
                    if bsd_dev is not None and (bsd_dev / "meta_features.h").is_file():
                        cmd += ["-I", str(bsd_dev), "-include", str(bsd_dev / "meta_features.h")]
                    cmd += [
                        "-I", str(REPO_ROOT / "xnu" / "src" / "bsd"),
                        "-DMACH_KERNEL",
                        "-DBSD_BUILD",
                        "-DBSD_KERNEL_PRIVATE",
                        "-include", "kern/thread_call.h",
                    ]
            cmd += inc_flags
            if is_cpp:
                cmd += ["-std=gnu++20", "-fno-rtti", "-fno-exceptions", "-fapple-kext"]
            else:
                cmd += ["-std=gnu11"]
            cmd += ["-c", str(src), "-o", str(obj)]
            if verbose:
                print("+", " ".join(cmd))
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"clang failed for {src}:\n{r.stderr or r.stdout}")
            return obj

        workers = jobs if jobs > 0 else min(max(os.cpu_count() or 4, 1), max(len(compile_sources), 1))
        if workers > 1 and len(compile_sources) > 1:
            with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
                objs = list(ex.map(_compile_one, enumerate(compile_sources)))
        else:
            objs = [_compile_one(item) for item in enumerate(compile_sources)]

        ld_cmd = [str(ld), "-arch", "arm64", "-kext", "-r", *[str(o) for o in objs], "-o", str(output)]
        if verbose:
            print("+", " ".join(ld_cmd))
        r = subprocess.run(ld_cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"ld64 -kext -r failed:\n{r.stderr or r.stdout}")

    info: dict = {"output": str(output), "size": output.stat().st_size, "objects": len(objs)}
    if check_meta:
        meta = nkl.read_kext_meta(output)
        info["meta"] = meta
        peer_defined: set[str] = set()
        for dk in dep_kexts or []:
            dm = nkl.read_kext_meta(dk)
            peer_defined.update(dm["defined_symbols"])
        if check_kpi:
            allow_fn = nkl.load_kpi_allowlist(exports_dir=exports_dir)
            bad = [s for s in meta["undef_symbols"] if s not in peer_defined and not allow_fn(s)]
            if bad:
                output.unlink(missing_ok=True)
                raise nkl.KextLinkError(
                    f"{output}: kext references disallowed private kernel symbol(s): {', '.join(bad)}"
                )
        if kernel_path is not None:
            # Dry-run full prelink check against base kernel (plus any dep kexts)
            nkl.prelink_kexts(
                kernel_path,
                [*(dep_kexts or []), output],
                base_va=0xFFFFFE0008000000,
                exports_dir=exports_dir,
                allow_private=not check_kpi,
            )
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a standalone NamiOS ARM64 relocatable .kext")
    ap.add_argument("-o", "--output", type=Path, help="output .kext path")
    ap.add_argument("--sdk", type=Path, default=None, help="NamiOS xnu-sdk or nami-kext-sdk path")
    ap.add_argument("--xnu-build-dir", type=Path, default=None, help="XNU build work dir containing EXPORT_HDRS (for --in-tree)")
    ap.add_argument("--kernel", type=Path, default=None, help="base kernel Mach-O for immediate KPI/ABI check")
    ap.add_argument("--exports-dir", type=Path, default=None, help="KPI export directory or kpi-exports.txt")
    ap.add_argument("--dep-kext", action="append", type=Path, default=[], help="peer .kext providing inter-kext imports (repeatable)")
    ap.add_argument("--bundle-meta", default=None, help="auto-emit NAMI_KEXT_META(name, version) as NAME:VERSION")
    ap.add_argument("-j", "--jobs", type=int, default=0, help="parallel compile workers (0 = auto)")
    ap.add_argument("-I", dest="includes", action="append", type=Path, default=[], help="extra include dir")
    ap.add_argument("-D", dest="defines", action="append", default=[], help="extra preprocessor define")
    ap.add_argument("--extra-cflag", action="append", default=[], help="extra clang flag (repeatable)")
    ap.add_argument("--in-tree", action="store_true", help="enable XNU_KERNEL_PRIVATE + EXPORT_HDRS for in-tree drivers")
    ap.add_argument("--no-abi-check", action="store_true", help="skip __nami_kext_meta verification")
    ap.add_argument("--allow-private", action="store_true", help="skip KPI allowlist check (test-only)")
    ap.add_argument("--export-sdk", type=Path, default=None, help="export open-source nami-kext-sdk to DIR and exit")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("sources", nargs="*", type=Path)
    args = ap.parse_args()

    try:
        if args.export_sdk is not None:
            manifest = export_nami_kext_sdk(args.export_sdk)
            print(
                f"exported nami-kext-sdk -> {args.export_sdk} "
                f"(abi={manifest['kpi_abi_version']}, headers={manifest['headers']}, exports={manifest['kpi_exports']})"
            )
            return 0
        if not args.output or not args.sources:
            ap.error("-o/--output and at least one source file are required")
        bmeta = None
        if args.bundle_meta:
            if ":" not in args.bundle_meta:
                ap.error("--bundle-meta must be NAME:VERSION")
            bname, bver = args.bundle_meta.split(":", 1)
            bmeta = (bname, bver)
        info = compile_kext(
            args.sources,
            args.output,
            sdk_dir=args.sdk,
            xnu_build_dir=args.xnu_build_dir,
            kernel_path=args.kernel,
            exports_dir=args.exports_dir,
            dep_kexts=args.dep_kext,
            bundle_meta=bmeta,
            include_dirs=args.includes,
            defines=args.defines,
            extra_cflags=args.extra_cflag,
            in_tree=args.in_tree,
            check_meta=not args.no_abi_check,
            check_kpi=not args.allow_private,
            jobs=args.jobs,
            verbose=args.verbose,
        )
        meta = info.get("meta")
        if meta:
            print(
                f"built {meta['name']}@{meta['version']} (abi={meta['kpi_abi_version']}, "
                f"{info['size']} bytes, {len(meta['undef_symbols'])} KPI imports) -> {args.output}"
            )
        else:
            print(f"built {args.output} ({info['size']} bytes)")
        return 0
    except Exception as exc:
        print(f"mk-nami-kext: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
