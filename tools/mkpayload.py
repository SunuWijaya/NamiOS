#!/usr/bin/env python3
"""Pack an xnu kernel Mach-O + ADT into the payload the sweet shim boots.

  mkpayload.py KERNEL ADT OUT [--cmdline "..."] [--ramdisk IMAGE]

The kernel is linked as a PIE with LC_DYLD_CHAINED_FIXUPS. Nobody else
(no kmutil, no iBoot) resolves those for us, and xnu only rebases static
kernelcaches itself, so the chains are walked here and every pointer is
rewritten to its unslid target. The shim then only copies flat segments.

Payload layout (little endian, all offsets from payload start):
  0x000  char  magic[8] = "SWEETXNU"
  0x008  u32   version = 1, nsegs
  0x010  u64   virt_base      kernel VA that maps to phys_base
  0x018  u64   entry_va       LC_UNIXTHREAD pc
  0x020  u64   adt_off, adt_size
  0x030  u64   kernel_end_va  end of the highest segment (page aligned)
  0x038  u64   phys_base      kernel-managed RAM (same values as the ADT's dram-base/size)
  0x040  u64   mem_size
  0x048  char  cmdline[608]   (the last 16 bytes, 0x298: u64 ring_va, total_va of
                              the kernel's console ring, for the shim's RAM log rescue)
  0x2a8  seg[nsegs] { u64 vmaddr, vmsize, file_off(in payload), file_size }
  end-16 char  magic[8] = "SWEETEND", u64 payload size (this trailer included)

--ramdisk appends IMAGE as one more segment right after the kernel and moves
kernel_end past it, so the shim needs no changes: the image lands below the
ADT and boot_args, inside topOfKernelData (never handed to the VM), and the
ADT gets /chosen/memory-map "RAMDisk" = <phys, size> for IOFindBSDRoot to
turn into md0 (boot with rd=md0).
"""
import argparse, os, struct, sys, tomllib
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

LC_SYMTAB, LC_UNIXTHREAD, LC_SEGMENT_64, LC_DYLD_CHAINED_FIXUPS = 0x2, 0x5, 0x19, 0x80000034
N_STAB, N_TYPE, N_UNDF = 0xe0, 0x0e, 0x0
PAGE = 0x4000
BOOT_LINE_LENGTH = 608
CMDLINE = 0x48
SEG_TABLE = CMDLINE + BOOT_LINE_LENGTH	# 0x2a8
RAMLOG = CMDLINE + BOOT_LINE_LENGTH - 16	# 0x298: ring_va, total_va


def kernel_symbols_from_buf(buf, *names):
    """Addresses of the named symbols (0 if absent), parsed directly from a 64-bit Mach-O LC_SYMTAB."""
    found = dict.fromkeys(names, 0)
    if len(buf) < 32:
        return [0 for _ in names]
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from('<8I', buf, 0)
    if magic != 0xfeedfacf:
        return [0 for _ in names]
    off = 32
    symoff = nsyms = stroff = strsize = 0
    for _ in range(ncmds):
        if off + 8 > len(buf):
            break
        cmd, size = struct.unpack_from('<II', buf, off)
        if cmd == LC_SYMTAB and size >= 24 and off + 24 <= len(buf):
            _, _, symoff, nsyms, stroff, strsize = struct.unpack_from('<6I', buf, off)
            break
        if size < 8:
            break
        off += size
    if not nsyms or symoff + nsyms * 16 > len(buf) or stroff + strsize > len(buf):
        return [0 for _ in names]
    want = {n.encode('utf-8'): n for n in names}
    remaining = len(want)
    raw = bytes(buf) if isinstance(buf, memoryview) else buf
    for i in range(nsyms):
        n_strx, n_type, _, _, n_value = struct.unpack_from('<IBBHQ', raw, symoff + i * 16)
        if (n_type & N_STAB) or (n_type & N_TYPE) == N_UNDF or n_strx == 0 or n_strx >= strsize:
            continue
        start = stroff + n_strx
        end = raw.find(b'\0', start, stroff + strsize)
        if end <= start:
            continue
        key = want.get(bytes(raw[start:end]))
        if key is not None and found[key] == 0:
            found[key] = n_value
            remaining -= 1
            if remaining == 0:
                break
    return [found[n] for n in names]


