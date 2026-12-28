"""The iOS system being put together: a tree in memory, with the content still where it came from.

Nothing is unpacked: a file's content is an extent list in one of Apple's disk images (`apfs.ApfsFile`), a file
on this computer, or bytes. So the build needs no symbolic links, owners, modes or case-sensitive names from
this computer's file system, which Windows would not give it, and no second copy of the system on its disk.

Names, modes and owners are iOS's. Paths are relative to iOS's `/`, with or without a leading slash.
"""

from __future__ import annotations

import os
import stat
import sys
from pathlib import Path
from typing import BinaryIO, Callable, Iterable, Iterator

from . import InstallerError, REPO_ROOT

if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

import mkapfs  # noqa: E402

Node = mkapfs.Node


class Bytes:
    """Content held in memory."""

    __slots__ = ("data", "size")

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.size = len(data)

    def read(self, off: int = 0, n: int | None = None) -> bytes:
        return self.data[off:] if n is None else self.data[off:off + n]

    def copy_to(self, f: BinaryIO) -> None:
        f.write(self.data)


class HostFile:
    """Content of a file on this computer."""

    __slots__ = ("path", "size")

    def __init__(self, path: Path) -> None:
        self.path = path
        self.size = path.stat().st_size

    def read(self, off: int = 0, n: int | None = None) -> bytes:
        with open(self.path, "rb") as f:
            f.seek(off)
            return f.read() if n is None else f.read(n)

    def copy_to(self, f: BinaryIO) -> None:
        with open(self.path, "rb") as src:
            while chunk := src.read(4 * 1024 * 1024):
                f.write(chunk)


def _parts(path: str) -> list[str]:
    parts = [p for p in path.split("/") if p and p != "."]
    if ".." in parts:
        raise InstallerError(f"Bad path in the iOS system: {path!r}")
    return parts


