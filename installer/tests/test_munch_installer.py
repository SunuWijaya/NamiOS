"""Host-only tests for the device-aware munch (header v1) boot image builder path."""

from __future__ import annotations

import gzip
import struct
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from installer import InstallerError  # noqa: E402
from installer import builder as builder_mod  # noqa: E402
from installer import catalog as catalog_mod  # noqa: E402
from installer import extract as extract_mod  # noqa: E402
from installer import scanner as scanner_mod  # noqa: E402
from installer.builder import (  # noqa: E402
    BuildConfig,
    _load_fdt_bytes,
    _pack_v1_kernel_stream,
    build_boot_image,
)
from installer.catalog import build_cmdline, find_executable, load_device_profile  # noqa: E402
from installer.cli import build_parser, main as cli_main  # noqa: E402


def _minimal_fdt_bytes() -> bytes:
    return struct.pack(">II", 0xD00DFEED, 40) + b"\x00" * 32


def _make_minimal_macho_kernel(path: Path) -> Path:
    """Minimal valid 64-bit ARM64 Mach-O (__TEXT + LC_UNIXTHREAD) for mkpayload.py."""
    page = 0x4000
    vmaddr = 0xFFFFFE0008000000
    entry_pc = vmaddr + 0x1000

    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19,
        72,
        b"__TEXT".ljust(16, b"\x00"),
        vmaddr,
        page,
        0,
        page,
        5,
        5,
        0,
        0,
    )
    regs = [0] * 34
    regs[32] = entry_pc
    thread_cmd = struct.pack("<IIII", 0x5, 16 + 34 * 8, 6, 68) + struct.pack("<34Q", *regs)
    cmds = seg_cmd + thread_cmd
    mach_hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(cmds), 0, 0)
    blob = bytearray(page)
    blob[: len(mach_hdr)] = mach_hdr
    blob[len(mach_hdr) : len(mach_hdr) + len(cmds)] = cmds
    path.write_bytes(bytes(blob))
    return path


def _make_minimal_d421ap_adt(path: Path) -> Path:
    """Tiny valid D421AP-shaped Apple DeviceTree for mkadt.py + build_boot_image."""
    tools_dir = REPO_ROOT / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))
    import adt  # noqa: E402

    def node(name: str, props: list[tuple[str, bytes]], children=None):
        n = adt.Node()
        n.props = [("name", 0, name.encode() + b"\x00")] + [(k, 0, v) for k, v in props]
        n.children = children or []
        return n

    haptics = node("haptics", [("AAPL,phandle", struct.pack("<I", 3)), ("actuator-type", b"closed-loop\x00")])
    product = node(
        "product",
        [
            ("AAPL,phandle", struct.pack("<I", 2)),
            ("product-name", b"iPhone 11 Pro\x00"),
            ("baseband-chipset", b"ice19\x00"),
        ],
        [haptics],
    )
    backlight = node(
        "backlight",
        [
            ("AAPL,phandle", struct.pack("<I", 4)),
            ("max-nit-value", struct.pack("<I", 800)),
            ("LmaxProduct", struct.pack("<I", 800 << 16)),
        ],
    )
    root = node("device-tree", [("AAPL,phandle", struct.pack("<I", 1))], [product, backlight])
    path.write_bytes(adt.serialize(root))
    return path


def _write_shim_lz4(monkeypatch, tmp_path: Path, raw: bytes) -> Path:
    raw_path = tmp_path / "shim-Image.raw"
    raw_path.write_bytes(raw)
    lz4_path = tmp_path / "shim-Image.lz4"
    lz4 = find_executable(("lz4",))
    if lz4:
        proc = subprocess.run([lz4, "-c", str(raw_path)], capture_output=True)
        assert proc.returncode == 0, proc.stderr.decode("utf-8", "replace")
        lz4_path.write_bytes(proc.stdout)
    else:
        # Windows hosts may not have lz4; keep the builder pipeline testable.
        lz4_path.write_bytes(b"placeholder-lz4")
        monkeypatch.setattr(builder_mod, "_require_lz4", lambda: "lz4")
        monkeypatch.setattr(builder_mod, "_decompress_lz4_bytes", lambda _path: raw)
    return lz4_path


def _script_name(cmd: list[str]) -> str:
    for tok in cmd:
        text = str(tok)
        if text.lower().endswith(".py"):
            return Path(text).name.lower()
    return ""


def _find_cmd(calls: list[list[str]], script: str) -> list[str]:
    for cmd in calls:
        if _script_name(cmd) == script.lower():
            return cmd
    got = [_script_name(c) for c in calls]
    raise AssertionError(f"no command for {script}: got {got}")