def kernel_symbols(path, *names):
    """Addresses of the named symbols (0 if absent), parsed directly from a 64-bit Mach-O LC_SYMTAB."""
    with open(path, 'rb') as fh:
        return kernel_symbols_from_buf(fh.read(), *names)


def parse_macho(buf):
    magic, cputype, cpusub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<8I', buf, 0)
    assert magic == 0xfeedfacf, 'not a 64-bit Mach-O'
    segs, entry, fixups = [], None, None
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', buf, off)
        if cmd == LC_SEGMENT_64:
            name = buf[off + 8:off + 24].split(b'\0')[0].decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4Q', buf, off + 24)
            segs.append(dict(name=name, vmaddr=vmaddr, vmsize=vmsize, fileoff=fileoff, filesize=filesize))
        elif cmd == LC_UNIXTHREAD:
            flavor, count = struct.unpack_from('<II', buf, off + 8)
            # arm_thread_state64: x0..x28, fp, lr, sp, pc, cpsr
            entry, = struct.unpack_from('<Q', buf, off + 16 + 32 * 8)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            fixups = struct.unpack_from('<II', buf, off + 8)	# dataoff, datasize
        off += size
    return dict(cputype=cputype, cpusub=cpusub & 0xff, segs=segs, entry=entry, fixups=fixups)


def apply_chained_fixups(buf, m):
    """Rewrite every chained rebase in buf (the whole file) to its plain target VA."""
    if not m['fixups']:
        return 0
    data_off, _ = m['fixups']
    _, starts_off, _, _, imports_count, _, _ = struct.unpack_from('<7I', buf, data_off)
    assert imports_count == 0, 'kernel has binds; only rebases are supported'
    image_base = m['segs'][0]['vmaddr']		# __TEXT, holds the mach header
    seg_count, = struct.unpack_from('<I', buf, data_off + starts_off)
    nfix = 0
    for i in range(seg_count):
        seg_info, = struct.unpack_from('<I', buf, data_off + starts_off + 4 + 4 * i)
        if not seg_info:
            continue
        base = data_off + starts_off + seg_info
        size, page_size, fmt, seg_offset, max_valid, page_count = struct.unpack_from('<IHHQIH', buf, base)
        starts = struct.unpack_from('<%dH' % page_count, buf, base + 22)
        seg = m['segs'][i]
        for p, start in enumerate(starts):
            if start == 0xffff:
                continue
            assert not start & 0x8000, 'DYLD_CHAINED_PTR_START_MULTI not supported'
            loc = seg['fileoff'] + p * page_size + start
            while True:
                raw, = struct.unpack_from('<Q', buf, loc)
                target, nxt, stride = decode(raw, fmt, image_base)
                struct.pack_into('<Q', buf, loc, target)
                nfix += 1
                if not nxt:
                    break
                loc += nxt * stride
    return nfix


def decode(raw, fmt, image_base):
    """Return (unslid target VA, next, stride) for one chained pointer."""
    if fmt in (2, 6):		# DYLD_CHAINED_PTR_64 / _64_OFFSET
        assert not raw >> 63, 'bind in kernel'
        target = raw & ((1 << 36) - 1)
        high8 = (raw >> 36) & 0xff
        nxt = (raw >> 51) & 0xfff
        if fmt == 6:
            target += image_base
        return target | (high8 << 56), nxt, 4
    if fmt == 8:		# DYLD_CHAINED_PTR_64_KERNEL_CACHE
        target = raw & ((1 << 30) - 1)
        nxt = (raw >> 51) & 0xfff
        return image_base + target, nxt, 4
    if fmt in (1, 7, 9, 12):	# arm64e variants (stock VMAPPLE kernel only; PAC is not re-signed)
        auth = raw >> 63
        nxt = (raw >> 51) & 0x7ff
        stride = 4 if fmt in (7, 12) else 8
        if auth:
            target = raw & 0xffffffff
        else:
            target = raw & ((1 << 43) - 1)
            target |= ((raw >> 43) & 0xff) << 56
        if fmt in (7, 9, 12) or auth:
            target += image_base
        return target, nxt, stride
    raise ValueError(f'unsupported chained pointer format {fmt}')


