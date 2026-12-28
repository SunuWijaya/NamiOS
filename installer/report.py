"""`ios27-installer report`: one file that explains how far a NamiOS boot got (SYS-36).

The logs come from wherever a failed boot left them:
  - the last blocks of the root partition, read through a recovery (TWRP) or a rooted Android: the boot shim's log, the
    kernel's console ring, the last 64 KB before a panic, and what the shim rescued from RAM (layout: shim/ufs.h and
    core/nami_blkdev.h);
  - a running NamiOS over SSH;
  - files the user already has (`--from`: a serial console, a netlog capture, a dump of those blocks).

The phone is only read. Nothing is sent anywhere. Private data never reaches the file: once iOS runs, only log lines of
known kernel subsystems are kept (kept_lines), and a redactor then goes over the whole report (Redactor).
"""

from __future__ import annotations

import getpass
import json
import re
import shutil
import socket
import struct
import subprocess
import time
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from . import REPO_ROOT, InstallerError, __version__, default_data_dir
from .catalog import ACTIVE_DEVICE, IOS_BUILD, IOS_VERSION, find_executable
from .device import DeviceStatus, RunnerFn, _default_runner, boot_twrp_ram, probe_device

LogFn = Callable[[str], None]

# ---- What a boot leaves at the end of the partition, in 4 KiB blocks from the end ----
BLOCK = 4096
RING_BYTES = 4 << 20
RING_BLOCKS = 1 + RING_BYTES // BLOCK       # header + ring
CRASH_BLOCKS = 17                           # header + 64 KiB, just below the ring
SHIM_BLOCKS = 64                            # the shim's log, just below the ring
RESCUE_BLOCKS = 64                          # header + RAM log, below the shim's log
TAIL_BLOCKS = RESCUE_BLOCKS + SHIM_BLOCKS + RING_BLOCKS
RING_MAGIC = (b"SWEETLOG", b"NAMILOG\0")
CRASH_MAGIC = (b"SWEETCR1", b"NAMICR1\0")
RESCUE_MAGIC = (b"SWEETRSC", b"NAMIRSC\0")

DEFAULT_PARTITIONS = ("userdata", "ios27")
SSH_HOST = "192.168.7.2"


@dataclass
class Log:
    kind: str           # "shim", "kernel", "panic" or "rescue"
    origin: str         # where it was found, for the reader
    text: str
    boot: str = ""      # logs with the same non-empty value are known to be of one boot


@dataclass
class Evidence:
    logs: list[Log] = field(default_factory=list)
    facts: dict[str, str] = field(default_factory=dict)     # shown under Versions
    sysctls: dict[str, str] = field(default_factory=dict)   # from a running NamiOS
    notes: list[str] = field(default_factory=list)          # what was read, what was not, and why
    secrets: set[str] = field(default_factory=set)          # exact values that must not appear in the report
    running: bool = False


# ---- Reading the blocks ----

def _text(raw: bytes) -> str:
    return raw.replace(b"\0", b"").decode("utf-8", errors="replace").replace("\r", "")


def parse_tail(data: bytes, origin: str) -> list[Log]:
    """The logs in the last blocks of a partition. `data` may be shorter than TAIL_BLOCKS; it must end at the partition's end."""
    logs: list[Log] = []
    ring_at = len(data) - RING_BLOCKS * BLOCK

    def section(blocks_below_ring: int) -> bytes:
        at = ring_at - blocks_below_ring * BLOCK
        return data[at:] if at >= 0 else b""

    raw = section(SHIM_BLOCKS)[: SHIM_BLOCKS * BLOCK]
    end = raw.find(b"\0")
    raw = raw if end < 0 else raw[:end]
    if b"NamiOS shim v" in raw[:200]:
        logs.append(Log("shim", f"{origin}: boot loader log", _text(raw)))

    raw = section(0)
    if raw[:8] in RING_MAGIC:
        _, size, total = struct.unpack_from("<IIQ", raw, 8)
        ring = raw[BLOCK : BLOCK + size]
        if size == RING_BYTES and len(ring) == size and total:
            text = ring[:total] if total <= size else ring[total % size :] + ring[: total % size]
            logs.append(Log("kernel", f"{origin}: kernel log", _text(text)))

    raw = section(CRASH_BLOCKS)
    if raw[:8] in CRASH_MAGIC:
        _, size, crc = struct.unpack_from("<III", raw, 8)
        text = raw[BLOCK : BLOCK + size]
        if size <= (CRASH_BLOCKS - 1) * BLOCK and zlib.crc32(text) == crc:
            logs.append(Log("panic", f"{origin}: last lines before a crash", _text(text)))

    raw = section(SHIM_BLOCKS + RESCUE_BLOCKS)
    if raw[:8] in RESCUE_MAGIC:
        _, size = struct.unpack_from("<QI", raw, 8)
        if 0 < size <= (RESCUE_BLOCKS - 1) * BLOCK:
            logs.append(Log("rescue", f"{origin}: kernel log rescued from RAM", _text(raw[BLOCK : BLOCK + size])))
    return logs


