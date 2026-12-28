"""`ios27-installer selftest`: does this program work on this computer? Needs no phone, no network and none of the user's files.

CI runs it in every packaged program, on the system that program is for.
"""

from __future__ import annotations

import http.client
import json
import plistlib
import stat
import struct
import tempfile
import threading
from pathlib import Path

from . import InstallerError, REPO_ROOT, native, net
from .adhoc import sign
from .apfs import read_volume
from .bootimg import AVBTOOL
from .catalog import ACTIVE_DEVICE
from .rootfs import Node, Rootfs
from .tools import run_tool


def _helper(tmp: Path) -> str:
    text = b"the sea " * 100
    (tmp / "in").write_bytes(b"bvx-" + struct.pack("<I", len(text)) + text + b"bvx$")
    native.run(["lzfse", str(tmp / "in"), str(tmp / "out")], "LZFSE")
    if (tmp / "out").read_bytes() != text:
        raise InstallerError("namitool decodes wrongly")
    size, whole = len(text).to_bytes(3, "little"), (len(text) + 6).to_bytes(3, "little")
    plain = b"ZBM\x09" + whole + size + text + b"\x06\0\0" + bytes(3)
    with native.Decoder() as decoder:                   # the system image uses both; an old helper knows only LZFSE
        if decoder("lzbitmap", plain, len(text)) != text:
            raise InstallerError("namitool decodes LZBITMAP wrongly")
    return str(native.namitool())


def _file_system(tmp: Path) -> str:
    tree = Rootfs(Node("", stat.S_IFDIR | 0o755))
    big = bytes(range(256)) * 5000
    tree.put("System/Library/größe.bin", big, 0o755)
    tree.put("etc/small", b"x")
    tree.symlink("private/etc", "link")
    tree.link("etc/small", "etc/second")
    tree.write_apfs(tmp / "test.img", "Test", 0.25)
    with native.Decoder() as decoder:
        back = Rootfs(read_volume(tmp / "test.img", decoder))
        if back.read("System/Library/größe.bin") != big or back.read("etc/second") != b"x" or back.get("link").target != b"private/etc":
            raise InstallerError("the APFS image does not read back")
    return "written and read back"


def _scripts(tmp: Path) -> str:
    adt = tmp / "adt"
    run_tool("tools/mkadt.py", [adt, "--device", ACTIVE_DEVICE.codename, "--highmem"])
    image = tmp / "avb.img"
    image.write_bytes(b"ANDROID!" + bytes(8192 - 8))
    run_tool(AVBTOOL, ["add_hash_footer", "--image", image, "--partition_size", 1 << 20, "--partition_name", "boot", "--salt", "00"])
    if image.stat().st_size != 1 << 20 or not adt.stat().st_size:
        raise InstallerError("the build scripts made nothing")
    return f"device tree of {adt.stat().st_size} bytes"


def _page(tmp: Path) -> str:
    from .server import create_server

    httpd, _state = create_server("127.0.0.1", 0, tmp / "inputs", tmp / "out dir", tmp / "work", pf27_dir=tmp / "none")
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        for path, want in (("/", b"NamiOS Installer"), ("/assets/app.js", b"use strict"), ("/assets/fish.svg", b"<svg"), ("/api/status", b"ipsw_main"),
                           ("/api/kexts", b"QcomSoC")):
            con = http.client.HTTPConnection("127.0.0.1", httpd.server_address[1], timeout=30)
            con.request("GET", path)
            r = con.getresponse()
            if r.status != 200 or want not in r.read():
                raise InstallerError(f"{path} does not work ({r.status})")
            con.close()
    finally:
        httpd.shutdown()
        httpd.server_close()
    return "served"


def _files(_tmp: Path) -> str:
    missing = [p for p in ("tools/dsc-relink.py", "tools/launchd-fips-noverify.py", "tools/ios27root/gen-launchd-plist.py", "tools/nami-core.exports",
                           "xnu/src/config/BSDKernel.exports", "kexts", "profiles", "CREDITS.md") if not (REPO_ROOT / p).exists()]
    if missing:
        raise InstallerError("missing: " + ", ".join(missing))
    net._context()
    plistlib.dumps({}), json.dumps({}), sign        # the modules only a full build uses are there
    from . import aea, ext4, extract, fat, kexts, sparse, twrp  # noqa: F401
    return "all here"


def run() -> bool:
    ok = True
    with tempfile.TemporaryDirectory(prefix="nami tëst ") as td:        # a path like those people have
        for name, check in (("files", _files), ("native helper", _helper), ("APFS", _file_system), ("build scripts", _scripts), ("page", _page)):
            tmp = Path(td) / name
            tmp.mkdir()
            try:
                print(f"ok    {name}: {check(tmp)}")
            except Exception as exc:
                ok = False
                print(f"FAIL  {name}: {type(exc).__name__}: {exc}")
    return ok