def _flag_value(cmd: list[str], flag: str) -> str:
    for i, tok in enumerate(cmd):
        if tok == flag:
            assert i + 1 < len(cmd), f"{flag} has no value in {cmd}"
            return str(cmd[i + 1])
    raise AssertionError(f"flag {flag} not found in {cmd}")


def test_load_fdt_bytes_valid_and_invalid(tmp_path: Path):
    good = _minimal_fdt_bytes()
    good_path = tmp_path / "live.dtb"
    good_path.write_bytes(good)
    assert _load_fdt_bytes(good_path) == good

    bad_magic_path = tmp_path / "bad-magic.dtb"
    bad_magic_path.write_bytes(b"\x00\x00\x00\x00" + good[4:])
    with pytest.raises(InstallerError):
        _load_fdt_bytes(bad_magic_path)

    short_path = tmp_path / "short.dtb"
    short_path.write_bytes(good[:39])
    with pytest.raises(InstallerError):
        _load_fdt_bytes(short_path)

    bad_total_path = tmp_path / "bad-total.dtb"
    bad_total_path.write_bytes(struct.pack(">II", 0xD00DFEED, 44) + b"\x00" * 32)
    with pytest.raises(InstallerError):
        _load_fdt_bytes(bad_total_path)

    extra_path = tmp_path / "extra.dtb"
    extra_path.write_bytes(good + b"\x00")
    with pytest.raises(InstallerError):
        _load_fdt_bytes(extra_path)


def test_pack_v1_kernel_stream_appends_dtb_after_gzip(tmp_path: Path):
    lz4 = find_executable(("lz4",))
    if not lz4:
        pytest.skip("lz4 CLI not available on this host")

    raw = bytes(range(256)) * 8
    raw_path = tmp_path / "shim-Image.raw"
    raw_path.write_bytes(raw)
    proc = subprocess.run([lz4, "-c", str(raw_path)], capture_output=True)
    assert proc.returncode == 0, proc.stderr.decode("utf-8", "replace")
    shim_lz4 = tmp_path / "shim-Image.lz4"
    shim_lz4.write_bytes(proc.stdout)

    dtb = _minimal_fdt_bytes()
    dtb_path = tmp_path / "live.dtb"
    dtb_path.write_bytes(dtb)
    out_path = tmp_path / "kernel-v1.bin"

    data = _pack_v1_kernel_stream(shim_lz4, dtb_path, out_path)
    assert out_path.read_bytes() == data
    assert data.endswith(dtb)
    gz_part = data[: -len(dtb)]
    assert gzip.decompress(gz_part) == raw
    assert gz_part[4:8] == b"\x00\x00\x00\x00"  # deterministic mtime=0


