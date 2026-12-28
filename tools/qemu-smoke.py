#!/usr/bin/env python3
"""SYS-24: Repeatable host-only QEMU virt smoke test for driverless NamiOS (NAMI_NO_DRIVERS=1).

Boots a `NAMI_NO_DRIVERS=1` (0/52 hardware drivers) `kernel.development.nami` through
the generic FDT-driven ARM64 boot shim (`shim/out/Image`) on:
  qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m 2048

Asserts that the driverless kernel boots cleanly through:
  - Generic FDT shim + NAMIFDT live FDT handoff
  - PE_init_platform + PL011 serial console
  - nami_board + nami_fdt + nami_sec
  - IOKit NamiPlatformExpert + SMP PSCI CPU_ON (4 CPUs) + GICv3 SGI1
  - BSD init + APFS VFS + NAMI STARTUP completion
  - Clean BSD root-device wait (IOMedia)
with 0 panics in <30 s (typically ~3-4 s).

Usage:
  python3 tools/qemu-smoke.py                  # reuse existing xnu-nodrivers kernel (or build if absent)
  python3 tools/qemu-smoke.py --build          # rebuild NAMI_NO_DRIVERS=1 kernel from current checkout first
  python3 tools/qemu-smoke.py --kernel PATH    # test a specific kernel Mach-O (plain or .gz)
  python3 tools/qemu-smoke.py --verbose        # print full serial console log
"""

from __future__ import annotations

import argparse
import gzip
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_NODRIVERS_KERNEL = (
    Path.home()
    / "redfin27-build"
    / "work"
    / "xnu-nodrivers"
    / "dst"
    / "System"
    / "Library"
    / "Kernels"
    / "kernel.development.nami"
)
DEFAULT_SHIM_IMAGE = REPO_ROOT / "shim" / "out" / "Image"

# Symbols that only exist when qcom/periph hardware drivers are linked in.
DRIVER_SENTINEL_SYMBOLS = (
    "_sweet_gpu_startup",
    "_sweet_wlan_startup",
    "_redwood_adsp_startup",
    "_sweet_usb_startup",
    "_sweet_bt_autostart",
    "_sweet_nfc_startup",
)

PANIC_PATTERNS = (
    re.compile(r"panic\(", re.IGNORECASE),
    re.compile(r"Kernel panic", re.IGNORECASE),
    re.compile(r"\*\*\* EXCEPTION"),
    re.compile(r"SWEET EARLY PANIC"),
    re.compile(r"Debugger called"),
    re.compile(r"panic_spin_forever"),
    re.compile(r"Sync Exception"),
)


def build_milestones(cpus: int, extra_expect: list[str] | None = None) -> list[tuple[str, re.Pattern[str]]]:
    ms = [
        ("shim_fdt", re.compile(r"NamiOS shim v3 \(FDT\)")),
        ("pe_serial", re.compile(r"Darwin Kernel Version ")),
        ("nami_board_fdt", re.compile(r"NAMI BOARD: qemu-virt .* fdt=\d+ B")),
        ("nami_sec", re.compile(r"NAMI SEC: hw_pac=\d+ nopac_compat=\d+")),
        ("iokit_pe_start", re.compile(r"SWEET: starting device-tree platform expert \(board=qemu-virt")),
        ("smp_cpus_running", re.compile(rf"SWEET CPU: {cpus} CPU\(s\) running")),
        ("iokit_pe_ready", re.compile(r"SWEET: platform expert registered")),
        ("bsd_apfs", re.compile(r"SWEET APFS: in-kernel R/W APFS VFS registered")),
        ("nami_startup_begin", re.compile(r"NAMI STARTUP: running \d+ entries")),
        ("nami_startup_done", re.compile(r"NAMI STARTUP: done \(\d+ entries\)")),
        ("bsd_root_wait", re.compile(r'Waiting on <dict ID="0"><key>IOProviderClass</key><string ID="1">(?:IOMedia|IOService)</string>')),
    ]
    for idx, pat in enumerate(extra_expect or []):
        ms.append((f"expect_{idx}", re.compile(pat)))
    return ms