def add_ramdisk_to_adt(adt_blob, phys, size):
    """Return the ADT with /chosen/memory-map RAMDisk = <phys, size> (two uintptr_t)."""
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    mmap = next(c for c in chosen.children if c.name == 'memory-map')
    assert mmap.prop('RAMDisk') is None, 'ADT already has a RAMDisk'
    mmap.props.append(('RAMDisk', 0, struct.pack('<2Q', phys, size)))
    return adt.serialize(root)


def add_kexts_to_adt(adt_blob, phys, size):
    """Return the ADT with /chosen/memory-map NamiKexts = <phys, size> (DTMemoryMapRange)."""
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    mmap = next(c for c in chosen.children if c.name == 'memory-map')
    mmap.props = [p for p in mmap.props if p[0] != 'NamiKexts']
    mmap.props.append(('NamiKexts', 0, struct.pack('<2Q', phys, size)))
    return adt.serialize(root)


def _load_kext_linker():
    if 'nami_kext_link' in sys.modules:
        return sys.modules['nami_kext_link']
    import importlib.util
    here = os.path.dirname(os.path.abspath(__file__))
    spec = importlib.util.spec_from_file_location('nami_kext_link', os.path.join(here, 'nami-kext-link.py'))
    mod = importlib.util.module_from_spec(spec)
    sys.modules['nami_kext_link'] = mod
    spec.loader.exec_module(mod)
    return mod


def add_poke_to_adt(adt_blob, script):
    """Return the ADT with /chosen/sweet-poke = the register script (bsd/dev/nami/core/nami_poke.c)."""
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    chosen.props = [p for p in chosen.props if p[0] != 'sweet-poke']
    chosen.props.append(('sweet-poke', 0, script.encode() + b'\0'))
    return adt.serialize(root)


# redfin Adreno 620 (kgsl adreno_gpu_core_a620): a650 GMU + SQE, a620 zap. a620_zap.mdt's only
# PT_LOAD segment is b02 (paddr 0x5000, 0x68c bytes, relocatable): it goes at pil_gpu_region's start.
GPU_FW = ('a650_gmu.bin', 'a650_sqe.fw', 'a620_zap.mdt', 'a620_zap.b02')

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CMDLINE = 'debug=0xc serial=3 cpus=1 keepsyms=1'


def _load_device_toml(device, repo_dir=None):
    """Load devices/<device>/device.toml for an explicit device name."""
    dev_name = str(device).strip()
    if not dev_name:
        raise ValueError('device name must be non-empty')
    root = Path(repo_dir) if repo_dir is not None else REPO_ROOT
    path = root / 'devices' / dev_name / 'device.toml'
    if not path.is_file():
        raise ValueError(f'missing device pack for {device!r}: {path}')
    with path.open('rb') as f:
        return tomllib.load(f)


def gpu_fw_files(device=None, repo_dir=None):
    """GPU boot firmware names for a device pack, or GPU_FW for no explicit device."""
    if device is None:
        return GPU_FW
    data = _load_device_toml(device, repo_dir)
    names = tuple(str(n) for n in ((data.get('firmware') or {}).get('gpu_boot_files') or ()))
    if not names:
        raise ValueError(f'device {device!r} has no [firmware].gpu_boot_files')
    return names


def payload_cmdline(device=None, repo_dir=None):
    """Default boot cmdline from a device pack's [boot].minimal_cmdline (legacy default for no device)."""
    if device is None:
        return DEFAULT_CMDLINE
    data = _load_device_toml(device, repo_dir)
    tokens = tuple(str(t) for t in ((data.get('boot') or {}).get('minimal_cmdline') or ()))
    if not tokens:
        raise ValueError(f'device {device!r} has no [boot].minimal_cmdline')
    return ' '.join(tokens)


def add_gpufw_to_adt(adt_blob, fw_dir, names=None):
    """Return the ADT with /chosen/gpufw,<file> = the Adreno firmware (bsd/dev/nami/qcom/nami_qcom_gpu.c).

    With `names` given (device pack GPU firmware list), those exact files are used.
    Otherwise prefers redfin's GPU_FW set when complete, else all Adreno firmware files in fw_dir.
    """
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    chosen.props = [p for p in chosen.props if not p[0].startswith('gpufw,')]
    if names is None:
        if all(os.path.isfile(os.path.join(fw_dir, name)) for name in GPU_FW):
            names = GPU_FW
        else:
            names = tuple(
                sorted(
                    fn for fn in os.listdir(fw_dir)
                    if os.path.isfile(os.path.join(fw_dir, fn))
                    and fn.endswith(('.bin', '.fw', '.mdt', '.b02', '.mbn'))
                )
            )
            if not names:
                raise FileNotFoundError(f'no Adreno GPU firmware files found in {fw_dir}')
    for name in names:
        with open(os.path.join(fw_dir, name), 'rb') as fh:
            chosen.props.append(('gpufw,' + name, 0, fh.read()))
    return adt.serialize(root)