def test_munch_boot_image_argv(tmp_path: Path, monkeypatch):
    munch = load_device_profile("munch")
    assert str(munch.boot_header_version) == "1"

    kernel = _make_minimal_macho_kernel(tmp_path / "kernel.development.nami")
    raw_shim = b"munch raw shim image payload " * 32
    shim_lz4 = _write_shim_lz4(monkeypatch, tmp_path, raw_shim)
    d421_adt = _make_minimal_d421ap_adt(tmp_path / "d421ap.adt")
    dtb = _minimal_fdt_bytes()
    dtb_path = tmp_path / "live.dtb"
    dtb_path.write_bytes(dtb)

    gpufw = tmp_path / "gpufw"
    gpufw.mkdir()
    for name in ("a650_gmu.bin", "a650_sqe.fw", "a650_zap.mdt", "a650_zap.b02"):
        (gpufw / name).write_bytes(b"FW" + name.encode() + b"\x00" * 32)

    calls: list[list[str]] = []
    logs: list[str] = []
    real_run = builder_mod.run_tool

    def spy(script, args, repo_root=REPO_ROOT):
        cmd = [str(script), *map(str, args)]
        calls.append(list(cmd))
        name = _script_name(cmd)
        if name in ("mkadt.py", "mkpayload.py", "mkbootimg.py"):
            return real_run(script, args, repo_root)
        if name == "avbtool.py":
            raise AssertionError(f"avbtool must not be invoked when avb_footer=false: {cmd}")
        return real_run(script, args, repo_root)

    monkeypatch.setattr(builder_mod, "run_tool", spy)
    boot_out = tmp_path / "namios-munch-boot.img"
    cmdline = build_cmdline("userdata", enable_touchid=False, device=munch)
    binfo = build_boot_image(
        kernel_path=kernel,
        shim_lz4_path=shim_lz4,
        d421ap_adt_path=d421_adt,
        gpufw_dir=gpufw,
        output_boot_img=boot_out,
        cmdline=cmdline,
        enable_touchid=False,
        device=munch,
        dtb_path=dtb_path,
        repo_root=REPO_ROOT,
        log=logs.append,
    )
    assert binfo["path"] == str(boot_out)

    adt_cmd = _find_cmd(calls, "mkadt.py")
    assert _flag_value(adt_cmd, "--device") == "munch"
    assert "--pixel5-buttons" not in adt_cmd
    assert "--mesa" not in adt_cmd
    assert "--no-mesa" not in adt_cmd
    for flag in ("--highmem", "--flash", "--backlight"):
        assert flag in adt_cmd
    assert _flag_value(adt_cmd, "--adt") == str(d421_adt)

    mp_cmd = _find_cmd(calls, "mkpayload.py")
    assert _flag_value(mp_cmd, "--device") == "munch"
    assert _flag_value(mp_cmd, "--cmdline") == cmdline
    assert _flag_value(mp_cmd, "--gpufw") == str(gpufw)

    mkb_cmd = _find_cmd(calls, "mkbootimg.py")
    assert _flag_value(mkb_cmd, "--header_version") == "1"
    assert _flag_value(mkb_cmd, "--base") == "0x10000000"
    assert _flag_value(mkb_cmd, "--pagesize") == "2048"
    assert _flag_value(mkb_cmd, "--kernel_offset") == "0x00008000"
    assert _flag_value(mkb_cmd, "--ramdisk_offset") == "0x01000000"
    assert _flag_value(mkb_cmd, "--tags_offset") == "0x00000100"
    assert _flag_value(mkb_cmd, "--os_version") == "13.0.0"
    assert _flag_value(mkb_cmd, "--os_patch_level") == "2023-08"
    assert _flag_value(mkb_cmd, "--cmdline") == "console=null"
    assert Path(_flag_value(mkb_cmd, "--kernel")).name == "kernel-v1.bin"
    assert "--dtb" not in mkb_cmd
    assert "--kernel_offset" in mkb_cmd and "--base" in mkb_cmd
    assert all(_script_name(c) != "avbtool.py" for c in calls)

    # Device-aware log wording (no redfin/Adreno 620 strings).
    assert any("Adreno 650" in line for line in logs)
    assert not any("Adreno 620" in line for line in logs)
    assert not any("Pixel 5" in line for line in logs)

    # Inspect the v1 header and appended gzip+DTB kernel stream.
    data = boot_out.read_bytes()
    assert data[:8] == b"ANDROID!"
    assert struct.unpack_from("<I", data, 36)[0] == 2048
    assert struct.unpack_from("<I", data, 40)[0] == 1
    assert struct.unpack_from("<I", data, 12)[0] == 0x10008000
    assert struct.unpack_from("<I", data, 20)[0] == 0x11000000
    assert struct.unpack_from("<I", data, 32)[0] == 0x10000100
    kernel_size = struct.unpack_from("<I", data, 8)[0]
    ramdisk_size = struct.unpack_from("<I", data, 16)[0]
    page = 2048
    stream = data[page : page + kernel_size]
    assert stream.endswith(dtb)
    assert gzip.decompress(stream[: -len(dtb)]) == raw_shim

    ramdisk_off = page + ((kernel_size + page - 1) // page) * page
    payload = data[ramdisk_off : ramdisk_off + ramdisk_size]
    assert payload[:8] == b"SWEETXNU"
    tools_dir = REPO_ROOT / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))
    import adt as adt_mod  # noqa: E402

    adt_off, adt_size = struct.unpack_from("<2Q", payload, 0x20)
    root, _ = adt_mod.parse(payload[adt_off : adt_off + adt_size])
    chosen = next(c for c in root.children if c.name == "chosen")
    boards = [c for c in chosen.children if c.name == "nami-board"]
    assert len(boards) == 1
    props = {k: v for k, _f, v in boards[0].props}
    assert props["codename"].rstrip(b"\x00") == b"munch"
    assert struct.unpack("<Q", props["mdss_carve"])[0] == 0x9D400000
    assert struct.unpack("<Q", props["dsi_pkt_mem"])[0] == 0x9E200000
    assert "apps_smmu" not in props
    assert not [k for k in props if k.startswith(("irq-", "stream-"))]
    # No AVB footer: the image is not padded to the 192 MiB boot partition.
    assert len(data) < munch.boot_partition_size


