"""Start of the packaged program: its window without arguments, the command line with them."""

import os
import sys


def _console() -> None:
    """A Windows program without a console of its own: use the one it was started from, for the command line."""
    if sys.platform != "win32" or sys.stdout is not None:
        return
    import ctypes

    out = os.devnull
    if len(sys.argv) > 1 and ctypes.windll.kernel32.AttachConsole(-1):      # type: ignore[attr-defined]
        out = "CONOUT$"
    sys.stdout = sys.stderr = open(out, "w", encoding="utf-8", errors="replace", buffering=1)


def _complain(text: str) -> None:
    print(text, file=sys.stderr)
    if sys.platform == "win32" and len(sys.argv) == 1:
        import ctypes

        ctypes.windll.user32.MessageBoxW(None, text, "NamiOS Installer", 0x10)      # type: ignore[attr-defined]


def main() -> int:
    _console()
    if sys.platform.startswith("linux"):                # what this program started with; adb and the browser must not use its libraries
        old = os.environ.pop("LD_LIBRARY_PATH_ORIG", "")
        os.environ.pop("LD_LIBRARY_PATH", None)
        if old:
            os.environ["LD_LIBRARY_PATH"] = old
    args = [a for a in sys.argv[1:] if not a.startswith("-psn_")]           # macOS adds one of those
    try:
        from installer.cli import main as cli

        return cli(args or ["ui"])
    except Exception as exc:
        _complain(f"The installer stopped.\n\n{type(exc).__name__}: {exc}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