def ensure_shim(shim_path: Path, rebuild: bool) -> Path:
    if shim_path.is_file() and not rebuild:
        return shim_path
    build_sh = REPO_ROOT / "shim" / "build.sh"
    env = os.environ.copy()
    env["SHIM_IMAGE_ONLY"] = "1"
    print(f"[qemu-smoke] building generic shim -> {shim_path}", flush=True)
    r = subprocess.run(["bash", str(build_sh)], cwd=str(REPO_ROOT), env=env, check=False)
    if r.returncode != 0 or not shim_path.is_file():
        raise RuntimeError(f"shim build failed (rc={r.returncode})")
    return shim_path


def build_nodrivers_kernel(out_dir: Path) -> Path:
    xnu_sh = REPO_ROOT / "tools" / "agent" / "localbuild" / "xnu.sh"
    lock_file = Path.home() / "redfin27-build" / "work" / "xnu-slot-0.lock"
    lock_file.parent.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["NAMI_NO_DRIVERS"] = "1"
    cmd = ["flock", "-w", "600", str(lock_file), "bash", str(xnu_sh), str(REPO_ROOT), str(out_dir)]
    print("[qemu-smoke] building NAMI_NO_DRIVERS=1 kernel...", flush=True)
    t0 = time.monotonic()
    r = subprocess.run(cmd, cwd=str(REPO_ROOT), env=env, check=False)
    if r.returncode != 0:
        raise RuntimeError(f"NAMI_NO_DRIVERS=1 build failed (rc={r.returncode})")
    print(f"[qemu-smoke] NAMI_NO_DRIVERS=1 build ok in {time.monotonic() - t0:.1f}s", flush=True)
    kpath = out_dir / "kernel.development.nami.gz"
    if not kpath.is_file():
        raise RuntimeError(f"expected kernel not found: {kpath}")
    return kpath


def prepare_kernel(src: Path, work_dir: Path) -> Path:
    if src.suffix == ".gz":
        dst = work_dir / src.stem
        with gzip.open(src, "rb") as fin, dst.open("wb") as fout:
            shutil.copyfileobj(fin, fout)
        return dst
    return src


def kernel_has_symbol(kernel_path: Path, sym_name: str) -> bool:
    nm = shutil.which("llvm-nm") or shutil.which("nm")
    if not nm:
        return False
    r = subprocess.run([nm, str(kernel_path)], capture_output=True, text=True, check=False)
    if r.returncode != 0:
        return False
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] == sym_name:
            return True
    return False


def kext_bundle_provides(kext_paths: list[str], kext_dirs: list[str], target_name: str) -> bool:
    want = f"{target_name}.kext"
    for kp in kext_paths:
        if Path(kp).name == want:
            return True
    for kd in kext_dirs:
        if (Path(kd) / want).is_file():
            return True
    return False


def verify_driverless_binary(kernel_path: Path) -> None:
    nm = shutil.which("llvm-nm") or shutil.which("nm")
    if not nm:
        return
    r = subprocess.run([nm, str(kernel_path)], capture_output=True, text=True, check=False)
    if r.returncode != 0:
        return
    present = []
    syms = set()
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms.add(parts[2])
    for s in DRIVER_SENTINEL_SYMBOLS:
        if s in syms:
            present.append(s)
    if present:
        raise RuntimeError(
            f"{kernel_path} contains hardware-driver symbols ({', '.join(present)}); "
            "pass a NAMI_NO_DRIVERS=1 kernel or --allow-drivers"
        )