def test_header_v1_boot_image_requires_dtb(tmp_path: Path):
    munch = load_device_profile("munch")
    with pytest.raises(InstallerError, match=r"header v1 boot image requires --dtb"):
        build_boot_image(
            kernel_path=tmp_path / "kernel",
            shim_lz4_path=tmp_path / "shim-Image.lz4",
            d421ap_adt_path=tmp_path / "d421ap.adt",
            gpufw_dir=tmp_path / "gpufw",
            output_boot_img=tmp_path / "boot.img",
            cmdline=build_cmdline("userdata", enable_touchid=False, device=munch),
            device=munch,
            dtb_path=None,
            repo_root=REPO_ROOT,
            log=lambda _line: None,
        )


def test_run_build_validates_dtb_and_lz4_before_input_scan(tmp_path: Path, monkeypatch):
    munch = load_device_profile("munch")
    monkeypatch.setattr(builder_mod, "ACTIVE_DEVICE", munch)

    def _no_scan(*_args, **_kwargs):
        raise AssertionError("scan_inputs must not run before --dtb/lz4 validation")

    monkeypatch.setattr(builder_mod, "scan_inputs", _no_scan)

    def _cfg(dtb_path: Path | None) -> BuildConfig:
        return BuildConfig(
            input_dir=tmp_path / "inputs",
            output_dir=tmp_path / "out",
            work_dir=tmp_path / "work",
            device="munch",
            dtb_path=dtb_path,
        )

    with pytest.raises(InstallerError, match=r"header v1 boot image requires --dtb"):
        builder_mod.run_build(_cfg(None), log=lambda _line: None)

    bad_dtb = tmp_path / "bad.dtb"
    bad_dtb.write_bytes(b"\x00" * 64)
    with pytest.raises(InstallerError, match=r"not an FDT"):
        builder_mod.run_build(_cfg(bad_dtb), log=lambda _line: None)

    good_dtb = tmp_path / "live.dtb"
    good_dtb.write_bytes(_minimal_fdt_bytes())
    monkeypatch.setattr(builder_mod, "find_executable", lambda _names: None)
    with pytest.raises(InstallerError, match=r"lz4"):
        builder_mod.run_build(_cfg(good_dtb), log=lambda _line: None)