HOST_STAMP = re.compile(r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+ (?=\[)")    # tools/agent/netlog-rx.py
STAMP = re.compile(r"^\[\s*(\d+\.\d+)\] ?")
KERNEL_START = re.compile(r"^(?:\[\s*[\d.]+\] ?)?Darwin Kernel Version ", re.M)


def parse_text(text: str, origin: str) -> list[Log]:
    """The last boot in a text log: a serial console holds the shim's log and the kernel's, a netlog only the kernel's."""
    text = "\n".join(HOST_STAMP.sub("", ln) for ln in text.replace("\r", "").replace("\0", "").split("\n"))
    logs: list[Log] = []
    shim_at = text.rfind("NamiOS shim v")
    starts = [m.start() for m in KERNEL_START.finditer(text)]
    if shim_at >= 0:
        shim_at = text.rfind("\n", 0, shim_at) + 1
        kernel_at = next((s for s in starts if s > shim_at), None)
        logs.append(Log("shim", f"{origin}: boot loader log", text[shim_at:kernel_at], origin))
        if kernel_at is not None:
            logs.append(Log("kernel", f"{origin}: kernel log", text[kernel_at:], origin))
    elif starts:
        logs.append(Log("kernel", f"{origin}: kernel log", text[starts[-1] :]))
    elif re.search(r"^\[\s*\d+\.\d+\] (?:NAMI|SWEET) ", text, re.M):
        logs.append(Log("kernel", f"{origin}: kernel log, start missing", text))
    return logs


def collect_files(paths: list[Path], ev: Evidence) -> None:
    files: list[Path] = []
    for p in paths:
        if p.is_dir():
            files += sorted(f for f in p.iterdir() if f.is_file())
        elif p.is_file():
            files.append(p)
        else:
            raise InstallerError(f"No such file or folder: {p}")
    for f in files:
        with f.open("rb") as fh:
            fh.seek(max(0, f.stat().st_size - 64 * 1024 * 1024))    # the end of a partition image or a long capture
            data = fh.read()
        logs = parse_tail(data, f.name) or parse_text(data.decode("utf-8", errors="replace"), f.name)
        ev.notes.append(f"{f.name}: " + (f"{len(logs)} log(s)" if logs else "no NamiOS log in it"))
        ev.logs += logs


# ---- Reading a phone ----

def _out(r: subprocess.CompletedProcess[bytes]) -> str:
    return (r.stdout or b"").decode("utf-8", errors="replace").replace("\r", "").replace("\0", " ").strip()


def collect_adb(st: DeviceStatus, partitions: tuple[str, ...], ev: Evidence, runner: RunnerFn) -> None:
    """Recovery (adb is root) or a rooted Android (su). Only reads."""
    adb = [st.adb_path or "adb", *(["-s", st.serial] if st.serial else [])]
    for label, cmd in (
        ("Phone codename", "getprop ro.product.device"),
        ("Phone model", "getprop ro.product.model"),
        ("Chip", "getprop ro.board.platform"),
        ("Boot loader", "getprop ro.bootloader"),
        ("Hardware description", "cat /proc/device-tree/model"),
        ("Hardware compatible", "cat /proc/device-tree/compatible"),
    ):
        if value := _out(runner([*adb, "shell", cmd + " 2>/dev/null"], 15)):
            ev.facts[label] = value.splitlines()[0]

    def shell(script: str, timeout: int) -> subprocess.CompletedProcess[bytes]:
        if st.mode == "android":
            script = f"su -c '{script}'"
        return runner([*adb, "exec-out", script], timeout)

    for name in partitions:
        size = _out(shell(f"blockdev --getsize64 /dev/block/by-name/{name} 2>/dev/null", 15))
        if not size.isdigit():
            ev.notes.append(f"partition {name}: not there, or not readable")
            continue
        r = shell(f"dd if=/dev/block/by-name/{name} bs={BLOCK} skip={int(size) // BLOCK - TAIL_BLOCKS} "
                  f"count={TAIL_BLOCKS} 2>/dev/null", 120)
        data = r.stdout or b""
        if len(data) != TAIL_BLOCKS * BLOCK:
            ev.notes.append(f"partition {name}: read {len(data)} of {TAIL_BLOCKS * BLOCK} bytes")
            continue
        logs = parse_tail(data, name)
        ev.notes.append(f"partition {name}: " + (f"{len(logs)} log(s)" if logs else "no NamiOS log at its end"))
        ev.logs += logs


FASTBOOT_VARS = {
    "product": "Phone codename", "variant": "Phone variant", "hw-revision": "Hardware revision",
    "version-bootloader": "Boot loader", "unlocked": "Boot loader unlocked", "current-slot": "Boot slot",
    "slot-retry-count:a": "Slot a tries left", "slot-retry-count:b": "Slot b tries left",
}


def collect_fastboot(st: DeviceStatus, ev: Evidence, runner: RunnerFn) -> None:
    r = runner([st.fastboot_path or "fastboot", *(["-s", st.serial] if st.serial else []), "getvar", "all"], 20)
    for line in _out(subprocess.CompletedProcess([], 0, (r.stderr or b"") + b"\n" + (r.stdout or b""))).splitlines():
        line = line.removeprefix("(bootloader)").strip()
        for var, label in FASTBOOT_VARS.items():        # an allow-list: `getvar all` also has the serial number and more
            if line.startswith(var + ":") and (value := line[len(var) + 1 :].strip()):
                ev.facts[label] = value


SYSCTLS = (
    "kern.osversion", "kern.version", "kern.uuid", "nami.board.codename", "nami.board.model", "nami.board.soc",
    "nami.board.source", "nami.board.missing", "nami.board.fdt_model", "nami.board.fdt_counts", "nami.board.fdt_diff",
    "nami.board.kexts", "nami.board.ios_profile", "nami.storage.info", "nami.debug.shimlog",
)


def collect_ssh(host: str, key: Path | None, ev: Evidence, runner: RunnerFn) -> bool:
    ssh = shutil.which("ssh")
    if not ssh:
        ev.notes.append("ssh is not installed, so a running NamiOS could not be asked")
        return False
    base = [ssh, "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR", *(["-i", str(key)] if key else []), f"root@{host}"]
    script = "PATH=/var/local/bin:$PATH; " + " ".join(f"echo '@@ {n}'; namictl get {n};" for n in SYSCTLS)
    try:
        r = runner([*base, script], 30)
    except subprocess.TimeoutExpired:
        r = subprocess.CompletedProcess(base, 255, b"", b"timed out")
    for part in _out(r).split("@@ ")[1:]:
        name, _, value = part.partition("\n")
        value = value.strip().removeprefix(name.strip()).lstrip(":= ")
        if value:
            ev.sysctls[name.strip()] = value
    if "kern.version" not in ev.sysctls:
        ev.sysctls.clear()
        return False
    ev.running = True
    ev.notes.append("NamiOS is running and answered over SSH")
    if shim := ev.sysctls.pop("nami.debug.shimlog", ""):
        ev.logs.append(Log("shim", "running NamiOS: boot loader log", shim, "running"))
    info = dict(kv.split("=", 1) for kv in ev.sysctls.get("nami.storage.info", "").split() if "=" in kv)
    if info.get("nblocks", "").isdigit() and info.get("bs", "").isdigit():
        skip = int(info["nblocks"]) * int(info["bs"]) // BLOCK - RING_BLOCKS
        r = runner([*base, f"PATH=/var/local/bin:$PATH; dd if=/dev/rufsroot0 bs={BLOCK} skip={skip} "
                           f"count={RING_BLOCKS} 2>/dev/null"], 120)
        for lg in parse_tail(r.stdout or b"", "running NamiOS"):
            if lg.kind == "kernel":
                lg.boot = "running"
                ev.logs.append(lg)
    if not any(lg.kind == "kernel" for lg in ev.logs):
        ev.notes.append("the running kernel's log could not be read from storage")
    return True


# ---- Private data ----

SYSTEM_PROCS = frozenset(
    "kernel_task launchd backboardd SpringBoard CommCenter wifid bluetoothd locationd powerd mediaserverd configd "
    "runningboardd logd notifyd cfprefsd lockdownd watchdogd thermalmonitord namifpcd biometrickitd usermanagerd keybagd "
    "seputil mobile_obliterator MSUEarlyBootTask apfs_boot_util".split()
)

# Kernel subsystems whose lines say nothing about the user. Everything else is dropped once launchd runs: apps, network
# traffic, Wi-Fi, Bluetooth, the modem's messages, location, NFC, touches.
SAFE_TAGS = re.compile(
    r"(?:NAMI (?:BOARD|IOS|KEXT|STARTUP|BLKDEV|SEC|CRYPTO|FDT|SHIM|WDT|MTL|LOG)"
    r"|(?:NAMI|SWEET) (?:CPU|CPUFREQ|SHIM|UFS[A-Z ]*|LOG|LASTLOG|STALL|PANIC|EARLY PANIC|WDT|RPMH|USB|GPU|FB|MDP|SCANOUT|VIRQ|"
    r"THERMAL|BL|CHG\d*|BATTERY|POWER|SYSSLEEP|IDLE|ADSP|MPSS|SSR|APFS|DT|TZ|LLCC|VMMU|VENUS|CAM|ICP|TORCH|HAPTIC|AMP|"
    r"AUDIO|AMFI|CMD)"
    r"|SWEET|adsp|apfs-rw|apfs|BSD root|load_init_program|exec launchd|libignition|dyld\[1\]|Darwin Kernel Version)\b"
)
# Never, not even before iOS runs.
UNSAFE_TAGS = re.compile(
    r"(?:NAMI|SWEET) (?:FRAME|ARP|QMUX|WIFI|LOC|IMS|BTRM|EFS|SMS|KFPCD|AKS|ACM|TOUCH|HID|NFC FRAME)\b"
    r"|apple80211|net:.*\bssid\b|AID |boot-args", re.I)
PROC_LINE = re.compile(r"(?:EXIT|SMP|EXITMEM) ([^\[]+)\[\d+\]")
PANIC_START = re.compile(r"panic\(cpu|(?:NAMI|SWEET)(?: EARLY)? PANIC\b|WDT BARK on cpu")
PANIC_LINE = re.compile(
    r"\s*(?:x\d+:|fp:|pc:|lr:|0x[0-9a-f]+|Debugger|Memory ID|OS (?:release|version)|Kernel |KernelCache|iBoot|secure boot|"
    r"Paniclog|mach_absolute|Epoch|\s*Sec |Boot |Sleep|Wake|Calendar|Zone info|Zone|Foreign|Native|Readonly|Metadata|"
    r"Bitmaps|Extra|TPIDRx|CORE \d|Panicked|last |loaded kexts|Compressor|Backtrace|esr|Fault|"
    r"(?:NAMI|SWEET) STALL)", re.I)


# The first sign of iOS in the log. Before it, only the kernel can have written there.
IOS_START = re.compile(r"load_init_program: attempting|exec launchd|libignition: |com\.apple\.|dyld\[\d|Allowing spawn of|(?:EXIT|SMP) ")


def _body(line: str) -> str:
    return STAMP.sub("", line)


def kept_lines(lines: list[str]) -> list[str]:
    """The lines of a kernel log that may go into the report."""
    kept: list[str] = []
    # A log without its start may begin in the middle of iOS: then only known lines are kept from the first one on.
    ios_runs = not any(KERNEL_START.match(ln) for ln in lines[:20])
    panic_left = 0
    for line in lines:
        body = _body(line)
        ios_runs = ios_runs or IOS_START.match(body) is not None
        if PANIC_START.match(body):
            panic_left = 120
        in_panic = panic_left > 0 and PANIC_LINE.match(body) is not None
        panic_left -= 1
        proc = PROC_LINE.match(body)
        if not body.strip() or (UNSAFE_TAGS.match(body) and not in_panic):
            continue
        if proc:
            keep = proc.group(1) in SYSTEM_PROCS
        else:
            keep = not ios_runs or in_panic or SAFE_TAGS.match(body) or PANIC_START.match(body)
        if keep:
            kept.append(re.sub(r"(pid \d+: )(\S.*)", lambda m: m.group(1) + (
                m.group(2) if m.group(2).split(":")[0].strip() in SYSTEM_PROCS else "[app]"), line) if in_panic else line)
    return kept


class Redactor:
    """Replaces private values anywhere in the report. The last step before the file is written."""

    PATTERNS: tuple[tuple[re.Pattern[str], str], ...] = tuple((re.compile(p, re.I), r) for p, r in (
        (r"androidboot\.([\w.]+)=\S+", r"androidboot.\1=[removed]"),
        (r"\b((?:serial(?:[ _-]?(?:no|number))?|imei\d?|meid|imsi|iccid|msisdn|e?ssid|bssid|psk|pass(?:word|phrase|code)?|"
         r"token|hostname|device ?name|udid|ecid|latitude|longitude|phone(?: ?number)?)\s*[=:]\s*)"
         r"(?!\d\b)(?:\"[^\"]*\"|'[^']*'|\S+)", r"\1[removed]"),
        (r"\b(?:[0-9a-f]{2}[:-]){5}[0-9a-f]{2}\b", "[mac]"),
        (r"\b((?:mac|bd_?addr|bssid)\W{0,3})[0-9a-f]{12}\b", r"\1[mac]"),
        (r"(?<![\w:.])(?:[0-9a-f]{1,4}:){4,7}[0-9a-f]{1,4}(?![\w:])", "[ip]"),
        (r"(?<![\w:.])(?:[0-9a-f]{1,4}:){1,6}(?::[0-9a-f]{1,4}){1,6}(?![\w:])", "[ip]"),
        (r"(?<![\w.])(?:\d{1,3}\.){3}\d{1,3}(?![\w.]*\w)", "[ip]"),
        (r"[\w.+-]+@[\w-]+(?:\.[\w-]+)*\.[a-z]{2,}\b", "[email]"),
        (r"(?<!\w)\+\d{8,15}\b", "[number]"),
        (r"(?<![\w.])\d{14,20}(?!\w)", "[number]"),
        (r"(?<![\w.])-?\d{1,3}\.\d{4,}\s*,\s*-?\d{1,3}\.\d{4,}", "[position]"),
        (r"(?:\b[0-9a-f]{2}\b[ ,]){8,}[0-9a-f]{0,2}", "[bytes] "),
        (r"(/home/|/Users/|[a-z]:\\Users\\)[^/\\\s]+", r"\1[user]"),
        (r"(; )[^\s:;]+(:xnu-)", r"\1[builder]\2"),
    ))
    UUID = re.compile(r"\b[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\b", re.I)
    KERNEL_UUID = re.compile(r"kernel(?:cache)? uuid|LASTLOG: ufs crash|LOG: previous boot's log|kern\.uuid", re.I)

    def __init__(self, secrets: set[str] = frozenset()):
        found = sorted((re.escape(s) for s in secrets if len(s) >= 3), key=len, reverse=True)
        self.secrets = re.compile(r"(?<![A-Za-z0-9])(?:" + "|".join(found) + r")(?![A-Za-z0-9])", re.I) if found else None

    def line(self, s: str) -> str:
        if self.secrets:
            s = self.secrets.sub("[removed]", s)
        if not self.KERNEL_UUID.search(s):
            s = self.UUID.sub("[uuid]", s)
        for pattern, repl in self.PATTERNS:
            s = pattern.sub(repl, s)
        return s

    def __call__(self, text: str) -> str:
        return "\n".join(self.line(ln) for ln in text.split("\n"))


def host_secrets() -> set[str]:
    out = {socket.gethostname()}
    try:
        out.add(getpass.getuser())
    except (KeyError, OSError):
        pass
    return out - {"root", "localhost", "user"}


# ---- What the logs say ----

SHIM_STAGES = (
    ("The phone's boot loader started the NamiOS boot shim", re.compile(r"NamiOS shim v")),
    ("The shim read the phone's hardware description", re.compile(r"fdt: model=")),
    ("The shim unpacked the kernel", re.compile(r"loader: boot_args ")),
    ("The shim started the kernel", re.compile(r"loader: jump |--- saved \(jumping to xnu\)")),
)
KERNEL_STAGES = (
    ("The kernel runs", re.compile(r"Darwin Kernel Version ")),
    ("The kernel knows which phone this is", re.compile(r"NAMI BOARD: \S+ \(")),
    ("Driver matching started", re.compile(r"(?:NAMI|SWEET): starting device-tree platform expert")),
    ("All processor cores run", re.compile(r"(?:NAMI|SWEET) CPU: \d+ CPU\(s\) running")),
    ("The platform driver is ready", re.compile(r"(?:NAMI|SWEET): platform expert registered")),
    ("Hardware drivers are starting", re.compile(r"NAMI STARTUP: running ")),
    ("All hardware drivers were started", re.compile(r"NAMI STARTUP: done")),
    ("The iOS storage volume was found", re.compile(r"BSD root: |apfs-rw: root_device mounted")),
    ("iOS started its first process", re.compile(r"load_init_program: attempting to load /sbin/launchd|exec launchd")),
    ("iOS opened the screen", re.compile(r"(?:NAMI|SWEET) FB: backboardd sel|SMP backboardd\[")),
    ("iOS draws to the screen", re.compile(r"(?:NAMI|SWEET) SCANOUT: 5s: frames [1-9]")),
)
SHIM_TIMES = re.compile(r"(?:NAMI|SWEET) SHIM: entered at (\d+) ms, started XNU at (\d+) ms")
TROUBLE = re.compile(
    r"\b(?:absent|missing|not found|not in FDT|no such|fail(?:ed|ure)|refused|rejected|timed? ?out|cannot|can't|unsupported|"
    r"not started|unavailable|unknown chip|error)\b", re.I)


@dataclass
class Boot:
    """The most recent boot, put together from the logs that belong to it."""
    shim: Log | None = None
    kernel: Log | None = None
    lines: list[str] = field(default_factory=list)      # the kernel's, with the last lines before a crash added
    stages: list[tuple[str, bool, str]] = field(default_factory=list)
    earlier: Log | None = None                          # a kernel log of some boot before this one
    from_previous: bool = False                         # the kernel log is that of the attempt just before the shim's
    panic: list[str] = field(default_factory=list)
    drivers_started: list[str] = field(default_factory=list)
    verdict: str = ""
    advice: list[str] = field(default_factory=list)


def _shim_times(shim: Log) -> tuple[float, float] | None:
    """In the kernel's milliseconds: it always counts 19200 ticks for one (core/nami_shimlog.c)."""
    enter = re.search(r"NamiOS shim v\S+ .*entered at (\d+) ms", shim.text)
    jump = re.search(r"loader: jump \S+ at (\d+) ms|--- saved \(jumping to xnu\) at (\d+) ms", shim.text)
    if not enter or not jump:
        return None
    freq = re.search(r"\bcntfrq (\d+)", shim.text)
    scale = int(freq.group(1)) / 19_200_000 if freq and int(freq.group(1)) else 1.0
    return int(enter.group(1)) * scale, int(jump.group(1) or jump.group(2)) * scale


def same_boot(shim: Log, kernel: Log) -> bool:
    """The kernel repeats when the shim was entered and left, counted from the phone's reset.

    shim_main records ticks_enter before scanning the uncached FDT for pl011/psci (~300 ms on a large DTB) and then
    prints `entered at`; loader_boot prints `loader: jump` right before saving the log and recording t_jump.
    """
    if shim.boot and shim.boot == kernel.boot:
        return True
    said, ours = SHIM_TIMES.search(kernel.text), _shim_times(shim)
    if not (said and ours):
        return False
    return -5 <= ours[0] - int(said.group(1)) <= 500 and -5 <= int(said.group(2)) - ours[1] <= 150


def join_crash(ring: list[str], crash: list[str]) -> list[str] | None:
    """The log on storage is up to a second or ten old; the crash record continues it. None: they are different boots."""
    where = {ln: i for i, ln in enumerate(crash) if STAMP.match(ln)}
    for i in range(len(ring) - 1, max(-1, len(ring) - 4000), -1):
        if ring[i] in where:
            return ring[: i + 1] + crash[where[ring[i]] + 1 :]
    return None


def assemble(ev: Evidence) -> Boot:
    b = Boot(shim=next((lg for lg in ev.logs if lg.kind == "shim"), None))
    kernels = [lg for lg in ev.logs if lg.kind == "kernel"]
    crashes = [lg for lg in ev.logs if lg.kind == "panic"]
    b.kernel = next((lg for lg in kernels + crashes if b.shim is None or same_boot(b.shim, lg)), None)
    if b.kernel is None:
        # Before it starts a kernel, the shim copies what the last one left in RAM: the attempt before the shim's own log.
        rescue = next((lg for lg in ev.logs if lg.kind == "rescue"), None)
        if rescue and (b.shim is None or "ramlog: rescued" in b.shim.text):
            b.kernel, b.from_previous = rescue, b.shim is not None
    if b.kernel is None:
        b.earlier = next(iter(kernels + crashes), None)
    else:
        b.lines = b.kernel.text.split("\n")
        for lg in crashes:
            if lg is not b.kernel and (joined := join_crash(b.lines, lg.text.split("\n"))):
                b.lines = joined
    analyse(b, ev)
    return b


def analyse(b: Boot, ev: Evidence) -> None:
    shim_text = b.shim.text if b.shim else ""
    for name, rx in SHIM_STAGES:
        b.stages.append((name, bool(rx.search(shim_text)) or b.kernel is not None, ""))
    for name, rx in KERNEL_STAGES:
        hit = next((ln for ln in b.lines if rx.search(ln) and not ln.startswith("Kernel version")), None)
        stamp = STAMP.match(hit) if hit else None
        b.stages.append((name, hit is not None, f"{stamp.group(1)} s" if stamp else ""))
    last = max((i for i, s in enumerate(b.stages) if s[1]), default=-1)
    b.stages = [(n, i <= last, t) for i, (n, _, t) in enumerate(b.stages)]     # a wrapped ring has lost its first lines

    bodies = [_body(ln) for ln in b.lines]
    b.drivers_started = [m.group(1) for s in bodies if (m := re.match(r"NAMI STARTUP: \[\d+\] (\S+)", s))]
    at = max((i for i, s in enumerate(bodies) if PANIC_START.match(s)), default=-1)
    if at >= 0:
        first = at
        while first > 0 and at - first < 200 and any(PANIC_START.match(s) for s in bodies[max(0, first - 60) : first]):
            first = next(i for i in range(max(0, first - 60), first) if PANIC_START.match(bodies[i]))
        b.panic = kept_lines(b.lines[first : first + 90])

    reached = b.stages[last][0] if last >= 0 else ""
    left = re.search(r"^loader: (no |bad |ramdisk |xnu )(.*)$", shim_text, re.M)
    photo = "Take a photo of the phone's screen when it stops, and attach it to the issue."
    if last < 0:
        b.verdict = "No log of a NamiOS boot was found."
        b.advice = [
            "The boot loader never started NamiOS, or the shim could not use this phone's storage to save its log.", photo,
            "Build the first-probe shim (docs/porting-to-your-device.md, step 5), which shows its log on the screen.",
        ]
    elif ev.running:
        b.verdict = "NamiOS is running. It got as far as: " + reached + "."
    elif b.panic:
        b.verdict = "The kernel crashed. Before that: " + reached + "."
        if "were started" not in reached and "drivers are starting" in reached and b.drivers_started:
            b.verdict = f"The kernel crashed while starting the driver '{b.drivers_started[-1]}'."
    elif "*** EXCEPTION" in shim_text:
        b.verdict = "The boot shim itself crashed, before the kernel."
    elif b.kernel is None and left:
        b.verdict = "The boot shim did not start the kernel: " + left.group(1) + left.group(2) + "."
        b.advice = ["The boot image has no usable kernel in it: build it again, and boot the new file."]
    elif b.kernel is None and not b.stages[3][1]:
        b.verdict = "The boot shim stopped before it started the kernel. Last step: " + reached + "."
        b.advice = [photo]
    elif b.kernel is None:
        b.verdict = "The shim started the kernel, but this boot's kernel log never reached the phone's storage."
        b.advice = [
            "The kernel stopped before its storage driver ran, or that driver does not work on this phone yet.",
            "Boot the same image twice in a row and let it fail both times, without starting a recovery in between, then run "
            "this command again: the second start may save the first one's log from RAM. A kernel that stops in its very "
            "first moments leaves nothing there either.", photo,
        ]
    elif "drivers are starting" in reached and b.drivers_started:
        b.verdict = f"The log ends while the driver '{b.drivers_started[-1]}' was starting."
    elif reached == "All hardware drivers were started":
        b.verdict = "The hardware drivers were started, but the kernel did not find the iOS storage volume."
        b.advice = ["Either the storage driver does not work on this phone yet, or NamiOS is not on the partition the boot "
                    "image asks for (`ufsroot=`)."]
    elif any(re.match(r"(?:NAMI|SWEET) CMD: rebooting", s) for s in bodies[-40:]):
        b.verdict = "The phone was told to restart. It had got as far as: " + reached + "."
    elif b.stages[-1][1]:
        b.verdict = "This boot worked: iOS draws to the screen. The log ends without a crash message."
        b.advice = ["If something went wrong later, say what you were doing and what the screen showed."]
    else:
        b.verdict = "The log ends without a crash message. Last step reached: " + reached + "."
        b.advice = ["That means a hang, a reset by the watchdog or the phone's firmware, or that it was switched off.", photo]


# ---- The report ----

def _git_version() -> str:
    try:
        r = subprocess.run(["git", "-C", str(REPO_ROOT), "describe", "--always", "--dirty", "--exclude", "*"],
                           capture_output=True, text=True, timeout=10)
        return r.stdout.strip() if r.returncode == 0 else ""
    except (OSError, subprocess.TimeoutExpired):
        return ""


def _fence(lines: list[str]) -> list[str]:
    return ["```text", *(ln.replace("```", "'''") for ln in lines), "```", ""]


def _first(lines: list[str], pattern: str) -> str:
    rx = re.compile(pattern)
    return next((m.group(1) for ln in lines if (m := rx.search(ln))), "")


def render(ev: Evidence, b: Boot, screen: str = "", device_codename: str | None = None) -> str:
    bodies = [_body(ln) for ln in b.lines]
    kept = kept_lines(b.lines)
    out = ["# NamiOS boot report", "", f"**{b.verdict}**", ""]
    out += [f"- {a}" for a in b.advice] + ([""] if b.advice else [])
    if screen:
        out += ["What the screen showed, in the user's words:", "", *(f"> {ln}" for ln in screen.splitlines()), ""]

    out += ["## How far it got", "", "| Step | Reached | Time since reset |", "|---|---|---|"]
    out += [f"| {n} | {'yes' if ok else '**no**'} | {t} |" for n, ok, t in b.stages] + [""]
    if b.panic:
        out += ["## Crash message", "", *_fence(b.panic)]

    out += ["## Hardware match", ""]
    board = next((s for s in bodies if re.match(r"NAMI BOARD: \S+ \(", s)), "")
    match = [s for s in bodies if s.startswith("NAMI BOARD:")]
    match += [f"{k}: {v}" for k, v in ev.sysctls.items() if k.startswith("nami.board.") and k != "nami.board.kexts"]
    if shim := (b.shim.text if b.shim else ""):
        match += re.findall(r"^(?:fdt: (?:model|mdp|cont_splash|simple-fb|invalid).*|display: .*|ufs: (?:absent|host not|"
                            r"userdata).*|\w+: absent in FDT.*)$", shim, re.M)
    out += _fence(match) if match else ["No log says which hardware was found.", ""]
    if board and "source=adt" not in board:
        out += ["The kernel did not use the device pack's own data for this board.", ""]

    out += ["## Drivers", ""]
    kexts = [s for s in bodies if re.match(r"NAMI KEXT: (?:loaded|rejected|manifest|WARNING)", s)]
    if not kexts and ev.sysctls.get("nami.board.kexts"):
        kexts = [ev.sysctls["nami.board.kexts"]]
    out += _fence([re.sub(r" text=\S+ ro=\S+ rw=\S+?(?=\))", "", k) for k in kexts]) if kexts else [
        "No driver bundle is mentioned in the log.", ""]
    if b.drivers_started:
        done = any(s.startswith("NAMI STARTUP: done") for s in bodies)
        out += [f"Started in this order{'' if done else ' (the last one did not finish)'}: " + ", ".join(b.drivers_started), ""]
    boot_end = next((i for i, ln in enumerate(kept) if IOS_START.match(_body(ln))), len(kept))
    trouble = [ln for ln in kept[:boot_end] if TROUBLE.search(ln)]
    if trouble:
        out += ["Lines before iOS started that mention something missing or failing (some are normal):", "", *_fence(trouble[:60])]

    out += ["## Versions", ""]
    versions = {
        "Report tool": f"{__version__} {_git_version()}".strip(),
        "Device pack in use": device_codename or ACTIVE_DEVICE.codename,
        "iOS this tool builds": f"{IOS_VERSION} ({IOS_BUILD})",
        "iOS build of the image": _first(bodies, r"^NAMI IOS: image for iOS build (\S+?),"),
        "iOS build running": ev.sysctls.get("kern.osversion", ""),
        "Kernel": _first(bodies, r"^(Darwin Kernel Version .*)") or ev.sysctls.get("kern.version", ""),
        "Kernel UUID": _first(bodies, r"^NAMI IOS: image .*kernel uuid (\S+)") or ev.sysctls.get("kern.uuid", ""),
        "Boot shim": _first(shim.split("\n"), r"(NamiOS shim v\S+ \(\S+\))") if shim else "",
        **ev.facts,
    }
    out += [f"- {k}: {v}" for k, v in versions.items() if v] + [""]

    out += ["## Where this came from", "", *(f"- {n}" for n in ev.notes)]
    if b.kernel:
        out.append(f"- Kernel log used: {b.kernel.origin}. {len([s for s in b.lines if s.strip()]) - len(kept)} lines were left "
                   "out because they are not known to be free of private data.")
    if b.from_previous:
        out.append("- That kernel log is from the attempt before the last one: the last one's never reached the storage.")
    if b.earlier:
        out.append(f"- {b.earlier.origin}: from an earlier boot, so it was not used.")
    out.append("")

    if shim:
        out += ["## Boot shim log", "", *_fence(shim.strip().split("\n")[:400])]
    if kept:
        out += ["## Kernel log", ""]
        head, tail = kept[: max(boot_end + 1, 0)][:700], kept[boot_end + 1 :][-200:]
        out += _fence(head)
        if tail:
            out += ["The last lines after iOS started:", "", *_fence(tail)]
    return "\n".join(out).rstrip() + "\n"


def make_report(
    *,
    from_paths: list[Path] | None = None,
    recovery: Path | None = None,
    partitions: tuple[str, ...] = DEFAULT_PARTITIONS,
    host: str = SSH_HOST,
    ssh_key: Path | None = None,
    screen: str = "",
    out: Path | None = None,
    log: LogFn = print,
    runner: RunnerFn = _default_runner,
    wait_s: int = 90,
    device: str | None = None,
) -> dict[str, Any]:
    target_code = device or ACTIVE_DEVICE.codename
    ev = Evidence(secrets=host_secrets())
    if from_paths:
        collect_files(from_paths, ev)
    else:
        st = probe_device(runner=runner, expected_device=target_code)
        if st.serial:
            ev.secrets.add(st.serial)
        if st.mode == "fastboot":
            log("The phone is in fastboot mode.")
            collect_fastboot(st, ev, runner)
            if recovery is None:
                raise InstallerError(
                    "The phone is in fastboot mode, where its logs cannot be read. Start a recovery (it runs from memory, nothing "
                    "is installed) by adding: --recovery twrp.img   or start your recovery yourself and run this again.")
            boot_twrp_ram(recovery, log=log, runner=runner, expected_device=st.product or target_code)
            deadline = time.monotonic() + wait_s
            while (st := probe_device(runner=runner, expected_device=target_code)).mode != "twrp":
                if time.monotonic() > deadline:
                    raise InstallerError(f"The recovery did not appear over USB within {wait_s} s.")
                time.sleep(2)
        if st.mode in ("twrp", "android"):
            log("Reading the end of the phone's storage (nothing is written)...")
            collect_adb(st, partitions, ev, runner)
        elif not collect_ssh(host, ssh_key, ev, runner):
            raise InstallerError(
                "No phone answered. Start it in fastboot mode or in a recovery such as TWRP, connect it over USB and run this "
                "again. If you already have a log (a serial console, for example), use: --from FILE")
        if not ev.logs and st.mode == "android":
            ev.notes.append("Android was running: without root its storage cannot be read, use a recovery instead")

    b = assemble(ev)
    text = Redactor(ev.secrets)(render(ev, b, screen, device_codename=target_code))
    out = out or default_data_dir() / "reports" / time.strftime(f"namios-report-{target_code}-%Y%m%d-%H%M%S.md")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(text, encoding="utf-8")
    return {
        "report": str(out),
        "verdict": b.verdict,
        "advice": b.advice,
        "reached": [n for n, ok, _ in b.stages if ok],
        "crashed": bool(b.panic),
        "running": ev.running,
        "notes": ev.notes,
    }