def build_patched_qemu_dtb(
    qemu_bin: str,
    machine: str,
    cpu_model: str,
    cpus: int,
    memory_mb: int,
    work_dir: Path,
    top_carveout_mb: int = 0,
    memreserve_mb: int = 0,
    no_ramlog_space: bool = False,
) -> Path:
    """Dump QEMU virt's generated DTB and inject synthetic /reserved-memory or /memreserve/ blocks."""
    raw_dtb = work_dir / "virt-raw.dtb"
    patched_dtb = work_dir / "virt-patched.dtb"
    r_dump = subprocess.run(
        [
            qemu_bin,
            "-M", f"{machine},dumpdtb={raw_dtb}",
            "-cpu", cpu_model,
            "-smp", str(cpus),
            "-m", str(memory_mb),
            "-display", "none",
            "-monitor", "none",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if r_dump.returncode != 0 or not raw_dtb.is_file():
        raise RuntimeError(f"QEMU dumpdtb failed (rc={r_dump.returncode}): {r_dump.stderr}")

    r_dec = subprocess.run(
        ["dtc", "-I", "dtb", "-O", "dts", str(raw_dtb)],
        capture_output=True,
        text=True,
        check=False,
    )
    if r_dec.returncode != 0:
        raise RuntimeError(f"dtc decode failed: {r_dec.stderr}")
    dts = r_dec.stdout

    ram_base = 0x40000000
    ram_top = ram_base + memory_mb * 1024 * 1024

    if memreserve_mb > 0:
        sz = memreserve_mb * 1024 * 1024
        base = ram_top - sz
        dts = dts.replace("/dts-v1/;", f"/dts-v1/;\n/memreserve/ {base:#x} {sz:#x};", 1)

    rsv_children: list[str] = []
    if top_carveout_mb > 0:
        sz = top_carveout_mb * 1024 * 1024
        base = ram_top - sz
        rsv_children.append(
            f"\t\ttz_carveout@{base:x} {{\n"
            f"\t\t\tno-map;\n"
            f"\t\t\treg = <0x{(base >> 32):x} 0x{(base & 0xffffffff):x} 0x{(sz >> 32):x} 0x{(sz & 0xffffffff):x}>;\n"
            f"\t\t}};\n"
        )
    if no_ramlog_space:
        # Cover below XNU (0x40000000..0x60000000) and above XNU (0xb0000000..ram_top)
        # so zero safe ramlog region remains while XNU itself still boots cleanly.
        for name, base, sz in (
            ("low_rsv", 0x40000000, 0x20000000),
            ("high_rsv", 0xB0000000, max(0x1000000, ram_top - 0xB0000000)),
        ):
            rsv_children.append(
                f"\t\t{name}@{base:x} {{\n"
                f"\t\t\tno-map;\n"
                f"\t\t\treg = <0x{(base >> 32):x} 0x{(base & 0xffffffff):x} 0x{(sz >> 32):x} 0x{(sz & 0xffffffff):x}>;\n"
                f"\t\t}};\n"
            )

    if rsv_children:
        rsv_block = (
            "\n\treserved-memory {\n"
            "\t\t#address-cells = <0x02>;\n"
            "\t\t#size-cells = <0x02>;\n"
            "\t\tranges;\n"
            + "".join(rsv_children)
            + "\t};\n"
        )
        idx = dts.rfind("};")
        if idx < 0:
            raise RuntimeError("malformed DTS from dtc")
        dts = dts[:idx] + rsv_block + dts[idx:]

    r_enc = subprocess.run(
        ["dtc", "-I", "dts", "-O", "dtb", "-Wno-unit_address_vs_reg", "-o", str(patched_dtb)],
        input=dts,
        text=True,
        capture_output=True,
        check=False,
    )
    if r_enc.returncode != 0 or not patched_dtb.is_file():
        raise RuntimeError(f"dtc encode failed: {r_enc.stderr}")
    return patched_dtb


def run_qemu(
    qemu_bin: str,
    shim_image: Path,
    payload: Path,
    cpus: int,
    memory_mb: int,
    timeout_s: float,
    settle_s: float,
    verbose: bool,
    extra_expect: list[str] | None = None,
    forbid_patterns: list[str] | None = None,
    el2: bool = False,
    its: bool = False,
    pci_devices: list[str] | None = None,
    cpu_model: str = "cortex-a76",
    dtb_path: Path | None = None,
) -> tuple[bool, list[str], str, float, str | None]:
    milestones = build_milestones(cpus, extra_expect=extra_expect)
    forbid_res = [re.compile(p) for p in (forbid_patterns or [])]
    seen: dict[str, float] = {}
    panic_line: str | None = None
    lines: list[str] = []

    machine = "virt,gic-version=3"
    if its:
        machine += ",its=on"
    if el2:
        machine += ",virtualization=on"
    cmd = [
        qemu_bin,
        "-M", machine,
        "-cpu", cpu_model,
        "-smp", str(cpus),
        "-m", str(memory_mb),
        "-display", "none",
        "-monitor", "none",
        "-serial", "stdio",
        "-kernel", str(shim_image),
        "-initrd", str(payload),
    ]
    for dev in (pci_devices or []):
        cmd += ["-device", dev]
    if dtb_path is not None:
        cmd += ["-dtb", str(dtb_path)]

    t0 = time.monotonic()
    deadline = t0 + timeout_s
    all_seen_at: float | None = None

    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
    )
    assert proc.stdout is not None
    fd = proc.stdout.fileno()
    buf = b""

    try:
        while True:
            now = time.monotonic()
            if all_seen_at is not None and (now - all_seen_at) >= settle_s:
                break
            if now >= deadline:
                break
            wait = min(0.25, deadline - now)
            if all_seen_at is not None:
                wait = min(wait, max(0.05, settle_s - (now - all_seen_at)))
            rlist, _, _ = select.select([fd], [], [], wait)
            if rlist:
                chunk = os.read(fd, 4096)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode("utf-8", "replace").rstrip("\r")
                    lines.append(line)
                    if verbose:
                        print(line, flush=True)
                    for pat in PANIC_PATTERNS:
                        if pat.search(line):
                            panic_line = line
                            break
                    if panic_line is None:
                        for fpat in forbid_res:
                            if fpat.search(line):
                                panic_line = f"forbidden output matched: {line}"
                                break
                    if panic_line is not None:
                        break
                    for name, pat in milestones:
                        if name not in seen and pat.search(line):
                            seen[name] = time.monotonic() - t0
                    if all_seen_at is None and len(seen) == len(milestones):
                        all_seen_at = time.monotonic()
                if panic_line is not None:
                    break
            elif proc.poll() is not None:
                break
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2.0)

    if buf:
        tail = buf.decode("utf-8", "replace").rstrip("\r\n")
        if tail:
            lines.append(tail)
            if verbose:
                print(tail, flush=True)

    elapsed = time.monotonic() - t0
    missing = [name for name, _ in milestones if name not in seen]
    ok = (panic_line is None) and (len(missing) == 0)
    return ok, missing, "\n".join(lines) + ("\n" if lines else ""), elapsed, panic_line