def test_v3_redfin_argv_unchanged(tmp_path: Path, monkeypatch):
    redfin = load_device_profile("redfin")
    assert str(redfin.boot_header_version) == "3"

    kernel = _make_minimal_macho_kernel(tmp_path / "kernel.development.nami")
    shim_lz4 = tmp_path / "shim-Image.lz4"
    shim_lz4.write_bytes(b"does-not-need-lz4-for-v3")
    d421_adt = _make_minimal_d421ap_adt(tmp_path / "d421ap.adt")

    gpufw = tmp_path / "gpufw"
    gpufw.mkdir()
    for name in redfin.gpu_boot_fw_files:
        (gpufw / name).write_bytes(b"FW" + name.encode() + b"\x00" * 32)

    calls: list[list[str]] = []
    real_run = builder_mod.run_tool

    def spy(script, args, repo_root=REPO_ROOT):
        cmd = [str(script), *map(str, args)]
        calls.append(list(cmd))
        name = _script_name(cmd)
        if name in ("mkadt.py", "mkpayload.py", "mkbootimg.py"):
            return real_run(script, args, repo_root)
        if name == "avbtool.py":
            # Keep the test light: argv is what matters here, not a 96 MiB sparse fill.
            return ""
        return real_run(script, args, repo_root)

    monkeypatch.setattr(builder_mod, "run_tool", spy)
    boot_out = tmp_path / "namios-redfin-boot.img"
    cmdline = build_cmdline("userdata", enable_touchid=False, device=redfin)
    build_boot_image(
        kernel_path=kernel,
        shim_lz4_path=shim_lz4,
        d421ap_adt_path=d421_adt,
        gpufw_dir=gpufw,
        output_boot_img=boot_out,
        cmdline=cmdline,
        enable_touchid=False,
        device=redfin,
        dtb_path=None,
        repo_root=REPO_ROOT,
        log=lambda _line: None,
    )

    adt_cmd = _find_cmd(calls, "mkadt.py")
    # Redfin's v3 path is declarative now: device pack drives ADT and GPU firmware.
    assert _flag_value(adt_cmd, "--device") == "redfin"
    assert "--no-mesa" not in adt_cmd
    assert "--mesa" not in adt_cmd
    assert _flag_value(adt_cmd, "--pixel5-buttons") == str(redfin.adt_config["buttons"])
    assert _flag_value(adt_cmd, "--adt") == str(d421_adt)
    for flag in ("--highmem", "--flash", "--backlight"):
        assert flag in adt_cmd
    assert "munch" not in adt_cmd

    mp_cmd = _find_cmd(calls, "mkpayload.py")
    assert _flag_value(mp_cmd, "--device") == "redfin"
    assert _flag_value(mp_cmd, "--cmdline") == cmdline
    assert _flag_value(mp_cmd, "--gpufw") == str(gpufw)

    mkb_cmd = _find_cmd(calls, "mkbootimg.py")
    assert _flag_value(mkb_cmd, "--header_version") == "3"
    assert _flag_value(mkb_cmd, "--kernel") == str(shim_lz4)
    assert Path(_flag_value(mkb_cmd, "--ramdisk")).name == "sweet.payload"
    assert _flag_value(mkb_cmd, "--os_version") == "14.0.0"
    assert _flag_value(mkb_cmd, "--os_patch_level") == "2023-11"
    assert _flag_value(mkb_cmd, "--cmdline") == "console=null"
    assert "--output" in mkb_cmd
    assert "--dtb" not in mkb_cmd
    for flag in ("--base", "--pagesize", "--kernel_offset", "--ramdisk_offset", "--tags_offset"):
        assert flag not in mkb_cmd

    avb_cmd = _find_cmd(calls, "avbtool.py")
    assert "add_hash_footer" in avb_cmd
    assert _flag_value(avb_cmd, "--partition_size") == str(redfin.boot_partition_size)
    assert _flag_value(avb_cmd, "--partition_name") == "boot"
    assert _flag_value(avb_cmd, "--salt") == redfin.boot_avb_salt
    assert _flag_value(avb_cmd, "--hash_algorithm") == "sha256"
    assert "munch" not in avb_cmd
    assert boot_out.read_bytes()[:8] == b"ANDROID!"

    # Redfin's declarative ADT/payload output: feature-driven ISP/mesa nodes,
    # backlight present, and Adreno 620 GPU firmware packed.
    unpack_dir = tmp_path / "redfin-unpack"
    subprocess.run(
        [
            sys.executable,
            str(REPO_ROOT / "tools" / "agent" / "vendor" / "mkbootimg" / "unpack_bootimg.py"),
            "--boot_img",
            str(boot_out),
            "--out",
            str(unpack_dir),
        ],
        check=True,
        capture_output=True,
    )
    pay = (unpack_dir / "ramdisk").read_bytes()
    assert pay[:8] == b"SWEETXNU"
    tools_dir = REPO_ROOT / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))
    import adt as adt_mod  # noqa: E402

    adt_off, adt_size = struct.unpack_from("<2Q", pay, 0x20)
    root, _ = adt_mod.parse(pay[adt_off : adt_off + adt_size])
    arm_io = next(c for c in root.children if c.name == "arm-io")
    arm_io_kids = {c.name for c in arm_io.children}
    assert "isp" in arm_io_kids
    assert "mesa" in arm_io_kids
    assert any(c.name == "backlight" for c in root.children)
    chosen = next(c for c in root.children if c.name == "chosen")
    chosen_props = {k for k, _f, _v in chosen.props}
    assert "gpufw,a620_zap.mdt" in chosen_props
    assert "gpufw,a620_zap.b02" in chosen_props


def test_munch_board_node_validation_fdt_only(tmp_path: Path):
    tools_dir = REPO_ROOT / "tools"
    if str(tools_dir) not in sys.path:
        sys.path.insert(0, str(tools_dir))
    import adt as adt_mod  # noqa: E402
    import mkadt as mkadt_mod  # noqa: E402

    dev_toml = mkadt_mod.load_device_toml(repo_dir=REPO_ROOT, codename="munch")
    soc = dev_toml.get("soc") or {}
    assert soc.get("fdt_first") is True
    board_only = list(soc.get("board_only_addrs") or ())
    assert {"mdss_carve", "dsi_pkt_mem"}.issubset(set(board_only))

    out = tmp_path / "munch.adt"
    res = subprocess.run(
        [sys.executable, str(tools_dir / "mkadt.py"), str(out), "--device", "munch", "--highmem"],
        cwd=REPO_ROOT,
        capture_output=True,
        text=True,
    )
    assert res.returncode == 0, res.stderr + res.stdout

    root, _ = adt_mod.parse(out.read_bytes())
    chosen = next(c for c in root.children if c.name == "chosen")
    boards = [c for c in chosen.children if c.name == "nami-board"]
    assert len(boards) == 1
    props = {k: v for k, _f, v in boards[0].props}
    assert props["codename"].rstrip(b"\x00") == b"munch"
    assert props["soc"].rstrip(b"\x00") == b"sm8250"
    for key, want in (("mdss_carve", 0x9D400000), ("dsi_pkt_mem", 0x9E200000)):
        assert key in props, f"missing board-only addr {key}"
        assert struct.unpack("<Q", props[key])[0] == want
    assert "apps_smmu" not in props
    assert not [k for k in props if k.startswith(("irq-", "stream-"))]

    mkadt_mod.validate_nami_board_node(
        root,
        mkadt_mod.load_required_board_keys(repo_dir=REPO_ROOT),
        fdt_only=True,
        board_only_addrs=board_only,
    )
    with pytest.raises(ValueError):
        mkadt_mod.validate_nami_board_node(root, mkadt_mod.load_required_board_keys(repo_dir=REPO_ROOT))