def adt_dram(adt_blob):
    """Kernel-managed RAM <base, size> from the ADT's /chosen dram-base/dram-size."""
    root, _ = adt.parse(adt_blob)
    chosen = next(c for c in root.children if c.name == 'chosen')
    return (struct.unpack('<Q', chosen.prop('dram-base'))[0],
            struct.unpack('<Q', chosen.prop('dram-size'))[0])


PAYLOAD_MAGICS = {
    'sweet': (b'SWEETXNU', b'SWEETEND'),
    'nami': (b'NAMIXNU\0', b'NAMIEND\0'),
}


def build(kernel_path, adt_path, cmdline, ramdisk_path=None, poke_path=None, gpufw_dir=None, magic='sweet',
          kext_paths=None, exports_dir=None, allow_abi_mismatch=False, device=None):
    with open(kernel_path, 'rb') as f:
        buf = bytearray(f.read())
    m = parse_macho(buf)
    nfix = apply_chained_fixups(buf, m)
    segs = [s for s in m['segs'] if s['vmsize']]
    text = m['segs'][0]
    assert text['name'] == '__TEXT' and text['fileoff'] == 0
    # virt_base: 32MB (16K-granule L2 block) below the mach header, so start.s's
    # block mapping that starts at the header's block begins exactly at phys_base.
    virt_base = text['vmaddr'] & ~(0x2000000 - 1)
    kernel_end = max(s['vmaddr'] + s['vmsize'] for s in segs)
    kernel_end = (kernel_end + PAGE - 1) & ~(PAGE - 1)

    with open(adt_path, 'rb') as f:
        adt_blob = f.read()
    if poke_path:
        with open(poke_path) as f:
            adt_blob = add_poke_to_adt(adt_blob, f.read())
    fw_names = gpu_fw_files(device) if device is not None else None
    if gpufw_dir:
        adt_blob = add_gpufw_to_adt(adt_blob, gpufw_dir, names=fw_names)
    # The ADT decides where the kernel's RAM is (mkadt.py --highmem).
    PHYS_BASE, MEM_SIZE = adt_dram(adt_blob)
    pieces = [(s['vmaddr'], s['vmsize'], buf[s['fileoff']:s['fileoff'] + s['filesize']]) for s in segs]
    kexts_info = None
    if kext_paths:
        nkl = _load_kext_linker()
        kext_va = kernel_end
        kext_blob, kexts_info = nkl.prelink_kexts(
            kernel_path,
            list(kext_paths),
            base_va=kext_va,
            exports_dir=exports_dir,
            allow_abi_mismatch=allow_abi_mismatch,
        )
        kext_size = len(kext_blob)
        assert (kext_size & (PAGE - 1)) == 0
        kernel_end = kext_va + kext_size
        kext_pa = kext_va - virt_base + PHYS_BASE
        pieces.append((kext_va, kext_size, kext_blob))
        adt_blob = add_kexts_to_adt(adt_blob, kext_pa, kext_size)
        kexts_info['region_pa'] = hex(kext_pa)
    ramdisk = None
    if ramdisk_path:
        with open(ramdisk_path, 'rb') as f:
            image = f.read()
        rd_size = (len(image) + PAGE - 1) & ~(PAGE - 1)
        rd_va = kernel_end
        kernel_end = rd_va + rd_size
        rd_pa = rd_va - virt_base + PHYS_BASE
        pieces.append((rd_va, rd_size, image))
        adt_blob = add_ramdisk_to_adt(adt_blob, rd_pa, rd_size)
        ramdisk = (hex(rd_pa), hex(rd_size))

    hdr_size = SEG_TABLE + 32 * len(pieces)
    out = bytearray(hdr_size)
    seg_table = []
    for vmaddr, vmsize, data in pieces:
        off = len(out)
        out += data
        out += b'\0' * (-len(out) & 0xf)
        seg_table.append((vmaddr, vmsize, off, len(data)))
    adt_off = len(out)
    out += adt_blob
    out += b'\0' * (-len(out) & 0xf)
    head_magic, end_magic = PAYLOAD_MAGICS[magic]
    out += struct.pack('<8sQ', end_magic, len(out) + 16)	# the shim finds the payload from the initrd's end

    struct.pack_into('<8sII', out, 0, head_magic, 1, len(pieces))
    struct.pack_into('<7Q', out, 0x10, virt_base, m['entry'], adt_off, len(adt_blob), kernel_end,
                     PHYS_BASE, MEM_SIZE)
    cl = cmdline.encode()
    assert len(cl) < BOOT_LINE_LENGTH - 16, 'cmdline too long (the last 16 bytes hold the ramlog VAs)'
    out[CMDLINE:CMDLINE + len(cl)] = cl
    ring_va, total_va, nami_ring_va, nami_total_va = kernel_symbols_from_buf(
        buf, '_sweet_log_ring', '_sweet_log_total', '_nami_log_ring', '_nami_log_total'
    )
    ring_va = ring_va or nami_ring_va
    total_va = total_va or nami_total_va
    struct.pack_into('<2Q', out, RAMLOG, ring_va, total_va)
    for i, t in enumerate(seg_table):
        struct.pack_into('<4Q', out, SEG_TABLE + 32 * i, *t)
    info = dict(cputype=hex(m['cputype']), cpusub=m['cpusub'], fixups=nfix, virt_base=hex(virt_base),
                entry=hex(m['entry']), kernel_end=hex(kernel_end), ramlog=(hex(ring_va), hex(total_va)),
                kexts=kexts_info, ramdisk=ramdisk, size=len(out),
                segs=[(s['name'], hex(s['vmaddr']), hex(s['vmsize'])) for s in segs])
    return bytes(out), info