def main() -> int:
    ap = argparse.ArgumentParser(description="NamiOS SYS-24 driverless QEMU virt smoke test")
    ap.add_argument("--kernel", type=Path, help="path to NAMI_NO_DRIVERS=1 kernel Mach-O (plain or .gz)")
    ap.add_argument("--shim", type=Path, default=DEFAULT_SHIM_IMAGE, help="path to generic ARM64 shim Image")
    ap.add_argument("--build", action="store_true", help="build NAMI_NO_DRIVERS=1 kernel before booting")
    ap.add_argument("--rebuild-shim", action="store_true", help="rebuild shim/out/Image before booting")
    ap.add_argument("--allow-drivers", action="store_true", help="skip 0-driver symbol check on kernel")
    ap.add_argument("--cpus", type=int, default=4, help="number of SMP vCPUs (1..16, default: 4)")
    ap.add_argument("--cpu", default="cortex-a76", help="QEMU -cpu model (default: cortex-a76; e.g. max for ARMv9)")
    ap.add_argument("--el2", action="store_true", help="enable QEMU virtualization=on so shim enters at EL2")
    ap.add_argument("--its", action="store_true", help="explicitly pass its=on to QEMU virt GICv3 machine")
    ap.add_argument("--pci-device", action="append", default=[], help="attach a virtual PCIe device (e.g. edu, virtio-net-pci)")
    ap.add_argument("--top-carveout-mb", type=int, default=0, help="inject synthetic top-of-DRAM /reserved-memory carveout (MiB)")
    ap.add_argument("--memreserve-mb", type=int, default=0, help="inject synthetic top-of-DRAM /memreserve/ block (MiB)")
    ap.add_argument("--no-ramlog-space", action="store_true", help="reserve all non-XNU DRAM to test graceful ramlog disable")
    ap.add_argument("--memory-mb", type=int, default=2048, help="QEMU RAM in MiB (default: 2048)")
    ap.add_argument("--timeout", type=float, default=25.0, help="boot timeout in seconds (default: 25)")
    ap.add_argument("--settle", type=float, default=1.5, help="post-milestone settle window in seconds (default: 1.5)")
    ap.add_argument("--cmdline", default="", help="override kernel boot-args")
    ap.add_argument("--kext", action="append", default=[], help="bundle drop-in .kext into QEMU payload (repeatable)")
    ap.add_argument("--kext-dir", action="append", default=[], help="bundle all *.kext in DIR into QEMU payload")
    ap.add_argument("--no-auto-corecrypto", action="store_true", help="do not auto-build/bundle NamiCoreCrypto.kext when kernel lacks built-in crypto")
    ap.add_argument("--allow-abi-mismatch", action="store_true", help="test-only: pass --allow-abi-mismatch to mkpayload.py")
    ap.add_argument("--expect", action="append", default=[], help="additional regex milestone required in serial log")
    ap.add_argument("--forbid", action="append", default=[], help="regex pattern forbidden in serial log")
    ap.add_argument("--log", type=Path, help="save full serial console output to PATH")
    ap.add_argument("-v", "--verbose", action="store_true", help="stream full serial console output")
    args = ap.parse_args()

    qemu_bin = shutil.which("qemu-system-aarch64")
    if not qemu_bin:
        print("ERROR: qemu-system-aarch64 not found (install qemu-system-arm)", file=sys.stderr)
        return 2

    if args.cpus < 1 or args.cpus > 16:
        print(f"ERROR: --cpus must be 1..16 (got {args.cpus})", file=sys.stderr)
        return 2

    cmdline = args.cmdline or f"debug=0x8 serial=3 -v keepsyms=1 cpus={args.cpus}"

    with tempfile.TemporaryDirectory(prefix="nami-qemu-smoke-") as td:
        tmp = Path(td)
        shim_img = ensure_shim(args.shim, rebuild=args.rebuild_shim)

        if args.build:
            ksrc = build_nodrivers_kernel(tmp / "xnu-out")
        elif args.kernel:
            ksrc = args.kernel.expanduser().resolve()
        elif DEFAULT_NODRIVERS_KERNEL.is_file():
            ksrc = DEFAULT_NODRIVERS_KERNEL
        else:
            ksrc = build_nodrivers_kernel(tmp / "xnu-out")

        if not ksrc.is_file():
            print(f"ERROR: kernel not found: {ksrc}", file=sys.stderr)
            return 2

        kernel_bin = prepare_kernel(ksrc, tmp)
        if not args.allow_drivers:
            verify_driverless_binary(kernel_bin)

        adt_path = tmp / "qemu-virt.adt"
        payload_path = tmp / "payload.bin"

        r_adt = subprocess.run(
            [sys.executable, str(REPO_ROOT / "tools" / "mkadt.py"), str(adt_path), "--qemu", "--cpus", str(args.cpus)],
            capture_output=True, text=True, check=False,
        )
        if r_adt.returncode != 0:
            print(r_adt.stderr or r_adt.stdout, file=sys.stderr)
            return 1

        kext_list = list(args.kext)
        if (
            not args.no_auto_corecrypto
            and not kernel_has_symbol(kernel_bin, "_nami_corecrypto_startup")
            and not kext_bundle_provides(kext_list, args.kext_dir, "NamiCoreCrypto")
        ):
            auto_kdir = tmp / "auto-kexts"
            r_cc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "tools" / "build-device-kexts.py"),
                    "--device",
                    "redfin",
                    "--only",
                    "NamiCoreCrypto",
                    "--out",
                    str(auto_kdir),
                    "--kernel",
                    str(kernel_bin),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            if r_cc.returncode != 0:
                print(r_cc.stderr or r_cc.stdout, file=sys.stderr)
                return 1
            kext_list.insert(0, str(auto_kdir / "NamiCoreCrypto.kext"))

        pay_cmd = [
            sys.executable, str(REPO_ROOT / "tools" / "mkpayload.py"),
            str(kernel_bin), str(adt_path), str(payload_path),
            "--cmdline", cmdline,
        ]
        for kp in kext_list:
            pay_cmd += ["--kext", str(Path(kp).expanduser().resolve())]
        for kd in args.kext_dir:
            pay_cmd += ["--kext-dir", str(Path(kd).expanduser().resolve())]
        if args.allow_abi_mismatch:
            pay_cmd.append("--allow-abi-mismatch")
        r_pay = subprocess.run(pay_cmd, capture_output=True, text=True, check=False)
        if r_pay.returncode != 0:
            print(r_pay.stderr or r_pay.stdout, file=sys.stderr)
            return 1

        dtb_path: Path | None = None
        if args.top_carveout_mb > 0 or args.memreserve_mb > 0 or args.no_ramlog_space:
            machine = "virt,gic-version=3"
            if args.its:
                machine += ",its=on"
            if args.el2:
                machine += ",virtualization=on"
            dtb_path = build_patched_qemu_dtb(
                qemu_bin=qemu_bin,
                machine=machine,
                cpu_model=args.cpu,
                cpus=args.cpus,
                memory_mb=args.memory_mb,
                work_dir=tmp,
                top_carveout_mb=args.top_carveout_mb,
                memreserve_mb=args.memreserve_mb,
                no_ramlog_space=args.no_ramlog_space,
            )

        ok, missing, log_text, elapsed, panic_line = run_qemu(
            qemu_bin=qemu_bin,
            shim_image=shim_img,
            payload=payload_path,
            cpus=args.cpus,
            memory_mb=args.memory_mb,
            timeout_s=args.timeout,
            settle_s=args.settle,
            verbose=args.verbose,
            extra_expect=args.expect,
            forbid_patterns=args.forbid,
            el2=args.el2,
            its=args.its,
            pci_devices=args.pci_device,
            cpu_model=args.cpu,
            dtb_path=dtb_path,
        )

    if args.log:
        args.log.parent.mkdir(parents=True, exist_ok=True)
        args.log.write_text(log_text, encoding="utf-8")

    if ok:
        print(
            f"PASS: NAMI_NO_DRIVERS=1 booted on QEMU virt ({args.cpus} CPUs, {args.memory_mb} MiB) "
            f"to BSD root-wait with 0 panics in {elapsed:.2f}s (all {len(build_milestones(args.cpus, extra_expect=args.expect))} milestones)"
        )
        return 0

    print(f"FAIL: QEMU smoke test failed in {elapsed:.2f}s", file=sys.stderr)
    if panic_line is not None:
        print(f"  panic detected: {panic_line}", file=sys.stderr)
    if missing:
        print(f"  missing milestones: {', '.join(missing)}", file=sys.stderr)
    if not args.verbose and log_text:
        tail = "\n".join(log_text.splitlines()[-40:])
        print("--- last 40 lines of serial log ---", file=sys.stderr)
        print(tail, file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
