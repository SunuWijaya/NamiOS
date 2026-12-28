"""Ask a phone that runs NamiOS, over its USB cable, which kernel and kexts it runs.

The phone is 192.168.7.2 on its USB network. One question, one UDP datagram, to a port that does nothing else:

    nami-query 1 kexts <nonce>

The answer is text, in one or more datagrams, all starting with a line that repeats the nonce:

    NAMI/1 kexts <nonce> <part>/<parts>
    kernel uuid=<UUID> version=27.3 abi=1 crc=0x1234abcd device=redfin
    kext name=QcomSoC version=1.0.0 abi=1 flags=0x0 state=loaded code=0x1234abcd

`crc` is the checksum of the linked kexts' manifest and `code` the CRC-32 of all of a kext as it came: they tell the
installer which boot image this is. Values have no spaces; unknown lines and keys are skipped. The phone side is task SYS-54; a NamiOS without it
has the port closed.
"""

from __future__ import annotations

import re
import secrets
import socket
import time
from dataclasses import dataclass, field
from typing import Any

HOST, PORT = "192.168.7.2", 5142
MAX_PARTS = 32


@dataclass
class PhoneSystem:
    """state: "none" (no USB network), "silent" (no answer), "old" (NamiOS that cannot tell), "ok"."""

    state: str
    kernel: dict[str, str] = field(default_factory=dict)
    kexts: list[dict[str, str]] = field(default_factory=list)

    @property
    def crc(self) -> int | None:
        try:
            return int(self.kernel["crc"], 16)
        except (KeyError, ValueError):
            return None

    @property
    def codes(self) -> dict[str, int]:
        return {k["name"]: int(k["code"], 16) for k in self.kexts if re.fullmatch(r"0x[0-9a-fA-F]{1,8}", k.get("code", ""))}

    def to_dict(self) -> dict[str, Any]:
        return {"state": self.state, "kernel": self.kernel, "kexts": self.kexts}


def ask(host: str = HOST, port: int = PORT, timeout: float = 1.5, network: str = "192.168.7.") -> PhoneSystem:
    """What runs on the phone. Sends nothing unless this computer is on the phone's own USB network."""
    nonce = secrets.token_hex(4)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.connect((host, port))                     # picks the way there; sends nothing yet
            if not s.getsockname()[0].startswith(network):
                return PhoneSystem("none")
            parts: dict[int, list[str]] = {}
            count = 0
            end = time.monotonic() + timeout
            for wait in (timeout / 3, timeout * 2 / 3):     # a datagram may get lost: ask twice
                s.send(f"nami-query 1 kexts {nonce}\n".encode())
                until = min(end, time.monotonic() + wait)
                while (left := until - time.monotonic()) > 0:
                    s.settimeout(left)
                    try:
                        text = s.recv(65535).decode("utf-8", "replace")
                    except TimeoutError:
                        break
                    head, *lines = text.splitlines() or [""]
                    m = re.fullmatch(rf"NAMI/1 kexts {nonce} (\d+)/(\d+)", head.strip())
                    if not m or not 1 <= int(m[1]) <= int(m[2]) <= MAX_PARTS:
                        continue
                    parts[int(m[1])], count = lines, int(m[2])
                    if len(parts) == count:
                        return _read([ln for i in sorted(parts) for ln in parts[i]])
        except ConnectionRefusedError:                  # it is there, and nothing listens on the port
            return PhoneSystem("old")
        except OSError:                                 # no way to that address
            return PhoneSystem("none")
    return PhoneSystem("silent")


def _read(lines: list[str]) -> PhoneSystem:
    out = PhoneSystem("ok")
    for line in lines[:1000]:
        word, _, rest = line.partition(" ")
        values = {k: v for k, eq, v in (p.partition("=") for p in rest.split()) if eq}
        if word == "kernel":
            out.kernel = values
        elif word == "kext" and values.get("name"):
            out.kexts.append(values)
    return out
