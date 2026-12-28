"""Everything the installer fetches from the internet, and from where.

  - Apple's public key server, for the key of an IPSW's encrypted disk images (`aea.py`)
  - GitHub: the project's releases (`releases.py`)
  - Google: Android platform-tools, `adb` and `fastboot` (`platform_tools.py`)

No request carries anything about the user, the phone or the computer.
"""

from __future__ import annotations

import os
import ssl
import urllib.error
import urllib.request
from http.client import HTTPResponse
from pathlib import Path
from typing import Callable
from urllib.parse import urlsplit

from . import InstallerError

USER_AGENT = "NamiOS-Installer"
ProgressFn = Callable[[int, int], None]


def _context() -> ssl.SSLContext:
    try:
        import certifi                                  # packaged with the program: macOS has no default list
    except ImportError:
        return ssl.create_default_context()
    ctx = ssl.create_default_context()
    ctx.load_verify_locations(certifi.where())
    return ctx


def _host_ok(url: str, hosts: tuple[str, ...]) -> bool:
    parts = urlsplit(url)
    host = parts.hostname or ""
    return parts.scheme == "https" and any(host == h or host.endswith("." + h) for h in hosts)


class _SameHosts(urllib.request.HTTPRedirectHandler):
    def __init__(self, hosts: tuple[str, ...]) -> None:
        self.hosts = hosts

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not _host_ok(newurl, self.hosts):
            raise InstallerError(f"{urlsplit(req.full_url).hostname} sent the download to an unexpected address.")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def open_url(url: str, hosts: tuple[str, ...], timeout: float = 30, headers: dict[str, str] | None = None) -> HTTPResponse:
    """GET an https address on one of `hosts` (or below them), following redirects only among those."""
    if not _host_ok(url, hosts):
        raise InstallerError(f"Refusing to fetch from an unexpected address: {url}")
    opener = urllib.request.build_opener(urllib.request.HTTPSHandler(context=_context()), _SameHosts(hosts))
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT, **(headers or {})})
    try:
        return opener.open(req, timeout=timeout)
    except urllib.error.HTTPError as exc:
        raise InstallerError(f"{urlsplit(url).hostname} answered {exc.code} ({exc.reason}).") from exc
    except (urllib.error.URLError, OSError) as exc:
        reason = getattr(exc, "reason", exc)
        raise InstallerError(f"Cannot reach {urlsplit(url).hostname}: {reason}. Check the internet connection.") from exc


def download(url: str, dst: Path, hosts: tuple[str, ...], progress: ProgressFn | None = None) -> Path:
    """Fetch to `dst`, which appears only when the download is complete."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    part = dst.with_name(dst.name + ".part")
    try:
        with open_url(url, hosts) as r, open(part, "wb") as out:
            total, done = int(r.headers.get("Content-Length") or 0), 0
            while chunk := r.read(1 << 18):
                out.write(chunk)
                done += len(chunk)
                if progress:
                    progress(done, total)
        if total and done != total:
            raise InstallerError(f"The download of {dst.name} stopped early ({done} of {total} bytes). Try again.")
        os.replace(part, dst)
    except OSError as exc:
        raise InstallerError(f"The download of {dst.name} failed: {exc}") from exc
    finally:
        part.unlink(missing_ok=True)
    return dst