def test_cli_build_dtb_option_and_config(tmp_path: Path, monkeypatch):
    dtb = tmp_path / "live.dtb"
    dtb.write_bytes(_minimal_fdt_bytes())
    args = build_parser().parse_args(["build", "--dtb", str(dtb)])
    assert args.dtb == str(dtb)

    captured: dict[str, BuildConfig] = {}

    def fake_run_build(cfg: BuildConfig):
        captured["cfg"] = cfg
        return {"outputs": {}}

    monkeypatch.setattr("installer.cli.run_build", fake_run_build)
    rc = cli_main(
        [
            "build",
            "--dtb",
            str(dtb),
            "--inputs",
            str(tmp_path / "inputs"),
            "--output",
            str(tmp_path / "out"),
            "--work",
            str(tmp_path / "work"),
            "--json",
        ]
    )
    assert rc == 0
    assert captured["cfg"].dtb_path == dtb.resolve()

    build_parser().parse_args(["build"])
    assert BuildConfig(input_dir=tmp_path, output_dir=tmp_path, work_dir=tmp_path).dtb_path is None


# ---- MUNCH-05 Task 3: structured firmware inputs and device-aware firmware messages ----


def _make_munch_structured_fw(root: Path) -> Path:
    gpufw = root / "gpufw"
    gpufw.mkdir(parents=True, exist_ok=True)
    for name in ("a650_gmu.bin", "a650_sqe.fw", "a650_zap.mdt", "a650_zap.b02"):
        (gpufw / name).write_bytes(b"FW" + name.encode() + b"\x00" * 8)
    modem = root / "fw" / "modem"
    modem.mkdir(parents=True, exist_ok=True)
    (modem / "bd_l11rgl.elf").write_bytes(b"WLAN" + b"\x00" * 8)
    (root / "fw" / "adsp.mdt").write_bytes(b"ADSP" + b"\x00" * 8)
    sensors = root / "hexagon" / "vendor" / "etc" / "sensors"
    sensors.mkdir(parents=True, exist_ok=True)
    (sensors / "sns_reg_config").write_bytes(b"sensor-cfg")
    fpc_ta = root / "fpc" / "ta"
    fpc_ta.mkdir(parents=True, exist_ok=True)
    (fpc_ta / "fpctzappfingerprint.mdt").write_bytes(b"FPC-TA")
    return root


def test_munch_structured_inputs_scan_and_stage(tmp_path: Path, monkeypatch):
    munch = load_device_profile("munch")
    monkeypatch.setattr(extract_mod, "ACTIVE_DEVICE", munch)
    monkeypatch.setattr(scanner_mod, "ACTIVE_DEVICE", munch)

    inputs = tmp_path / "inputs"
    fw_munch = _make_munch_structured_fw(inputs / "fw-munch")

    report = scanner_mod.scan_inputs(
        input_dir=inputs,
        repo_root=tmp_path,
        pf27_dir=tmp_path / "no-pf27",
        work_dir=tmp_path,
    )
    slots = {s["id"]: s for s in report["slots"]}
    assert slots["pixel_factory"]["status"] == "ready"
    fw_arts = [a for a in slots["pixel_factory"]["artifacts"] if a["kind"] == "fw_dir"]
    assert len(fw_arts) == 1
    assert Path(fw_arts[0]["path"]).resolve() == fw_munch.resolve()

    logs: list[str] = []
    stage = extract_mod.extract_pixel_firmware(
        factory_artifacts=[{"kind": "fw_dir", "path": str(fw_munch)}],
        device_artifacts=[],
        work_dir=tmp_path / "work",
        log=logs.append,
    )
    assert sorted(p.name for p in (stage / "gpufw").iterdir()) == [
        "a650_gmu.bin",
        "a650_sqe.fw",
        "a650_zap.b02",
        "a650_zap.mdt",
    ]
    assert (stage / "fw" / "modem" / "bd_l11rgl.elf").is_file()
    assert (stage / "fw" / "adsp.mdt").is_file()
    assert (stage / "hexagon" / "vendor" / "etc" / "sensors" / "sns_reg_config").is_file()
    assert (stage / "fpc" / "ta" / "fpctzappfingerprint.mdt").is_file()
    assert sorted(p.name for p in (stage / "fw").iterdir()) == ["adsp.mdt", "modem"]
    assert not any("a620" in p.name or "redfin" in p.name for p in (stage / "fw").rglob("*"))
    assert not any("Pixel 5" in line for line in logs)
    assert not any("A620" in line for line in logs)

    # Removing one required GPU file must fail with the active device name and missing file.
    (fw_munch / "gpufw" / "a650_zap.mdt").unlink()
    with pytest.raises(InstallerError) as excinfo:
        extract_mod.extract_pixel_firmware(
            factory_artifacts=[{"kind": "fw_dir", "path": str(fw_munch)}],
            device_artifacts=[],
            work_dir=tmp_path / "work-missing",
            log=lambda _line: None,
        )
    msg = str(excinfo.value)
    assert "a650_zap.mdt" in msg
    assert "munch" in msg
    assert "POCO F4" in msg
    assert "Pixel 5" not in msg
    assert "A620" not in msg