class Rootfs:
    def __init__(self, root: "Node") -> None:
        self.root = root

    # ---- looking

    def get(self, path: str) -> "Node | None":
        node = self.root
        for part in _parts(path):
            node = node.children.get(part)
            if node is None:
                return None
        return node

    def is_dir(self, path: str) -> bool:
        node = self.get(path)
        return node is not None and stat.S_ISDIR(node.mode)

    def source(self, path: str):
        """The content of the file at a path."""
        node = self.get(path)
        if node is None or not stat.S_ISREG(node.mode):
            raise InstallerError(f"The iOS system has no file /{path.strip('/')}.")
        return (node.hardlink_of or node).source

    def read(self, path: str) -> bytes:
        return self.source(path).read()

    def walk(self, path: str = "") -> Iterator[tuple[str, "Node"]]:
        """Everything below a directory, parents first: (path, node)."""
        top = self.get(path)
        if top is None:
            return
        stack = [("/".join(_parts(path)), top)]
        while stack:
            base, node = stack.pop()
            for name, child in node.children.items():
                rel = f"{base}/{name}" if base else name
                yield rel, child
                if stat.S_ISDIR(child.mode):
                    stack.append((rel, child))

    # ---- changing

    def mkdir(self, path: str, mode: int | None = None, uid: int = 0, gid: int = 0) -> "Node":
        """The directory at a path, made if missing (parents 0755 root); `mode` also sets an existing one's."""
        node = self.root
        for part in _parts(path):
            child = node.children.get(part)
            if child is None or not stat.S_ISDIR(child.mode):
                if child is not None and not stat.S_ISLNK(child.mode):
                    raise InstallerError(f"/{path} runs through the file {part!r}.")
                if child is not None:
                    raise InstallerError(f"/{path} runs through the link {part!r}.")
                child = node.children[part] = Node(part, stat.S_IFDIR | 0o755)
            node = child
        if mode is not None:
            node.mode, node.uid, node.gid = stat.S_IFDIR | mode, uid, gid
        return node

    def put(self, path: str, content: "bytes | Path | object", mode: int = 0o644, uid: int = 0, gid: int = 0) -> None:
        """Write a file. Over an existing one it changes the content for every hard link to it, as writing does."""
        *parents, name = _parts(path)
        folder = self.mkdir("/".join(parents))
        if isinstance(content, (bytes, bytearray)):
            content = Bytes(bytes(content))
        elif isinstance(content, Path):
            content = HostFile(content)
        old = folder.children.get(name)
        if old is not None and stat.S_ISREG(old.mode):
            node = old.hardlink_of or old
        else:
            if old is not None and stat.S_ISDIR(old.mode):
                raise InstallerError(f"/{path} is a directory.")
            node = folder.children[name] = Node(name, 0)
        node.source = content
        for n in {id(node): node, id(old or node): old or node}.values():
            n.mode, n.uid, n.gid = stat.S_IFREG | mode, uid, gid

    def replace(self, path: str, content: bytes) -> None:
        """New content for an existing file; its mode and owner stay."""
        node = self.get(path)
        if node is None or not stat.S_ISREG(node.mode):
            raise InstallerError(f"The iOS system has no file /{path.strip('/')}.")
        (node.hardlink_of or node).source = Bytes(content)

    def symlink(self, target: str, path: str) -> None:
        *parents, name = _parts(path)
        self.mkdir("/".join(parents)).children[name] = Node(name, stat.S_IFLNK | 0o777, target=target.encode())

    def graft(self, path: str, tree: "Node") -> None:
        """Put a whole volume at a path."""
        *parents, name = _parts(path)
        tree.name = name
        self.mkdir("/".join(parents)).children[name] = tree

    def add_missing(self, src: str, skip: Callable[[str], bool] = lambda _p: False) -> None:
        """Hard-link every file below `src` that `/` lacks at the same relative path, and copy such links."""
        base = "/".join(_parts(src))
        for path, node in list(self.walk(base)):
            rel = path[len(base) + 1:]
            if stat.S_ISDIR(node.mode) or skip(rel) or self.get(rel) is not None:
                continue
            *parents, name = _parts(rel)
            try:
                folder = self.mkdir("/".join(parents))
            except InstallerError:                      # that path runs through a link in `/`: it is there already
                continue
            if stat.S_ISLNK(node.mode):
                folder.children[name] = Node(name, node.mode, target=node.target)
            else:
                folder.children[name] = self._link(name, node)

    def link(self, src: str, dst: str) -> None:
        """A hard link `dst` to the file `src`, in place of what is there."""
        node = self.get(src)
        assert node is not None
        *parents, name = _parts(dst)
        self.mkdir("/".join(parents)).children[name] = self._link(name, node)

    @staticmethod
    def _link(name: str, node: "Node") -> "Node":
        first = node.hardlink_of or node
        out = Node(name, first.mode, uid=first.uid, gid=first.gid)
        out.hardlink_of = first
        return out

    def copy_in(self, src: Path, dst: str = "", mode: Callable[[str, int], int] = lambda _p, m: m) -> int:
        """Copy a directory of this computer to `dst`, all of it root's; the number of files.

        `mode(path in iOS, the file's mode here)` can choose another mode for a file."""
        count = 0
        top = "/".join(_parts(dst))
        for dp, dns, fns in os.walk(src):
            dns.sort()
            rel = Path(dp).relative_to(src).as_posix()
            base = "/".join(p for p in (top, "" if rel == "." else rel) if p)
            for d in dns:
                if not os.path.islink(os.path.join(dp, d)):
                    self.mkdir(f"{base}/{d}" if base else d)
            for fn in sorted(fns + [d for d in dns if os.path.islink(os.path.join(dp, d))]):
                p, path = Path(dp) / fn, f"{base}/{fn}" if base else fn
                if p.is_symlink():
                    self.symlink(os.readlink(p).replace("\\", "/"), path)
                    continue
                self.put(path, p, mode(path, _host_mode(p)))
                count += 1
        return count

    # ---- writing

    def write_apfs(self, image: Path, name: str, size_gb: float, when: int = 1683900000,
                   progress: Callable[[int, int], None] | None = None) -> str:
        """Pack the tree into an APFS image of a given size; a line about it."""
        self._settle_links()
        vol = mkapfs.Volume(0, name, self.root, False, when * 1000000000, cprotect_default=True)
        box = mkapfs.Container([vol], 256, image.name, fixed_blocks=round(size_gb * (1 << 30) / mkapfs.BS))
        part = image.with_name(image.name + ".tmp")
        try:
            try:
                box.layout()
            except RuntimeError as exc:
                raise InstallerError(f"iOS does not fit into {size_gb} GiB: {exc}") from exc
            _make_sparse(part)
            free = box.write(str(part), progress)
            os.replace(part, image)
        finally:
            part.unlink(missing_ok=True)
        c = vol.counts
        return (f"{c['files']} files ({c['hardlinks']} hard links), {c['dirs']} directories, {c['symlinks']} links, "
                f"{free * mkapfs.BS / (1 << 30):.2f} GiB free")

    def _settle_links(self) -> None:
        """mkapfs wants the first name of a hard-linked file, in its own order, to be the one with the content."""
        order: dict[int, list[Node]] = {}

        def visit(node: "Node") -> None:
            for key in sorted(node.children):
                child = node.children[key]
                if stat.S_ISDIR(child.mode):
                    visit(child)
                elif stat.S_ISREG(child.mode):
                    order.setdefault(id(child.hardlink_of or child), []).append(child)

        visit(self.root)
        for names in order.values():
            first, content = names[0], names[0].hardlink_of or names[0]
            first.source, first.mode, first.uid, first.gid = content.source, content.mode, content.uid, content.gid
            first.hardlink_of = None
            for other in names[1:]:
                other.hardlink_of = first
                other.mode, other.uid, other.gid = first.mode, first.uid, first.gid


def _host_mode(path: Path) -> int:
    if os.name != "nt":
        return path.stat().st_mode & 0o7777
    with open(path, "rb") as f:                         # Windows keeps no such bits: programs and scripts run
        head = f.read(4)
    return 0o755 if head in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe") or head[:2] == b"#!" else 0o644


def _make_sparse(path: Path) -> None:
    """Windows writes every byte of a file's holes unless told otherwise; Linux and macOS never do."""
    path.write_bytes(b"")
    if sys.platform != "win32":
        return
    import ctypes
    import msvcrt

    with open(path, "r+b") as f:
        got = ctypes.c_ulong()
        ctypes.windll.kernel32.DeviceIoControl(         # FSCTL_SET_SPARSE
            ctypes.c_void_p(msvcrt.get_osfhandle(f.fileno())), 0x900C4, None, 0, None, 0, ctypes.byref(got), None
        )


def programs(paths: Iterable[tuple[str, "Node"]]) -> Iterator[tuple[str, "Node"]]:
    """The arm64e Mach-O files among `paths`, each hard-linked one once."""
    seen: set[int] = set()
    for path, node in paths:
        if not stat.S_ISREG(node.mode):
            continue
        first = node.hardlink_of or node
        if id(first) in seen or first.source.size < 4096:
            continue
        seen.add(id(first))
        head = first.source.read(0, 12)
        if head[:4] == b"\xcf\xfa\xed\xfe" and head[4:8] == b"\x0c\0\0\1" and head[8] == 2:
            yield path, first