def make_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument('kernel'); ap.add_argument('adt'); ap.add_argument('out')
    ap.add_argument('--cmdline', default=None,
                    help=f'kernel boot cmdline (default: device pack [boot].minimal_cmdline with --device, else "{DEFAULT_CMDLINE}")')
    ap.add_argument('--device', default=None,
                    help='device pack name (devices/<NAME>/device.toml) for GPU firmware names and default cmdline')
    ap.add_argument('--ramdisk', help='root image for md0 (boot with rd=md0)')
    ap.add_argument('--poke', help='register script for bsd/dev/nami/core/nami_poke.c (/chosen/sweet-poke)')
    ap.add_argument('--gpufw', help='Adreno firmware directory for bsd/dev/nami/qcom/nami_qcom_gpu.c (/chosen/gpufw,*)')
    ap.add_argument('--kext', action='append', default=[], help='prelink standalone drop-in .kext into payload (repeatable)')
    ap.add_argument('--kext-dir', action='append', default=[], help='prelink all *.kext in directory into payload (repeatable)')
    ap.add_argument('--exports-dir', default=None, help='KPI export allowlist dir or kpi-exports.txt')
    ap.add_argument('--allow-abi-mismatch', action='store_true', help='test-only: allow ABI mismatch to test in-kernel rejection')
    ap.add_argument('--magic', choices=('sweet', 'nami'), default='sweet',
                    help='payload header/trailer magic (default: sweet for flashed shim compatibility)')
    return ap


def main(argv=None):
    a = make_parser().parse_args(argv)
    kext_list = []
    if a.kext or a.kext_dir:
        nkl = _load_kext_linker()
        kext_list = nkl.collect_kext_paths(a.kext, a.kext_dir)
    cmdline = a.cmdline if a.cmdline is not None else payload_cmdline(a.device)
    blob, info = build(
        a.kernel, a.adt, cmdline, a.ramdisk, a.poke, a.gpufw,
        magic=a.magic,
        kext_paths=kext_list or None,
        exports_dir=a.exports_dir,
        allow_abi_mismatch=a.allow_abi_mismatch,
        device=a.device,
    )
    with open(a.out, 'wb') as f:
        f.write(blob)
    for k, v in info.items():
        if k != 'segs':
            print(f'{k}: {v}')
    for s in info.get('segs', ()):
        print('  ', *s)
    return 0


if __name__ == '__main__':
    sys.exit(main())