def test_munch_flat_firmware_dir_uses_profile_gpu_and_wlan(tmp_path: Path, monkeypatch):
    munch = load_device_profile("munch")
    monkeypatch.setattr(extract_mod, "ACTIVE_DEVICE", munch)
    monkeypatch.setattr(scanner_mod, "ACTIVE_DEVICE", munch)

    flat = tmp_path / "flat-munch"
    flat.mkdir()
    for name in ("a650_gmu.bin", "a650_sqe.fw", "a650_zap.mdt", "a650_zap.b02", "a650_zap.b03"):
        (flat / name).write_bytes(b"FW" + name.encode() + b"\x00" * 8)
    for name in ("a620_zap.mdt", "a620_zap.b02"):
        (flat / name).write_bytes(b"STALE" + name.encode() + b"\x00" * 8)
    (flat / "bd_l11rgl.elf").write_bytes(b"WLAN" + b"\x00" * 8)

    stage = tmp_path / "stage"
    extract_mod._merge_fw_directory(flat, stage, lambda _line: None)
    assert sorted(p.name for p in (stage / "gpufw").iterdir()) == [
        "a650_gmu.bin",
        "a650_sqe.fw",
        "a650_zap.b02",
        "a650_zap.b03",
        "a650_zap.mdt",
    ]
    assert (stage / "fw" / "modem" / "bd_l11rgl.elf").is_file()
    assert sorted(p.name for p in (stage / "fw").iterdir()) == [
        "a650_gmu.bin",
        "a650_sqe.fw",
        "a650_zap.b02",
        "a650_zap.b03",
        "a650_zap.mdt",
        "modem",
    ]
    assert not any("a620" in p.name for p in (stage / "gpufw").iterdir())
    assert not any("a620" in p.name or "redfin" in p.name for p in (stage / "fw").rglob("*"))

    # The structured wlan board-data marker alone identifies a munch fw dir.
    wlan_only = tmp_path / "fw-munch-wlan"
    (wlan_only / "fw" / "modem").mkdir(parents=True)
    (wlan_only / "fw" / "modem" / "bd_l11rgl.elf").write_bytes(b"WLAN")
    detected = scanner_mod.inspect_directory(wlan_only)
    wlan_art = next(a for a in detected if a.slot == "pixel_factory" and a.kind == "fw_dir")
    assert wlan_art.details["has_wlan_board_data"] is True
    assert wlan_art.details["has_gpu"] is False

    # Required GPU firmware is all-or-nothing for readiness: a partial dir is not ready.
    partial = tmp_path / "partial-munch"
    partial.mkdir()
    (partial / "a650_gmu.bin").write_bytes(b"FW")
    report = scanner_mod.scan_inputs(
        input_dir=partial,
        repo_root=tmp_path,
        pf27_dir=tmp_path / "no-pf27",
        work_dir=tmp_path,
    )
    pf_slot = next(s for s in report["slots"] if s["id"] == "pixel_factory")
    assert pf_slot["status"] == "partial"
    assert "a650_zap.mdt" in pf_slot["note"]
    partial_art = next(a for a in pf_slot["artifacts"] if a["kind"] == "fw_dir")
    assert partial_art["details"]["has_gpu"] is False
    assert "a650_zap.mdt" in partial_art["details"]["missing_gpu"]

    # Flat modem/<board> and top-level <board> wlan board data are detected too.
    for layout_name, rel_parts in (
        ("flat-modem-munch", ("modem", "bd_l11rgl.elf")),
        ("flat-top-munch", ("bd_l11rgl.elf",)),
    ):
        flat_dir = tmp_path / layout_name
        flat_dir.mkdir()
        for name in munch.gpu_boot_fw_files:
            (flat_dir / name).write_bytes(b"FW" + name.encode())
        wlan_path = flat_dir.joinpath(*rel_parts)
        wlan_path.parent.mkdir(parents=True, exist_ok=True)
        wlan_path.write_bytes(b"WLAN")
        arts = [a for a in scanner_mod.inspect_directory(flat_dir) if a.kind == "fw_dir"]
        assert len(arts) == 1
        assert arts[0].details["has_gpu"] is True
        assert arts[0].details["has_wlan_board_data"] is True
        flat_report = scanner_mod.scan_inputs(
            input_dir=flat_dir,
            repo_root=tmp_path,
            pf27_dir=tmp_path / "no-pf27",
            work_dir=tmp_path,
        )
        flat_slot = next(s for s in flat_report["slots"] if s["id"] == "pixel_factory")
        assert flat_slot["status"] == "ready"


def test_redfin_firmware_staging_and_groups_unchanged(tmp_path: Path, monkeypatch):
    redfin = load_device_profile("redfin")
    monkeypatch.setattr(extract_mod, "ACTIVE_DEVICE", redfin)

    flat = tmp_path / "fw-redfin"
    flat.mkdir()
    for name in ("a650_gmu.bin", "a650_sqe.fw", "a620_zap.mdt", "a620_zap.b02", "adsp.mdt"):
        (flat / name).write_bytes(b"FW" + name.encode() + b"\x00" * 8)
    (flat / "bdwlan-redfin.bin").write_bytes(b"WLAN" + b"\x00" * 8)

    stage = tmp_path / "stage"
    extract_mod._merge_fw_directory(flat, stage, lambda _line: None)
    assert sorted(p.name for p in (stage / "gpufw").iterdir()) == [
        "a620_zap.b02",
        "a620_zap.mdt",
        "a650_gmu.bin",
        "a650_sqe.fw",
    ]
    assert (stage / "fw" / "modem" / "bdwlan-redfin.bin").is_file()
    assert (stage / "fw" / "adsp.mdt").is_file()
    assert sorted(p.name for p in (stage / "fw").iterdir()) == [
        "a620_zap.b02",
        "a620_zap.mdt",
        "a650_gmu.bin",
        "a650_sqe.fw",
        "adsp.mdt",
        "modem",
    ]

    red_groups = {g.id: g for g in catalog_mod.firmware_groups_for(redfin)}
    assert red_groups["gpu"].expected_files == (
        "gpufw/a650_gmu.bin",
        "gpufw/a650_sqe.fw",
        "gpufw/a620_zap.mdt",
        "gpufw/a620_zap.b02",
    )
    assert red_groups["wifi"].expected_files == (
        "fw/modem/wlanmdsp.mbn",
        "fw/modem/modemuw.jsn",
        "fw/modem/bdwlan-redfin.bin",
    )


def test_munch_firmware_groups_are_profile_driven():
    munch = load_device_profile("munch")
    groups = {g.id: g for g in catalog_mod.firmware_groups_for(munch)}
    assert groups["gpu"].expected_files == tuple(f"gpufw/{n}" for n in munch.gpu_boot_fw_files)
    assert "a650_zap.mdt" in " ".join(groups["gpu"].expected_files)
    assert "a620" not in " ".join(groups["gpu"].expected_files).lower()
    assert "Adreno 650" in groups["gpu"].label
    assert "Adreno 620" not in groups["gpu"].label
    assert "fw/modem/bd_l11rgl.elf" in groups["wifi"].expected_files
    assert "bdwlan-redfin.bin" not in " ".join(groups["wifi"].expected_files)
    assert "Pixel 5" not in groups["wifi"].description
    assert "redfin" not in groups["wifi"].description


def test_redfin_missing_gpu_error_names_profile(tmp_path: Path, monkeypatch):
    redfin = load_device_profile("redfin")
    monkeypatch.setattr(extract_mod, "ACTIVE_DEVICE", redfin)
    with pytest.raises(InstallerError) as excinfo:
        extract_mod.extract_pixel_firmware([], [], tmp_path / "work", lambda _line: None)
    msg = str(excinfo.value)
    assert "redfin" in msg
    assert "Google Pixel 5" in msg
    assert "A620" not in msg
    for name in redfin.gpu_boot_fw_files:
        assert name in msg
