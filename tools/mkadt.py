#!/usr/bin/env python3
"""Build the minimal Apple Device Tree that SWEET xnu-12377 needs to boot iOS 27.3 on redfin (Pixel 5).

Target identity is iPhone 11 Pro (iPhone12,3 / D421AP, A13 t8030), matching the 24C69 IPSW userland
(1125x2436 @3x OLED, 60 Hz, no Dynamic Island, exclaves disabled). Pixel 5 SM7250 MMIO addresses and
xiaomi,sweet / google,flame compat strings are kept for NamiPlatformExpert matching.
Usage:  mkadt.py OUT.adt [--device NAME] [--adt D421AP.adt] [--dump] [--qemu] [--highmem]
                 [--camera|--no-camera] [--flash|--no-flash] [--backlight|--no-backlight]
                 [--gamut [P3|sRGB]] [--mesa|--no-mesa] [--haptics|--no-haptics] [--pixel5-buttons [SPEC]]
"""
import hashlib, os, re, struct, subprocess, sys, tomllib
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

# Kernel-managed RAM: above every Qualcomm XPU carve-out (see docs/history/NOTES.md)
PHYS_BASE = 0xb0000000
MEM_SIZE = 0x4d000000
# --highmem (phone only): above 4G. The flame live FDT memory node is
# <0x80000000 0x3cc00000>, <0xc0000000 0x140000000>; every fixed
# reserved-memory carve-out ends below 0xac800000 and the dynamic pools are
# limited below 4G. ABL puts the ramdisk (our payload) at 0x84700000 or, if
# big, 0xc0000000, so XNU takes 0x1_00000000 up (same size as on the Redmi).
HIGH_PHYS_BASE = 0x100000000
# redfin (live DT /memory): DDR 0x80000000+0x3bb00000, 0xc0000000+3G, 0x180000000+4G = 8 GB, contiguous from
# 0xc0000000 to 0x280000000 with no reserved-memory node above 4G (the CMA pools are below 4G). XNU takes all of
# 0x100000000-0x27ec00000 (6 GiB - 20 MiB); the log stashes sit above it (LOGSTASH_*, shim/ramlog.c, sweet_ufs.c 1033)
# and 0x27fc00000-0x280000000 is never touched (Linux's top-of-RAM reserved pages; ABL may use it).
# Was 0xf8c00000 (sunfish's 6 GB phone: RAM ends 0x1fcc00000): 2 GiB of the Pixel 5 sat unused.
HIGH_MEM_SIZE = 0x17ec00000
PANIC_LOG_PA_REDFIN = 0x27f000000   # pram, 512 KiB
MIRROR_PA_REDFIN = 0x27f200000      # sweet_ufs.c SWEET_MIRROR_PA: 4 KiB header + 4 MiB ring
MAILBOX_PA_REDFIN = 0x27f800000     # shim/ramlog.c MAILBOX_PA
# /arm-io children are relative to this; it must not be 0 (serial_init bails)
SOC_BASE = 0x01000000

GICD, GICD_SIZE = 0x17a00000, 0x10000
GICR, GICR_SIZE = 0x17a60000, 0x100000
# cont_splash_region; ABL scans it out (autorefreshed command-mode panel)
FB, FB_SIZE = 0xa0000000, 0x2300000  # redfin (live DT); sunfish 0x9c000000/0x1700000
SWEET_ECID = 0x5357454554000001  # 'SWEET' + 1, synthetic
FB_W, FB_H, FB_STRIDE = 1080, 2340, 1080 * 4
# Internal UFS host (ufshc@1d84000 "ufs_mem"); QEMU virt has none
UFS, UFS_SIZE = 0x01d84000, 0x3000
TIMEBASE = 19200000
VTIMER_INTID = 19
# QEMU virt (-M virt,gic-version=3 -cpu cortex-a76 -m 2048): RAM is 0x40000000..0xc0000000.
# QEMU places DTB, shim Image, and initrd below 0x60000000; XNU takes 0x60000000..0xb0000000
# (1280 MiB), leaving 0xb0000000..0xc0000000 for pram (+4 MiB) and shim ramlog stash.
QEMU_PHYS_BASE = 0x60000000
QEMU_MEM_SIZE = 0x50000000
QEMU_PRAM_PA = 0xb0400000
QEMU_GICD, QEMU_GICR, QEMU_TIMEBASE = 0x08000000, 0x080a0000, 62500000
QEMU_PL011, QEMU_PL011_SIZE = 0x09000000, 0x1000
QEMU_VTIMER_INTID = 27

BOOT_MANIFEST_HASH = hashlib.sha384(b'sweet boot manifest').digest()

# The iOS 27.3 (24C69) userland is iPhone 11 Pro (iPhone12,3 / D421AP). MobileGestalt
# derives product type, device class, home-button-less UI, artwork etc. from the root
# identity and /product of the real D421AP device tree (kept out of git).
def _default_d421ap_adt():
    env_p = os.environ.get('D421AP_ADT', '').strip()
    if env_p:
        return os.path.expanduser(env_p)
    here = os.path.dirname(os.path.abspath(__file__))
    for cand in (
        os.path.expanduser('~/redfin27-work/d421ap.adt'),
        os.path.expanduser('~/redfin-work/ipsw-27.3/d421ap.adt'),
        os.path.join(here, '../research/ipsw-27.3/d421ap.adt'),
    ):
        if os.path.exists(cand):
            return cand
    return os.path.expanduser('~/redfin-work/ipsw-27.3/d421ap.adt')


D421AP_ADT = _default_d421ap_adt()


def d421ap_product(path=None):
    """/product properties of the real D421AP tree, without the syscfg
    placeholders iBoot would fill in (flag bit set) and the node bookkeeping."""
    path = path or D421AP_ADT
    if not os.path.exists(path):
        print(f'warning: {path} missing, no /product node', file=sys.stderr)
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    for c in root.children:
        if dict((k, v) for k, f, v in c.props).get('name') == b'product\0':
            return [(k, v) for k, f, v in c.props if not f and k not in ('name', 'AAPL,phandle')]
    raise SystemExit(f'{path}: no /product node')


def d421ap_product_child(child, path=None):
    """Properties of /product/CHILD of the real D421AP tree (None if missing). /product/haptics
    ("closed-loop", MobileGestalt's DeviceSupportsClosedLoopHaptics) makes iOS play its haptics as
    waveforms on the Actuator audio device (HackiOS mkidentity.py); without it UIKit plays none."""
    path = path or D421AP_ADT
    if not os.path.exists(path):
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    for c in root.children:
        if dict((k, v) for k, f, v in c.props).get('name') == b'product\0':
            for g in c.children:
                d = dict((k, v) for k, f, v in g.props)
                if d.get('name') == cstr(child):
                    return [(k, v) for k, f, v in g.props if not f and k not in ('name', 'AAPL,phandle')]
    return None

def d421ap_backlight(max_nits, path=None):
    """--backlight (redfin 0973, opt-in): the D421AP tree's /backlight node (max-nit-value, Nits2DAC and marketing
    tables, restriction factors), for anything in the userland that reads the panel's nits from the device tree.
    max-nit-value, aab-constraint-lmax and LmaxProduct (16.16) are redfin's panel (S6E3HC2, 500 nits, as
    SweetFramebuffer.cpp's 500 nits <-> level 1023); LminProduct and LmidProduct stay.
    The function-* references (iBoot callbacks into nodes we do not have) are left out."""
    path = path or D421AP_ADT
    if not os.path.exists(path):
        print(f'warning: {path} missing, no /backlight node', file=sys.stderr)
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    for c in root.children:
        if dict((k, v) for k, f, v in c.props).get('name') == b'backlight\0':
            props = [(k, v) for k, f, v in c.props
                     if not f and k not in ('name', 'AAPL,phandle') and not k.startswith('function-')]
            over = {'max-nit-value': struct.pack('<I', max_nits), 'aab-constraint-lmax': struct.pack('<I', max_nits),
                    'LmaxProduct': struct.pack('<I', max_nits << 16)}
            return [(k, over.get(k, v)) for k, v in props]
    print(f'warning: {path}: no /backlight node', file=sys.stderr)
    return None

u32 = lambda *v: struct.pack('<%dI' % len(v), *v)
u64 = lambda *v: struct.pack('<%dQ' % len(v), *v)
cstr = lambda s: s.encode() + b'\0'


PANIC_LOG_PA = PANIC_LOG_PA_REDFIN  # was 0x1f9000000 (sunfish), inside XNU's range since 1033
PANIC_LOG_SIZE = 0x80000


# Curated, verified iOS 27.3 (24C69) persona profiles (SYS-18).
# MobileGestalt tables, SpringBoard expectations, and sweet_abp.c dyld-cache hooks are tied to the
# installed IPSW, so persona selection stays within this tested catalog rather than arbitrary models.
CURATED_IOS_PROFILES = {
    'd421ap': {
        'profile': 'd421ap',
        'version': '27.3',
        'build': '24C69',
        'product': 'iPhone12,3',
        'device_class': 'd421ap',
        'compat_class': 'D421AP',
        'target_type': 'D421',
        'target_sub_type': 'D421AP',
        'soc_generation': 'H12',
        'chip_id': 0x8030,
        'board_id': 0x06,
        'baseband_chipset': 'mav17',
        'exclaves': False,
        'canvas_width': 1125,
        'canvas_height': 2436,
        'display_scale': 3,
        'home_button_type': 2,
        'role': 'main',
    },
    'd49ap': {
        'profile': 'd49ap',
        'version': '27.3',
        'build': '24C69',
        'product': 'iPhone14,6',
        'device_class': 'd49ap',
        'compat_class': 'D49AP',
        'target_type': 'D49',
        'target_sub_type': 'D49AP',
        'soc_generation': 'H14',
        'chip_id': 0x8110,
        'board_id': 0x04,
        'baseband_chipset': 'mav20',
        'exclaves': False,
        'canvas_width': 750,
        'canvas_height': 1334,
        'display_scale': 2,
        'home_button_type': 1,
        'role': 'touchid-cache',
    },
}


def resolve_ios_persona(device_data=None):
    """Validate and resolve the curated [ios] persona profile from device.toml.

    Raises ValueError if an unsupported/untested profile or mismatched product/device_class is configured.
    """
    ios = (device_data or {}).get('ios') or {}
    adt_cfg = (device_data or {}).get('adt') or {}
    prof_key = str(ios.get('profile') or ios.get('device_class_main') or 'd421ap').strip().lower()
    if prof_key not in CURATED_IOS_PROFILES:
        valid = ', '.join(sorted(CURATED_IOS_PROFILES))
        raise ValueError(f"unsupported [ios] profile {prof_key!r} (curated profiles: {valid})")
    base = dict(CURATED_IOS_PROFILES[prof_key])
    if ios.get('device_class_main') and str(ios['device_class_main']).strip().lower() != base['device_class']:
        raise ValueError(
            f"[ios].device_class_main={ios['device_class_main']!r} conflicts with curated profile {prof_key!r} "
            f"(expected {base['device_class']!r})"
        )
    if ios.get('product_main') and str(ios['product_main']).strip() != base['product']:
        raise ValueError(
            f"[ios].product_main={ios['product_main']!r} conflicts with curated profile {prof_key!r} "
            f"(expected {base['product']!r})"
        )
    if ios.get('device_class_touchid'):
        tid_key = str(ios['device_class_touchid']).strip().lower()
        if tid_key not in CURATED_IOS_PROFILES:
            valid = ', '.join(sorted(CURATED_IOS_PROFILES))
            raise ValueError(f"unsupported [ios].device_class_touchid {tid_key!r} (curated profiles: {valid})")
    if ios.get('target_type'):
        base['target_type'] = str(ios['target_type']).strip()
    if ios.get('soc_generation') or adt_cfg.get('soc_generation'):
        base['soc_generation'] = str(ios.get('soc_generation') or adt_cfg['soc_generation']).strip()
    if 'chip_id' in ios:
        base['chip_id'] = int(ios['chip_id'])
    if 'board_id' in ios:
        base['board_id'] = int(ios['board_id'])
    if ios.get('baseband_chipset') or adt_cfg.get('baseband'):
        base['baseband_chipset'] = str(ios.get('baseband_chipset') or adt_cfg['baseband']).strip()
    if 'exclaves' in ios:
        base['exclaves'] = bool(ios['exclaves'])
    elif 'exclaves' in adt_cfg:
        base['exclaves'] = bool(int(adt_cfg['exclaves']))
    return base


# CAMERA (HackiOS xnuloader/loader.c, cam=5 / torch=N): MobileGestalt finds the cameras at
# IODeviceTree:/arm-io/isp (its camera-rear / camera-front: still-camera, rear-/front-facing-camera),
# and SpringBoard shows Camera.app only then. The node has neither compatible nor device_type, so no
# driver matches it. /product/camera "flash" is MobileGestalt's camera-flash: without it Control
# Center has no flashlight button. Only what this phone has is said; the rest of the iPhone X's
# camera node (pearl, burst, slow motion ...) is left out. MobileGestalt caches its answers: move
# its cache aside once after changing these (/private/var/containers/Shared/SystemGroup/
# systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist).
def isp_node(ph, rear=True, front=True):
    props = [ph()]
    if rear:
        props.append(('camera-rear', u32(1)))
    if front:
        props.append(('camera-front', u32(1)))
    return node('isp', props)


def product_camera_node(ph, flash):
    return node('camera', [ph()] + ([('flash', u32(1))] if flash else []))


# --mesa (opt-in, default off): IODeviceTree:/arm-io/mesa, the Touch ID sensor node of the iPhone 8
# (D20AP /arm-io/spi3/mesa), plain properties only. MobileGestalt's DeviceMesaType walks IODeviceTree:/arm-io
# for a child named "mesa" and reads mesaType; libBKDM1 (biometrickitd -module 1) looks the sensor up with
# IOServiceNameMatching("biosensor,mesa"). No interrupts, no function-* GPIO/power references and no reg:
# nothing on this phone drives it; the kernel persona (SweetMesa, nami.input.mesa) is a separate object.
# Timings copied from D20AP as found (no reader on our side; kept so property lookups see real values).
def mesa_node(ph, mesa_type=2):
    return node('mesa', [
        ph(),
        ('compatible', cstr('biosensor,mesa')),
        ('device_type', cstr('mesa')),
        ('mesaType', u32(mesa_type)),
        ('sensor-id', cstr('X3' if mesa_type == 2 else 'R3')),
        ('dispatch-hid-events', u32(0)),
        ('spi-frequency', u32(0x7a1200)),
        ('time-between-scans', u32(0x20000)),
        ('max-scan-time', u32(0x13333)),
        ('scan-timer-reset-time', u32(0x9999)),
        ('power-on-delay', u32(7)),
        ('power-off-delay', u32(6)),
        ('power-on-1v8-3v0-delay', u32(3)),
        ('power-off-3v0-1v8-delay', u32(4)),
    ])


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


# Pixel 5 (redfin) button geometry in micrometers (active OLED 1080x2340 @ 432 ppi = 63.500 x 137.583 mm;
# body 144.7 x 70.4 mm, ~3.56 mm top bezel). Power button and volume rocker are ALL on the right edge (edge=1).
# libMobileGestalt ButtonRects.c (0x1afe68bdc / 0x1afe68f24) reads the 24-byte <6I form:
#   (display_w, display_h, offset_from_top, length, scale, edge) where edge: 0=top, 1=right, 2=bottom, 3=left.
# Calibrated from live Pixel 5 side-rail photos on r27-dsp21b (1D homography vs Home Screen icon rows; ~0.2 mm residual).
PIXEL5_BUTTONS_DEFAULT = {
    'w': 63500,
    'h': 137583,
    'scale': 1000,
    'power': (28800, 11400, 1),   # y = 0.209..0.292 (right edge, center 0.251, 11.4 mm)
    'volup': (51300, 10500, 1),   # y = 0.373..0.449 (right edge, center 0.411, 10.5 mm)
    'voldown': (62200, 10500, 1), # y = 0.452..0.528 (right edge, center 0.490, 10.5 mm)
}


def button_cfg_from_device(device_data):
    """Build a button-geometry dict from device.toml [buttons] (falling back to PIXEL5_BUTTONS_DEFAULT)."""
    b = (device_data or {}).get('buttons') or {}
    if not b:
        return dict(PIXEL5_BUTTONS_DEFAULT)
    cfg = dict(PIXEL5_BUTTONS_DEFAULT)
    if 'display_width_um' in b:
        cfg['w'] = int(b['display_width_um'])
    if 'display_height_um' in b:
        cfg['h'] = int(b['display_height_um'])
    if 'scale' in b:
        cfg['scale'] = int(b['scale'])
    for key in ('power', 'volup', 'voldown'):
        if key in b:
            vals = b[key]
            if not isinstance(vals, (list, tuple)) or len(vals) != 3:
                raise ValueError(f'[buttons].{key} must be [offset_um, length_um, edge], got {vals!r}')
            off, length, edge = int(vals[0]), int(vals[1]), int(vals[2])
            if length <= 0 or edge not in (0, 1, 2, 3):
                raise ValueError(f'[buttons].{key} invalid geometry/edge: {vals!r}')
            cfg[key] = (off, length, edge)
    if cfg['w'] <= 0 or cfg['h'] <= 0 or cfg['scale'] <= 0:
        raise ValueError(f'[buttons] display_width_um/display_height_um/scale must be > 0: {cfg!r}')
    if 'home_button_type' in b:
        cfg['home_button_type'] = int(b['home_button_type'])
    if 'opposed_power_vol' in b:
        cfg['opposed_power_vol'] = bool(b['opposed_power_vol'])
    return cfg


def parse_button_spec(spec=None):
    """Parse None/'1'/'default', a dict from button_cfg_from_device(), or 'W,H,poff,plen,vuoff,vulen,vdoff,vdlen[,scale[,pedge,vuedge,vdedge]]'."""
    if isinstance(spec, dict):
        return dict(spec)
    cfg = dict(PIXEL5_BUTTONS_DEFAULT)
    if spec is None or str(spec).strip() in ('', '1', 'default', 'pixel5'):
        return cfg
    parts = [int(x.strip()) for x in str(spec).split(',')]
    if len(parts) not in (8, 9, 12):
        raise ValueError(f'bad button spec ({len(parts)} fields; expected 8, 9, or 12): {spec}')
    w, h, poff, plen, vuoff, vulen, vdoff, vdlen = parts[:8]
    if w <= 0 or h <= 0 or plen <= 0 or vulen <= 0 or vdlen <= 0:
        raise ValueError(f'button spec dimensions must be > 0: {spec}')
    scale = parts[8] if len(parts) >= 9 else 1000
    pedge, vuedge, vdedge = parts[9:12] if len(parts) == 12 else (1, 1, 1)
    for e in (pedge, vuedge, vdedge):
        if e not in (0, 1, 2, 3):
            raise ValueError(f'button edge must be 0..3 (got {e}): {spec}')
    return {
        'w': w, 'h': h, 'scale': scale,
        'power': (poff, plen, pedge),
        'volup': (vuoff, vulen, vuedge),
        'voldown': (vdoff, vdlen, vdedge),
    }


def _set_prop(n, key, val):
    n.props = [p for p in n.props if p[0] != key] + [(key, 0, val)]


def apply_pixel5_buttons(root, spec=None):
    """Update /product button-location props (24-byte <6I with explicit edge) and /buttons opposed-power-vol-buttons."""
    cfg = parse_button_spec(spec)
    prod = next((c for c in root.children if c.name == 'product'), None)
    if prod is None:
        raise ValueError('ADT has no /product node')
    btns = next((c for c in root.children if c.name == 'buttons'), None)
    if btns is None:
        raise ValueError('ADT has no /buttons node')
    w, h, scale = cfg['w'], cfg['h'], cfg['scale']
    for prop_name, key in (
        ('side-button-location', 'power'),
        ('volume-up-button-location', 'volup'),
        ('volume-down-button-location', 'voldown'),
    ):
        off, length, edge = cfg[key]
        _set_prop(prod, prop_name, u32(w, h, off, length, scale, edge))
    p_edge = cfg['power'][2]
    same_side = (cfg['volup'][2] == p_edge and cfg['voldown'][2] == p_edge)
    opposed = bool(cfg['opposed_power_vol']) if 'opposed_power_vol' in cfg else (not same_side)
    if 'home_button_type' in cfg:
        _set_prop(btns, 'home-button-type', u32(int(cfg['home_button_type'])))
    _set_prop(btns, 'opposed-power-vol-buttons', u32(1 if opposed else 0))
    return (
        f"buttons {w}x{h}/{scale} "
        f"power=({cfg['power'][0]},{cfg['power'][1]},e{p_edge}) "
        f"volup=({cfg['volup'][0]},{cfg['volup'][1]},e{cfg['volup'][2]}) "
        f"voldown=({cfg['voldown'][0]},{cfg['voldown'][1]},e{cfg['voldown'][2]}) "
        f"opposed={1 if opposed else 0}"
    )


def apply_touchid_label(root, center=0.5, width=0.272):
    """SYS-05: keep the lock screen's "Rest to Open" text on the screen (Touch ID images only).

    SBUIPoseidonIconView (SpringBoardUIServices) places it at MobileGestalt UserIntentPhysicalButtonNormalizedCGRect =
    /product/side-button-location, right-aligned to x = W * (rect.x + length). A right-edge button (x = 1.0) puts it 31 pt
    past the edge of a 375 pt screen; the layout is made for a Touch ID button on the top edge. The power button's press
    animation asks for the location of display 0 first (SBButtonBezelGeometryInfo, MGCopyAnswerForDisplayAtIndex), so
    /product/display0 (as in Apple's V68 tree) keeps the real positions and /product gets a top-edge rect.
    libMobileGestalt counts display nodes by surface-type; every user of the count only asks whether it is > 1.
    """
    import adt
    prod = next((c for c in root.children if c.name == 'product'), None)
    if prod is None or prod.prop('side-button-location') is None:
        raise ValueError('ADT has no /product/side-button-location')
    if any(c.name == 'display0' for c in prod.children):
        return None
    keys = ('side-button-location', 'volume-up-button-location', 'volume-down-button-location')
    side = prod.prop('side-button-location')
    if len(side) != 24:
        raise ValueError('side-button-location is not the 24-byte form')
    hi, stack = 0, [root]
    while stack:
        n = stack.pop()
        v = n.prop('AAPL,phandle')
        hi = max(hi, struct.unpack('<I', v[:4])[0] if v and len(v) >= 4 else 0)
        stack += n.children
    d = adt.Node()
    d.props = [('name', 0, cstr('display0')), ('AAPL,phandle', 0, u32(hi + 1)), ('display-index', 0, u32(0)),
               ('surface-type', 0, u32(0))]
    d.props += [(k, 0, prod.prop(k)) for k in keys if prod.prop(k) is not None]
    prod.children.append(d)
    w, h = struct.unpack('<2I', side[:8])
    scale = struct.unpack('<I', side[16:20])[0]
    length = round(w * width)
    # edge 0 (top): libMobileGestalt computes x = (w - offset - length) / w
    off = round(w - w * center - length / 2)
    _set_prop(prod, 'side-button-location', u32(w, h, off, length, scale, 0))
    return f'/product/display0 = real buttons, /product/side-button-location = top edge {off}+{length} (Rest to Open text)'


_NAMI_BOARD_RESERVED_KEYS = frozenset({
    'name', 'AAPL,phandle', 'codename', 'model', 'soc', 'gpu-model', 'cpu-name', 'wlan-board-data',
    'boot-fish', 'audio-cfg', 'audio-mic-codec', 'battery-profile', 'default-boot-args',
    'display-panel', 'tlmm-pin-tiles', 'geni-clk-override', 'ab-backend',
})


def derive_reserved_memory_carveouts(fdt_source):
    """Derive NamiOS display/modem /reserved-memory carve-outs from a real device FDT (SYS-46).

    Accepts raw FDT bytes, a Path/str to a DTB file, or a parsed tools/fdt.py Node root.
    Returns a dict with any discovered keys:
      - splash_fb / splash_fb_size: base and size of `/reserved-memory/cont_splash_region*`
      - dsi_pkt_mem: top 4 KiB page of `cont_splash_region` (`(end - 0x1000) & ~0xfff`)
      - mdss_carve: display scanout carve-out inside `cont_splash_region` (below `dsi_pkt_mem`)
      - rmtfs_mem: base of `/reserved-memory/rmtfs_mem*` if explicitly present in FDT
    """
    import fdt as _fdt  # local tools/fdt.py

    if isinstance(fdt_source, (str, os.PathLike)):
        root = _fdt.parse(Path(fdt_source).read_bytes())
    elif isinstance(fdt_source, (bytes, bytearray, memoryview)):
        root = _fdt.parse(bytes(fdt_source))
    else:
        root = fdt_source

    out = {}
    rsv = root.child('reserved-memory') if hasattr(root, 'child') else None
    if rsv is None:
        return out

    for ch in rsv.children:
        nm = ch.name.lower()
        lbl = (ch.str('label') or '').lower()
        regs = ch.reg()
        if not regs:
            continue
        base, size = regs[0]
        if base == 0 or size == 0:
            continue
        if nm.startswith('cont_splash_region') or lbl == 'cont_splash_region':
            out['splash_fb'] = base
            out['splash_fb_size'] = size
            if size >= 0x2000:
                dsi_pkt = (base + size - 0x1000) & ~0xfff
                out['dsi_pkt_mem'] = dsi_pkt
                if size >= 0x1800000:
                    carve = (base + 0x1400000) & ~0xfffff
                    if carve < dsi_pkt:
                        out['mdss_carve'] = carve
                elif size >= 0x400000:
                    carve = (base + (size // 2)) & ~0xfffff
                    if base < carve < dsi_pkt:
                        out['mdss_carve'] = carve
        elif nm.startswith('rmtfs_mem') or nm.startswith('rmtfs_region') or lbl == 'rmtfs_mem':
            out.setdefault('rmtfs_mem', base)
    return out

_QCOM_SOC_RX = re.compile(r'^(?:qcom|sm\d|sdm\d|msm\d|apq\d|mdm\d|qcs\d|qcm\d|sc\d)', re.I)


def is_qualcomm_soc(soc):
    """Return True if the board's [device].soc string identifies a Qualcomm SoC."""
    s = str(soc or '').strip()
    if not s:
        return False
    low = s.lower()
    return bool(_QCOM_SOC_RX.match(s) or 'qcom' in low or 'snapdragon' in low)

_AUDIO_PIN_BUS_MAP = {'none': 0, 'lpi': 1, 'apps': 2}
_AUDIO_CFG_MAGIC = 0x4e415531  # "NAU1"

_BATT_PROFILE_MAGIC = 0x4e425031  # "NBP1"
_BATT_PROFILE_VERSION = 1
_BATT_PROFILE_BYTES = 1624
_BATT_OCV_MAX_ROWS = 56
_BATT_TEMP_COLS = 5
_BATT_THERM_MAX = 72
_BATT_CHG_MAX_ROWS = 8
_BATT_CHG_MAX_STEPS = 8


def pack_battery_profile(batt):
    """Pack device.toml [battery] into the 1624-byte struct nami_battery_profile binary blob."""
    ocv_temp = [int(x) for x in batt['ocv_temp_c10']]
    rbat = [int(x) for x in batt['rbat_mohm']]
    soc_pct = [int(x) for x in batt['ocv_soc_pct']]
    ocv_dis = [[int(v) for v in row] for row in batt['ocv_discharge_mv']]
    ocv_chg = [[int(v) for v in row] for row in batt['ocv_charge_mv']]
    therm = [int(x) for x in (batt.get('therm_mv') or [])]
    chg_temp = [int(x) for x in batt['chg_temp_c10']]
    chg_fv = [int(x) for x in batt['chg_fv_mv']]
    chg_cc = [[int(v) for v in row] for row in batt['chg_cc_ma']]

    if len(ocv_temp) != _BATT_TEMP_COLS or len(rbat) != _BATT_TEMP_COLS:
        raise ValueError('[battery] ocv_temp_c10 and rbat_mohm must each have 5 entries')
    ocv_rows = len(soc_pct)
    if not (2 <= ocv_rows <= _BATT_OCV_MAX_ROWS):
        raise ValueError(f'[battery] ocv_soc_pct count {ocv_rows} out of 2..{_BATT_OCV_MAX_ROWS}')
    if len(ocv_dis) != ocv_rows or len(ocv_chg) != ocv_rows:
        raise ValueError('[battery] ocv_discharge_mv / ocv_charge_mv row count mismatch')
    for row in ocv_dis + ocv_chg:
        if len(row) != _BATT_TEMP_COLS:
            raise ValueError('[battery] every OCV row must have 5 temperature columns')
    if len(therm) > _BATT_THERM_MAX:
        raise ValueError(f'[battery] therm_mv count {len(therm)} exceeds {_BATT_THERM_MAX}')
    chg_rows = len(chg_cc)
    chg_steps = len(chg_fv)
    if not (1 <= chg_rows <= _BATT_CHG_MAX_ROWS) or not (1 <= chg_steps <= _BATT_CHG_MAX_STEPS):
        raise ValueError('[battery] chg_cc_ma / chg_fv_mv dimensions out of bounds')
    if len(chg_temp) != chg_rows + 1:
        raise ValueError('[battery] chg_temp_c10 must have chg_rows + 1 entries')
    for row in chg_cc:
        if len(row) != chg_steps:
            raise ValueError('[battery] every chg_cc_ma row must have chg_steps entries')

    buf = bytearray()
    buf += struct.pack(
        '<12I',
        _BATT_PROFILE_MAGIC,
        _BATT_PROFILE_VERSION,
        _BATT_PROFILE_BYTES,
        0,
        int(batt['design_capacity_mah']),
        int(batt['fcc_max_ma']),
        int(batt['fcc_hot_ma']),
        int(batt['fv_max_mv']),
        int(batt.get('vbatt_cutoff_mv', 3300)),
        int(batt.get('fvss_vbatt_mv', 3420)),
        ocv_rows,
        0,
    )
    buf += struct.pack('<5i5i', *ocv_temp, *rbat)
    buf += struct.pack(f'<{_BATT_OCV_MAX_ROWS}B', *(soc_pct + [0] * (_BATT_OCV_MAX_ROWS - ocv_rows)))
    for tbl in (ocv_dis, ocv_chg):
        flat = [v for row in tbl for v in row]
        flat += [0] * (_BATT_OCV_MAX_ROWS * _BATT_TEMP_COLS - len(flat))
        buf += struct.pack(f'<{_BATT_OCV_MAX_ROWS * _BATT_TEMP_COLS}H', *flat)
    buf += struct.pack(
        '<IiiI',
        len(therm),
        int(batt.get('therm_start_c10', -4000)),
        int(batt.get('therm_step_c10', 200)),
        0,
    )
    buf += struct.pack(f'<{_BATT_THERM_MAX}H', *(therm + [0] * (_BATT_THERM_MAX - len(therm))))
    buf += struct.pack(
        '<4I',
        chg_rows,
        chg_steps,
        int(batt.get('chg_fallback_row', min(1, chg_rows - 1))),
        0,
    )
    chg_temp_pad = chg_temp + [0] * (_BATT_CHG_MAX_ROWS + 1 - len(chg_temp))
    buf += struct.pack(f'<{_BATT_CHG_MAX_ROWS + 1}iI', *chg_temp_pad, 0)
    chg_fv_pad = chg_fv + [0] * (_BATT_CHG_MAX_STEPS - chg_steps)
    buf += struct.pack(f'<{_BATT_CHG_MAX_STEPS}H', *chg_fv_pad)
    cc_flat = []
    for r in range(_BATT_CHG_MAX_ROWS):
        row = chg_cc[r] if r < chg_rows else []
        cc_flat.extend(row + [0] * (_BATT_CHG_MAX_STEPS - len(row)))
    buf += struct.pack(f'<{_BATT_CHG_MAX_ROWS * _BATT_CHG_MAX_STEPS}H', *cc_flat)
    assert len(buf) == _BATT_PROFILE_BYTES, f'expected {_BATT_PROFILE_BYTES}, got {len(buf)}'
    return bytes(buf)


def _pack_audio_port(audio, prefix):
    """Pack one AFE RX or TX port descriptor into 25 little-endian u32 words."""
    bus_str = str(audio.get(f'{prefix}_pin_bus', 'none')).strip().lower()
    if bus_str not in _AUDIO_PIN_BUS_MAP:
        raise ValueError(f'[audio].{prefix}_pin_bus must be one of none/lpi/apps, got {bus_str!r}')
    offsets = list(audio.get(f'{prefix}_slot_offsets') or [])
    if len(offsets) > 8:
        raise ValueError(f'[audio].{prefix}_slot_offsets has {len(offsets)} entries (max 8)')
    offsets_padded = [int(x) for x in offsets] + [0xffff] * (8 - len(offsets))
    return [
        int(audio.get(f'{prefix}_port', 0)),
        int(audio.get(f'{prefix}_group', 0)),
        1 if audio.get(f'{prefix}_group_enable', False) else 0,
        int(audio.get(f'{prefix}_group_slot_mask', 0)),
        int(audio.get(f'{prefix}_clk_id', 0)),
        int(audio.get(f'{prefix}_rate', 48000)),
        int(audio.get(f'{prefix}_channels', 0)),
        int(audio.get(f'{prefix}_bits', 0)),
        int(audio.get(f'{prefix}_slots', 0)),
        int(audio.get(f'{prefix}_slot_bits', 32)),
        int(audio.get(f'{prefix}_slot_mask', 0)),
        _AUDIO_PIN_BUS_MAP[bus_str],
        int(audio.get(f'{prefix}_pin_first', 0)),
        int(audio.get(f'{prefix}_pin_count', 0)),
        int(audio.get(f'{prefix}_pin_func', 0)),
        int(audio.get(f'{prefix}_pin_drive', 0)),
        int(audio.get(f'{prefix}_pin_pull', 0)),
    ] + offsets_padded


def _git_show_text(repo_dir, git_sha, rel_path):
    """Read rel_path at git_sha from repo_dir, or return None if unavailable."""
    if not git_sha:
        return None
    r = subprocess.run(
        ['git', '-C', str(repo_dir), 'show', f'{git_sha}:{rel_path}'],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0:
        return None
    return r.stdout


def load_device_toml(repo_dir=None, codename=None, git_sha=None):
    """Load devices/<codename>/device.toml (prefers git_sha if given, else filesystem)."""
    root_dir = Path(repo_dir) if repo_dir is not None else Path(__file__).resolve().parent.parent
    dev_name = (codename or os.environ.get('NAMI_DEVICE') or 'redfin').strip() or 'redfin'
    rel = f'devices/{dev_name}/device.toml'
    if git_sha:
        txt = _git_show_text(root_dir, git_sha, rel)
        if txt is not None:
            return tomllib.loads(txt)
    path = root_dir / rel
    if not path.is_file():
        raise FileNotFoundError(f'missing device pack: {path}')
    with path.open('rb') as f:
        return tomllib.load(f)


_NAMI_BOARD_GEN_REL = 'xnu/src/pexpert/pexpert/arm64/nami_board_gen.h'


def _extract_xmacro_props(header_text, macro_name):
    """Extract ADT property names (2nd arg string literal) from a #define MACRO(X) block."""
    m = re.search(rf'#define\s+{re.escape(macro_name)}\s*\(\s*X\s*\)\s*\\(.*?)(?:\n\s*\n|\Z)', header_text, re.S)
    if not m:
        return []
    body = m.group(1)
    return re.findall(r'X\s*\(\s*[A-Z0-9_]+\s*,\s*"([^"]+)"', body)


def parse_required_board_keys(header_text):
    """Return {'addrs': [...], 'irqs': [...], 'streams': [...]} required by nami_board_gen.h."""
    return {
        'addrs': _extract_xmacro_props(header_text, 'NAMI_PA_LIST'),
        'irqs': _extract_xmacro_props(header_text, 'NAMI_IRQ_LIST'),
        'streams': _extract_xmacro_props(header_text, 'NAMI_STREAM_LIST'),
    }


def load_required_board_keys(repo_dir=None, git_sha=None):
    """Load required /chosen/nami-board property names from the kernel's nami_board_gen.h."""
    root_dir = Path(repo_dir) if repo_dir is not None else Path(__file__).resolve().parent.parent
    txt = _git_show_text(root_dir, git_sha, _NAMI_BOARD_GEN_REL) if git_sha else None
    if txt is None:
        path = root_dir / _NAMI_BOARD_GEN_REL
        if not path.is_file():
            raise FileNotFoundError(f'missing kernel board header: {path}')
        txt = path.read_text(encoding='utf-8')
    keys = parse_required_board_keys(txt)
    if not keys['addrs'] and not keys['irqs'] and not keys['streams']:
        raise ValueError(f'{_NAMI_BOARD_GEN_REL} defines no NAMI_{{PA,IRQ,STREAM}}_LIST keys')
    return keys


def validate_nami_board_node(root, required_keys, fdt_only=False, board_only_addrs=None, device_data=None):
    """Validate that root's /chosen/nami-board has required metadata and valid SoC keys.

    For Qualcomm SoCs (e.g. sm7250/redfin), validates against `required_keys` (derived from
    nami_board_gen.h); when fdt_only=True, only metadata and board_only_addrs are required.
    For non-Qualcomm SoCs (Exynos, Tensor, MediaTek, QEMU virt), validates generic metadata,
    any keys declared in `device_data['soc']` (if given), and the binary layout of every
    board property present — never requiring Qualcomm-only keys.
    Raises ValueError naming every missing or malformed property.
    """
    chosen = next((c for c in root.children if c.name == 'chosen'), None)
    if chosen is None:
        raise ValueError('ADT has no /chosen node')
    board = next((c for c in chosen.children if c.name == 'nami-board'), None)
    if board is None:
        raise ValueError('ADT is missing /chosen/nami-board node')

    soc_raw = board.prop('soc')
    soc_str = soc_raw.rstrip(b'\0').decode('ascii', errors='replace') if soc_raw else ''
    is_qcom = is_qualcomm_soc(soc_str)

    missing = []
    for meta in ('codename', 'model', 'soc'):
        v = board.prop(meta)
        if v is None or len(v.rstrip(b'\0')) == 0:
            missing.append(meta)
    def_args = board.prop('default-boot-args')
    if def_args is None or (is_qcom and len(def_args.rstrip(b'\0')) == 0):
        missing.append('default-boot-args')

    if is_qcom:
        req_addrs = (required_keys or {}).get('addrs') or ()
        if fdt_only:
            keep = set(board_only_addrs or ())
            req_addrs = [k for k in req_addrs if k in keep]
        for k in req_addrs:
            v = board.prop(k)
            if v is None or len(v) != 8 or struct.unpack('<Q', v)[0] == 0:
                missing.append(k)
        if not fdt_only:
            for k in (required_keys or {}).get('irqs') or ():
                v = board.prop(k)
                if v is None or len(v) != 4 or struct.unpack('<I', v)[0] == 0:
                    missing.append(k)
            for k in (required_keys or {}).get('streams') or ():
                v = board.prop(k)
                # 0 is a valid stream ID (e.g. GPU gfx3d_user = [0, 0x401]): check property presence and 8-byte layout only.
                if v is None or len(v) != 8:
                    missing.append(k)
    else:
        if device_data is not None:
            soc_tbl = device_data.get('soc') or {}
            keep = set(board_only_addrs or soc_tbl.get('board_only_addrs') or ())
            decl_addrs = list((soc_tbl.get('addrs') or {}).keys())
            if fdt_only:
                decl_addrs = [k for k in decl_addrs if k in keep]
            for k in decl_addrs:
                v = board.prop(str(k))
                if v is None or len(v) != 8 or struct.unpack('<Q', v)[0] == 0:
                    missing.append(str(k))
            if not fdt_only:
                for k in (soc_tbl.get('irqs') or {}).keys():
                    pk = f'irq-{k}'
                    v = board.prop(pk)
                    if v is None or len(v) != 4 or struct.unpack('<I', v)[0] == 0:
                        missing.append(pk)
                for k in (soc_tbl.get('streams') or {}).keys():
                    pk = f'stream-{k}'
                    v = board.prop(pk)
                    if v is None or len(v) != 8:
                        missing.append(pk)
        # Validate wire layout of every custom non-reserved key present on the board node.
        for k, _, v in board.props:
            if k in _NAMI_BOARD_RESERVED_KEYS:
                continue
            if k.startswith('irq-'):
                if len(v) != 4 or struct.unpack('<I', v)[0] == 0:
                    missing.append(k)
            elif k.startswith('stream-'):
                if len(v) != 8:
                    missing.append(k)
            else:
                if len(v) != 8 or struct.unpack('<Q', v)[0] == 0:
                    missing.append(k)
    if missing:
        raise ValueError(f"/chosen/nami-board missing {len(missing)} required key(s): {', '.join(missing)}")


def _max_phandle(root):
    hi, stack = 0, [root]
    while stack:
        n = stack.pop()
        v = n.prop('AAPL,phandle')
        if v and len(v) >= 4:
            hi = max(hi, struct.unpack('<I', v[:4])[0])
        stack += n.children
    return hi


def build_nami_board_node(device_data, phandle_val, fdt_only=False, fdt_source=None):
    """Build the /chosen/nami-board ADT node from parsed device.toml data.

    When fdt_only=True, omit FDT-discoverable [soc.addrs], [soc.irqs], and [soc.streams],
    keeping only metadata, default-boot-args, and [soc].board_only_addrs.
    When fdt_source is supplied (raw FDT bytes, DTB path, or fdt.Node), auto-derives
    missing `/reserved-memory` carve-outs such as `dsi_pkt_mem` (`cont_splash_region` end - 0x1000).
    """
    dev = device_data.get('device') or {}
    for req in ('codename', 'model', 'soc'):
        if not dev.get(req):
            raise ValueError(f'device.toml [device] missing required key {req!r}')
    boot_defs = (device_data.get('boot') or {}).get('defaults') or {}
    default_args = ' '.join(f'{k}={v}' for k, v in boot_defs.items())
    soc = device_data.get('soc') or {}
    addrs = dict(soc.get('addrs') or {})
    irqs = soc.get('irqs') or {}
    streams = soc.get('streams') or {}
    board_only = set(soc.get('board_only_addrs') or ())

    if fdt_source is not None:
        carve = derive_reserved_memory_carveouts(fdt_source)
        if 'dsi_pkt_mem' in carve and 'dsi_pkt_mem' not in addrs:
            addrs['dsi_pkt_mem'] = carve['dsi_pkt_mem']
            board_only.add('dsi_pkt_mem')

    props = [
        ('AAPL,phandle', u32(phandle_val)),
        ('codename', cstr(str(dev['codename']))),
        ('model', cstr(str(dev['model']))),
        ('soc', cstr(str(dev['soc']))),
    ]
    if dev.get('gpu'):
        props.append(('gpu-model', cstr(str(dev['gpu']))))
    if dev.get('cpu_name'):
        props.append(('cpu-name', cstr(str(dev['cpu_name']))))
    disp = device_data.get('display') or {}
    if disp.get('panel'):
        props.append(('display-panel', cstr(str(disp['panel']).strip())))
    if soc.get('tlmm_pin_tiles'):
        props.append(('tlmm-pin-tiles', cstr(str(soc['tlmm_pin_tiles']).strip())))
    if soc.get('geni_clk_override'):
        props.append(('geni-clk-override', cstr(str(soc['geni_clk_override']).strip())))
    boot_fish = str((device_data.get('boot') or {}).get('fish') or dev['codename']).strip()
    if boot_fish:
        props.append(('boot-fish', cstr(boot_fish)))
    storage = device_data.get('storage') or {}
    ab_backend = str(storage.get('ab_backend') or 'none').strip().lower() or 'none'
    props.append(('ab-backend', cstr(ab_backend)))
    fw = device_data.get('firmware') or {}
    if fw.get('wlan_board_data'):
        props.append(('wlan-board-data', cstr(str(fw['wlan_board_data']))))
    audio = device_data.get('audio') or {}
    if audio:
        words = (
            [_AUDIO_CFG_MAGIC]
            + _pack_audio_port(audio, 'rx')
            + _pack_audio_port(audio, 'tx')
            + [
                int(audio.get('mic_codec_addr', 0)),
                int(audio.get('mic_codec_reset_pin', 0)),
                int(audio.get('mic_codec_ldo_sid', 0)),
                int(audio.get('mic_codec_ldo_periph', 0)),
            ]
        )
        props.append(('audio-cfg', u32(*words)))
        if audio.get('mic_codec'):
            props.append(('audio-mic-codec', cstr(str(audio['mic_codec']))))
    batt = device_data.get('battery') or {}
    if batt:
        props.append(('battery-profile', pack_battery_profile(batt)))
    props.append(('default-boot-args', cstr(default_args)))

    for k, v in addrs.items():
        ks = str(k)
        if fdt_only and ks not in board_only:
            continue
        if not ks.isascii() or len(ks) >= 32:
            raise ValueError(f'[soc.addrs] key {ks!r} must be ASCII and < 32 bytes for ADT')
        if ks in _NAMI_BOARD_RESERVED_KEYS or ks.startswith(('irq-', 'stream-')):
            raise ValueError(f'[soc.addrs] key {ks!r} collides with /chosen/nami-board metadata or prefix')
        props.append((ks, u64(int(v))))

    if not fdt_only:
        for k, v in irqs.items():
            prop = f'irq-{k}'
            if not prop.isascii() or len(prop) >= 32:
                raise ValueError(f'[soc.irqs] prop {prop!r} must be ASCII and < 32 bytes for ADT')
            iv = int(v)
            if iv < 0 or iv > 0xffffffff:
                raise ValueError(f'[soc.irqs].{k} out of uint32 range: {iv}')
            props.append((prop, u32(iv)))

        for k, v in streams.items():
            prop = f'stream-{k}'
            if not prop.isascii() or len(prop) >= 32:
                raise ValueError(f'[soc.streams] prop {prop!r} must be ASCII and < 32 bytes for ADT')
            if not isinstance(v, (list, tuple)) or len(v) != 2:
                raise ValueError(f'[soc.streams].{k} must be [sid, mask], got {v!r}')
            sid, mask = int(v[0]), int(v[1])
            if sid < 0 or sid > 0xffffffff or mask < 0 or mask > 0xffffffff:
                raise ValueError(f'[soc.streams].{k} out of uint32 range: {v!r}')
            props.append((prop, u32(sid, mask)))

    return node('nami-board', props)


def resolve_cpu_cluster_types(device_data, ncpus=None):
    """Resolve per-CPU XNU cluster-type values (0 = SMP, ord('E'), ord('P')) from device.toml.

    Supports either:
      - explicit [device].cpu_clusters = ["E", "E", ..., "M", ..., "P"] (1-, 2-, or 3-cluster;
        for XNU's 2-type E/P Edge scheduler, 'E' -> 'E' and 'M'/'P' -> 'P'; homogeneous lists -> 0), or
      - legacy [device].amp + [device].amp_first_p cutoff (kept 100% backwards-compatible).
    """
    dev = (device_data or {}).get('device') or {}
    count = int(ncpus if ncpus is not None else dev.get('cpus', 8))
    if count <= 0:
        return []
    amp = bool(dev.get('amp', False))
    explicit = dev.get('cpu_clusters')
    if explicit is not None:
        if not isinstance(explicit, (list, tuple)) or len(explicit) != count:
            raise ValueError(
                f'[device].cpu_clusters length ({len(explicit) if isinstance(explicit, (list, tuple)) else type(explicit).__name__}) '
                f'must equal cpus ({count})'
            )
        mapped = []
        for idx, raw in enumerate(explicit):
            tok = str(raw).strip().upper()
            if tok in ('E', 'LITTLE', 'SILVER'):
                mapped.append(ord('E'))
            elif tok in ('M', 'M1', 'M2', 'MID', 'MID1', 'MID2', 'MEDIUM', 'GOLD', 'P', 'BIG', 'PRIME'):
                mapped.append(ord('P'))
            elif tok in ('S', 'SMP', '', '0'):
                mapped.append(0)
            else:
                raise ValueError(f'[device].cpu_clusters[{idx}] invalid cluster label {raw!r}')
        # Single-tier or amp=False collapses cleanly to symmetric SMP (0).
        if not amp or len(set(mapped)) <= 1:
            return [0] * count
        return mapped
    amp_first_p = int(dev.get('amp_first_p', count))
    if not amp or amp_first_p <= 0 or amp_first_p >= count:
        return [0] * count
    return [ord('P') if core >= amp_first_p else ord('E') for core in range(count)]


def apply_cpu_cluster_types(root, device_data):
    """Set /cpus/cpu* cluster-type ('E'/'P' or 0) from device.toml cpu_clusters or amp_first_p.

    Returns the number of CPU nodes updated.
    """
    cpus = next((c for c in root.children if c.name == 'cpus'), None)
    if cpus is None:
        return 0
    cpu_nodes = [
        cpu for cpu in cpus.children
        if cpu.prop('device_type') == b'cpu\0' or cpu.name.startswith('cpu')
    ]
    ctypes = resolve_cpu_cluster_types(device_data, ncpus=len(cpu_nodes))
    updated = 0
    for idx, cpu in enumerate(cpu_nodes):
        cid = cpu.prop('cpu-id')
        reg = cpu.prop('reg')
        if cid is not None and len(cid) >= 4:
            core = struct.unpack('<I', cid[:4])[0]
        elif reg is not None and len(reg) >= 4:
            rval = struct.unpack('<I', reg[:4])[0]
            core = (rval >> 8) if (rval >= 0x100 and (rval & 0xff) == 0) else idx
        else:
            core = idx
        ct = ctypes[core] if 0 <= core < len(ctypes) else ctypes[idx]
        want = u32(ct)
        if cpu.prop('cluster-type') != want:
            _set_prop(cpu, 'cluster-type', want)
            updated += 1
    return updated


def apply_nami_board(root, repo_dir=None, codename=None, device_data=None, git_sha=None, fdt_only=False, fdt_source=None):
    """Idempotently install or update /chosen/nami-board and /cpus cluster-type from device.toml.

    Returns a short summary string if anything was added or updated, or None if already identical.
    """
    chosen = next((c for c in root.children if c.name == 'chosen'), None)
    if chosen is None:
        raise ValueError('ADT has no /chosen node')
    data = device_data if device_data is not None else load_device_toml(
        repo_dir=repo_dir, codename=codename, git_sha=git_sha
    )

    existing_idx = next((i for i, c in enumerate(chosen.children) if c.name == 'nami-board'), None)
    if existing_idx is not None:
        old = chosen.children[existing_idx]
        old_ph = old.prop('AAPL,phandle')
        ph_val = struct.unpack('<I', old_ph[:4])[0] if old_ph and len(old_ph) >= 4 else (_max_phandle(root) + 1)
    else:
        old = None
        ph_val = _max_phandle(root) + 1

    effective_fdt_only = bool(fdt_only or (data.get('soc') or {}).get('fdt_first', False))
    new_node = build_nami_board_node(data, ph_val, fdt_only=effective_fdt_only, fdt_source=fdt_source)
    board_changed = not (old is not None and old.props == new_node.props and old.children == new_node.children)
    if board_changed:
        if existing_idx is not None:
            chosen.children[existing_idx] = new_node
        else:
            chosen.children.append(new_node)

    cpus_updated = apply_cpu_cluster_types(root, data)
    if not board_changed and cpus_updated == 0:
        return None

    parts = []
    dev = data['device']
    if board_changed:
        soc = data.get('soc') or {}
        if fdt_only:
            n_addrs = len(set(soc.get('addrs') or ()) & set(soc.get('board_only_addrs') or ()))
            parts.append(
                f"/chosen/nami-board={dev['codename']} (fdt-only: {n_addrs} board-only addrs, 0 irqs, 0 streams)"
            )
        else:
            n_addrs = len(soc.get('addrs') or {})
            n_irqs = len(soc.get('irqs') or {})
            n_streams = len(soc.get('streams') or {})
            parts.append(
                f"/chosen/nami-board={dev['codename']} ({n_addrs} soc addrs, {n_irqs} irqs, {n_streams} streams)"
            )
    if cpus_updated:
        parts.append(f"/cpus cluster-type updated ({cpus_updated} CPUs)")
    return '; '.join(parts)


def build(seed=None, qemu=False, highmem=False, camera=None, flash=None, backlight=None, gamut=None, mesa=None,
          pixel5_buttons=None, adt_path=None, device=None, device_data=None, haptics=None, qemu_cpus=4):
    """Build an Apple Device Tree for NamiOS.

    When `device` or `device_data` is provided (declarative mode, SYS-18), [ios], [display], [buttons],
    and [features] in device.toml drive persona identity, panel nits/gamut, button geometry, camera ISP,
    flash, haptics, Touch ID mesa, and backlight node automatically; any explicit non-None parameter
    overrides the TOML value.
    When neither `device` nor `device_data` is given (legacy mode), devices/redfin/device.toml supplies
    the curated [ios] persona, display nits, and CPU cluster layout while boolean feature flags default
    to False unless explicitly passed.
    """
    declarative = (device is not None) or (device_data is not None)
    cfg_data = device_data
    if cfg_data is None:
        try:
            cfg_data = load_device_toml(codename=device)
        except FileNotFoundError:
            if declarative:
                raise
            cfg_data = {}

    persona = resolve_ios_persona(cfg_data)
    dev_tbl = cfg_data.get('device') or {}
    disp_tbl = cfg_data.get('display') or {}
    btn_tbl = cfg_data.get('buttons') or {}
    feat_tbl = cfg_data.get('features') or {}

    # Resolve declarative feature flags vs explicit overrides
    if camera is None:
        if declarative:
            cam_rear = bool(feat_tbl.get('camera_rear', False))
            cam_front = bool(feat_tbl.get('camera_front', False))
        else:
            cam_rear = False
            cam_front = False
    else:
        cam_rear = bool(camera)
        cam_front = bool(camera)
    want_camera = cam_rear or cam_front
    want_flash = bool(feat_tbl.get('flash', False)) if (flash is None and declarative) else bool(flash)
    want_backlight = bool(feat_tbl.get('backlight_node', False)) if (backlight is None and declarative) else bool(backlight)
    want_haptics = bool(feat_tbl.get('haptics', True)) if haptics is None else bool(haptics)
    if mesa is None:
        want_mesa = bool(feat_tbl.get('touchid', False)) if declarative else False
    else:
        want_mesa = bool(mesa)
    mesa_type = int(feat_tbl.get('mesa_type', 2))

    # Gamut: explicit True -> 'sRGB', explicit str ('P3'/'sRGB') -> str, else device.toml [display].gamut
    if isinstance(gamut, str) and gamut.strip():
        eff_gamut = gamut.strip()
    elif gamut is True:
        eff_gamut = 'sRGB'
    elif gamut is False:
        eff_gamut = 'P3'
    else:
        eff_gamut = str(disp_tbl.get('gamut', 'P3')).strip() or 'P3'

    mem_tbl = cfg_data.get('memory') or {}
    soc_addrs_tbl = (cfg_data.get('soc') or {}).get('addrs') or {}
    max_nits = int(disp_tbl.get('max_nits', 500))
    fb_pa = int(disp_tbl.get('early_fb_pa', FB))
    fb_size = int(disp_tbl.get('early_fb_size', mem_tbl.get('splash_fb_size', FB_SIZE)))
    fb_w = int(disp_tbl.get('width', FB_W))
    fb_h = int(disp_tbl.get('height', FB_H))
    fb_stride = int(disp_tbl.get('stride', fb_w * 4))

    # Buttons: in declarative mode, [buttons] applies automatically unless explicitly set to False
    if pixel5_buttons is None:
        eff_buttons = button_cfg_from_device(cfg_data) if (declarative and btn_tbl) else False
    elif pixel5_buttons is True:
        eff_buttons = button_cfg_from_device(cfg_data) if btn_tbl else None
    else:
        eff_buttons = pixel5_buttons

    if qemu:
        phys_base, mem_size = QEMU_PHYS_BASE, QEMU_MEM_SIZE
    elif highmem:
        phys_base = int(mem_tbl.get('high_phys_base', HIGH_PHYS_BASE))
        mem_size = int(mem_tbl.get('high_mem_size', HIGH_MEM_SIZE))
    else:
        phys_base = int(mem_tbl.get('phys_base', PHYS_BASE))
        mem_size = int(mem_tbl.get('mem_size', MEM_SIZE))
    is_qcom = (not qemu) and (not declarative or is_qualcomm_soc(dev_tbl.get('soc') or 'sm7250'))
    gicd = QEMU_GICD if qemu else int(soc_addrs_tbl.get('gicd', GICD))
    gicr = QEMU_GICR if qemu else int(soc_addrs_tbl.get('gicr', GICR))
    gic_ver = 3 if qemu else int(dev_tbl.get('gic_version', 3))
    gicr_stride = 0x20000 if qemu else int(dev_tbl.get('gicr_stride', 0x40000 if gic_ver >= 4 else 0x20000))
    gicd_size = GICD_SIZE if qemu else int(dev_tbl.get('gicd_size', GICD_SIZE))
    timebase = QEMU_TIMEBASE if qemu else int(dev_tbl.get('timebase_hz', TIMEBASE))
    seed = seed if seed is not None else os.urandom(256)
    phandle = iter(range(1, 1000))
    ph = lambda: ('AAPL,phandle', u32(next(phandle)))

    chosen_children = [node('memory-map', [ph()]),
        # libimage4 (cryptexd on iOS 27) requires /chosen/manifest-properties.
        node('manifest-properties', [
            ph(),
            ('CHIP', u32(persona['chip_id'])),
            ('BORD', u32(persona['board_id'])),
            ('ECID', u64(SWEET_ECID)),
            ('CPRO', u32(0)),
            ('CSEC', u32(1)),
            ('SDOM', u32(1)),
            ('EPRO', u32(0)),
            ('ESEC', u32(1)),
            ('BNCH', BOOT_MANIFEST_HASH),
        ]),
        # Local boot policy (kern_csr.c): SIP relaxed like `csrutil disable`
        # (lp-sip0: untrusted kexts, unrestricted FS, task_for_pid, kernel
        # debugger, dtrace, nvram), lp-sip1: unauthenticated (unsealed) root.
        # The iOS shared cache is in no trust cache, so dyld can only map it
        # with CSR_ALLOW_UNRESTRICTED_FS (vm_unix.c shared region checks).
        node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))])]
    if qemu:
        # Minimal generic board metadata with zero hardware PAs/IRQs/streams (SYS-24).
        chosen_children.append(node('nami-board', [
            ph(),
            ('codename', cstr('qemu-virt')),
            ('model', cstr('QEMU ARM Virtual Machine')),
            ('soc', cstr('qemu-virt')),
            ('ab-backend', cstr('none')),
            ('default-boot-args', cstr('')),
        ]))

    chosen = node('chosen', [
        ph(),
        ('dram-base', u64(phys_base)),
        ('dram-size', u64(mem_size)),
        ('random-seed', seed),
        ('debug-enabled', u32(1)),
        ('firmware-version', cstr('nami-shim')),
        # iBoot's OS environment name, 32 NULs on a normal boot. IOMFB_bics_daemon
        # calls CFDataGetLength on it before its NULL check (USR-12: SIGSEGV every
        # launch without it), and strncmp(.., length)s it with "darwinos-ramdisk":
        # a zero-length property would match and park the daemon in a 1 s loop.
        ('osenvironment', bytes(32)),
        ('system-firmware-version', cstr('nami-shim')),
        # iBoot's SHA-384 of the boot manifest; /sbin/mount -P 1 exits unless
        # it exists (bind mounts /private/preboot/<hex>/usr/standalone/firmware,
        # tolerating a missing directory). Fixed stand-in value.
        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
        # libimg4 (cryptexd) aborts "failed to get crypto algorithm" without
        # it; real A11+ device trees say sha2-384.
        ('crypto-hash-method', cstr('sha2-384')),
        # MobileGestalt's screen class: display-scale (u32, default 0) comes
        # from /chosen, the pixel size from IOMobileFramebuffer. Scale 0 makes
        # SpringBoard's FBSDisplayMode "infxinf@0x" invalid.
        ('display-scale', u32(persona['display_scale'])),
        # XNU derives IOPlatformUUID (gethostuuid) from these on arm; without
        # them CFPreferences cannot use kCFPreferencesCurrentHost (no ByHost
        # Synthetic ECID (not the phone's); chip-id from curated [ios] profile.
        ('unique-chip-id', struct.pack('<Q', SWEET_ECID)),
        ('chip-id', u32(persona['chip_id'])),
        # Security status as on a dev-fused, undemoted board (tuple 0,0,1,1):
        # MobileGestalt reads these from /chosen, and mobileactivationd's
        # DeviceType then takes its native "Hactivation" branch (state
        # Activated without an activation record; no SEP, no baseband here).
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
        # MobileGestalt's WiFi/Bluetooth/Ethernet addresses: without them each
        # WifiAddress answer waits 5 s for an IONetworkController (sdio, wlan,
        # marconi-wifi) that never comes, and the old-style UniqueDeviceID needs
        # it: installd then takes 5 s per bundle, LaunchServices never finishes
        # registering extensions, and PosterBoard (no poster providers) asserts:
        # black wallpaper. Locally administered addresses, not the phone's.
        ('mac-address-wifi0', bytes([0x02, 0x50, 0x49, 0x58, 0x45, 0x4c])),
        ('mac-address-bluetooth0', bytes([0x02, 0x50, 0x49, 0x58, 0x45, 0x4d])),
        ('mac-address-ethernet0', bytes([0x02, 0x50, 0x49, 0x58, 0x45, 0x4e])),
        # Panic region size (with /pram below): XNU's SavePanicInfo spins forever
        # without one, so panics printed no backtrace.
        ('embedded-panic-log-size', u32(PANIC_LOG_SIZE)),
        # xnu-12377 ml_unsafe_kernel_text_init() asserts if /chosen/kernel-ctrr-to-be-enabled is absent.
        ('kernel-ctrr-to-be-enabled', u32(0)),
    ], chosen_children)

    # SMP / AMP: all cores in physical-core order.
    # The kernel uses __ARM_AMP__ with MAX_CPU_CLUSTERS 2 and reads each CPU's
    # cluster-type ('E' or 'P', or 0 for 1-cluster SMP) from here (populated from
    # devices/<codename>/device.toml cpu_clusters or amp_first_p, or live FDT).
    # Boot-args cpus=N, sweetamp=0, and sweetampp=N can still override at boot.
    ncpus = max(1, int(qemu_cpus)) if qemu else int(dev_tbl.get('cpus', 8))
    gicr_size = max(GICR_SIZE, ncpus * gicr_stride) if qemu else int(dev_tbl.get('gicr_size', max(GICR_SIZE, ncpus * gicr_stride)))
    io_starts = [gicd, gicr] + ([QEMU_PL011] if qemu else [])
    io_ends = [gicd + gicd_size, gicr + gicr_size] + ([QEMU_PL011 + QEMU_PL011_SIZE] if qemu else [])
    if not qemu and soc_addrs_tbl.get('soc_base') is not None:
        soc_base = int(soc_addrs_tbl['soc_base'])
    elif min(io_starts) >= SOC_BASE and max(io_ends) <= 0x100000000:
        soc_base = SOC_BASE
    else:
        soc_base = max(0x1000, min(io_starts) & ~0xfffff)
    arm_io_range_size = max(0x100000000 - soc_base, ((max(io_ends) - soc_base + 0xfffff) & ~0xfffff))

    ctypes = [0] * ncpus if (qemu or not dev_tbl) else resolve_cpu_cluster_types(cfg_data, ncpus=ncpus)
    mpidrs = dev_tbl.get('cpu_mpidrs') if (not qemu and dev_tbl) else None
    if mpidrs is not None and (not isinstance(mpidrs, (list, tuple)) or len(mpidrs) != ncpus):
        raise ValueError(f'[device].cpu_mpidrs length must equal cpus ({ncpus})')
    resolved_mpidrs = [
        core if qemu else (int(mpidrs[core]) if mpidrs is not None else (core << 8))
        for core in range(ncpus)
    ]
    cpu_reg_64 = any(m > 0xffffffff for m in resolved_mpidrs)
    raw_cpu_compat = dev_tbl.get('cpu_compatible') if not qemu else None
    if isinstance(raw_cpu_compat, str) and raw_cpu_compat.strip():
        cpu_compat_list = [raw_cpu_compat.strip(), 'ARM,v8']
    elif isinstance(raw_cpu_compat, (list, tuple)) and raw_cpu_compat:
        cpu_compat_list = [str(x).strip() for x in raw_cpu_compat if str(x).strip()]
        if 'ARM,v8' not in cpu_compat_list:
            cpu_compat_list.append('ARM,v8')
    elif is_qcom or qemu:
        cpu_compat_list = ['qcom,kryo470', 'qcom,kryo485', 'ARM,v8']
    else:
        cpu_compat_list = ['arm,armv8', 'ARM,v8']
    cpu_compat_bytes = b''.join(cstr(s) for s in cpu_compat_list)

    cpu_nodes = []
    for core in range(ncpus):
        ctype = ctypes[core]
        mpidr_val = resolved_mpidrs[core]
        cpu_nodes.append(node(f'cpu{core}', [
            ph(),
            ('device_type', cstr('cpu')),
            ('compatible', cpu_compat_bytes),
            ('reg', u64(mpidr_val) if cpu_reg_64 else u32(mpidr_val)),  # actual MPIDR (Aff3:Aff2:Aff1:Aff0)
            ('cpu-id', u32(core)),   # descriptive: XNU assigns IDs by DT order
            ('cluster-id', u32(0)),  # descriptive; see ml_parse_cpu_topology
            ('cluster-type', u32(ctype)),
            ('die-cluster-id', u32(0)),
            ('cluster-core-id', u32(core)),
            ('l2-cache-id', u32(core)),  # per-core L2 nodes in the live FDT
            ('l3-cache-id', u32(0)),     # shared L3
            ('state', cstr('running' if core == 0 else 'stopped')),
            ('timebase-frequency', u32(timebase)),
            # redfin cpufreq-hw top rows (0962): silver 1804.8, gold 2208, prime 2400 MHz
            ('clock-frequency', u32(2400000000 if core == 7 else 2208000000 if core == 6 else 1804800000)),
            ('bus-frequency', u32(100000000)),
            ('memory-frequency', u32(1866000000)),
            ('peripheral-frequency', u32(timebase)),
            ('fixed-frequency', u32(timebase)),
        ]))
    cpus = node('cpus', [ph(), ('#address-cells', u32(2 if cpu_reg_64 else 1)),
                         ('#size-cells', u32(0))], cpu_nodes)

    vtimer = QEMU_VTIMER_INTID if qemu else int(dev_tbl.get('vtimer_intid', VTIMER_INTID))
    gic_compat = (cstr('arm,gic-v4') + cstr('arm,gic-v3')) if gic_ver >= 4 else cstr('arm,gic-v3')
    gic_props = [
        ph(),
        ('compatible', gic_compat),
        ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(vtimer)),
        ('reg', u64(gicd - soc_base, gicd_size, gicr - soc_base, gicr_size)),
    ]
    if gicr_stride != 0x20000 or gic_ver >= 4 or (not qemu and 'gicr_stride' in dev_tbl):
        gic_props.append(('redistributor-stride', u64(gicr_stride)))
    gic = node('gic', gic_props)
    uart0_ph = next(phandle) if qemu else None
    arm_io_children = [gic]
    if qemu:
        arm_io_children.append(node('uart0', [
            ('AAPL,phandle', u32(uart0_ph)),
            ('compatible', cstr('arm,pl011')),
            ('device_type', cstr('serial')),
            ('reg', u64(QEMU_PL011 - soc_base, QEMU_PL011_SIZE)),
        ]))
    wlan_compat = str(dev_tbl.get('wlan_compatible') or feat_tbl.get('wlan_compatible') or (
        'flame,wcn3990' if (is_qcom or qemu or not declarative) else 'nami,wlan'
    )).strip()
    arm_io_children += [
        # No hardware: watchdogd checks IODeviceTree:/arm-io/wdt for no-pmu and
        # otherwise crashes trying to set the PMU boot stage (customer builds
        # ignore the -wdt_no_pmu boot-arg).
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        # launchd starts wifid only when the device tree has a "wlan" node
        # (com.apple.wifid _LimitLoadToDeviceTree = wlan, marconi-wifi); the
        # kernel's en0 + Apple80211 (bsd/dev/nami/core/flame_wlan.c) answer it (as ios-topaz)
        node('wlan', [
            ph(),
            ('device_type', cstr('wlan')),
            ('compatible', cstr(wlan_compat)),
        ]),
        node('disp0', [
            ph(),
            ('device_type', cstr('display-subsystem')),
            ('compatible', cstr('nami,display') + cstr('sweet,display')),
            ('canvas-width', u32(persona['canvas_width'])),
            ('canvas-height', u32(persona['canvas_height'])),
        ])]
    if want_camera:
        arm_io_children.append(isp_node(ph, rear=cam_rear, front=cam_front))
    if want_mesa:
        arm_io_children.append(mesa_node(ph, mesa_type=mesa_type))

    arm_io = node('arm-io', [
        ph(),
        ('device_type', cstr('nami-io')),
        ('compatible', cstr('nami-io') + cstr('sweet-io') + cstr('arm-io')),
        # Curated SoC generation (e.g. H12 for D421AP); queried by SpringBoard/backboardd via copyDeviceTreeProperty.
        ('soc-generation', cstr(persona['soc_generation'])),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
        ('ranges', u64(0, soc_base, arm_io_range_size)),
    ], arm_io_children)

    fbcon = node('nami-fbcon', [
        ph(),
        ('reg', u64(fb_pa, fb_size)),
        ('width', u32(fb_w)),
        ('height', u32(fb_h)),
        ('stride', u32(fb_stride)),
    ])

    # iBoot's panic region (pe_init.c check_for_panic_log): RAM above XNU's range
    # (which ends at 0x27ec00000 on redfin since 1033) and below the console mirror at 0x27f200000.
    pram_pa = QEMU_PRAM_PA if qemu else int(mem_tbl.get('panic_log_pa', PANIC_LOG_PA))
    pram = node('pram', [ph(), ('reg', struct.pack('<2Q', pram_pa, PANIC_LOG_SIZE))])

    # UFS host node (board-driven compatible; emitted when present or on Qualcomm/legacy boards).
    include_ufs = (not qemu) and (is_qcom or not declarative or ('ufs' in soc_addrs_tbl) or bool(dev_tbl.get('ufs_compatible')))
    ufs_pa = int(soc_addrs_tbl.get('ufs', UFS))
    ufs_compat = str(dev_tbl.get('ufs_compatible') or ('qcom,ufshc' if (is_qcom or not declarative) else 'jedec,ufs-2.0')).strip()
    ufs = node('nami-ufs', [
        ph(),
        ('compatible', cstr(ufs_compat)),
        ('reg', u64(ufs_pa, UFS_SIZE)),
    ])

    # pmap_compute_max_asids requires the node even when no overrides are set.
    # An absent pmap-max-asids property selects XNU's own MAX_ASIDS default.
    # No effaceable storage: keybagd then reads /private/var/keybags/systembag.kb
    # as a plain plist instead of decrypting it with the effaceable key.
    defaults_props = [ph(), ('no-effaceable-storage', u32(1))]
    if uart0_ph is not None:
        defaults_props.append(('serial-device', u32(uart0_ph)))
    defaults = node('defaults', defaults_props)

    # MobileGestalt HomeButtonType = IODeviceTree:/buttons home-button-type
    # (D421AP: 2, no Home button; absent = 0 = Home-button device).
    home_btn_type = int(btn_tbl.get('home_button_type', persona['home_button_type']))
    init_opposed = 0 if (declarative and 'opposed_power_vol' in btn_tbl and not bool(btn_tbl['opposed_power_vol'])) else 1
    buttons = node('buttons', [
        ph(),
        ('button-names', cstr('volup') + cstr('voldown') + cstr('hold')),
        ('home-button-type', u32(home_btn_type)),
        ('opposed-power-vol-buttons', u32(init_opposed)),
    ])

    product_props = d421ap_product(adt_path)
    # Apply persona exclaves and baseband-chipset overrides (e.g. exclaves=0, baseband='mav17').
    if product_props is not None:
        excl_u32 = u32(1 if persona['exclaves'] else 0)
        _over = {
            'exclaves-enabled': excl_u32,
            'has-exclaves': excl_u32,
            'baseband-chipset': cstr(persona['baseband_chipset']),
        }
        product_props = [(k, _over.get(k, v)) for k, v in product_props]
        _keys = {k for k, _ in product_props}
        for _k, _v in _over.items():
            if _k not in _keys:
                product_props.append((_k, _v))
    # Display gamut override (P3 -> sRGB via [display].gamut or --gamut).
    if eff_gamut.lower() != 'p3' and product_props:
        if any(k == 'artwork-display-gamut' for k, _ in product_props):
            product_props = [(k, cstr(eff_gamut) if k == 'artwork-display-gamut' else v) for k, v in product_props]
        else:
            product_props.append(('artwork-display-gamut', cstr(eff_gamut)))
    haptics_props = d421ap_product_child('haptics', adt_path) if want_haptics else None
    product_children = [node('haptics', [ph()] + haptics_props)] if haptics_props else []
    if want_flash or want_camera:
        product_children.append(product_camera_node(ph, want_flash))
    product = [node('product', [ph()] + product_props, product_children)] if product_props else []
    bl_props = d421ap_backlight(max_nits, adt_path) if want_backlight else None
    if bl_props:
        product.append(node('backlight', [ph()] + bl_props))

    # Root identity from curated [ios] persona (compatible[0] = hw.model/hw.target, model = hw.machine/hw.product).
    # 'xiaomi,sweet' / 'google,flame' stay for NamiPlatformExpert matching.
    root_children = [chosen, defaults, cpus, arm_io]
    if not qemu:
        root_children.append(fbcon)
    root_children.append(buttons)
    root_children += product
    root_children += [ufs, pram] if include_ufs else [pram]
    if is_qcom or qemu or not declarative:
        root_compat = (
            cstr(persona['compat_class']) + cstr(persona['product']) + cstr('nami,board')
            + cstr('xiaomi,sweet') + cstr('google,flame') + cstr('qcom,sm8150') + cstr('AppleARM')
        )
    else:
        extra_compat = dev_tbl.get('compatible') or ()
        if isinstance(extra_compat, str):
            extra_compat = (extra_compat,)
        root_compat = (
            cstr(persona['compat_class']) + cstr(persona['product']) + cstr('nami,board')
            + b''.join(cstr(str(x).strip()) for x in extra_compat if str(x).strip())
            + cstr('AppleARM')
        )
    root = node('device-tree', [
        ph(),
        ('compatible', root_compat),
        ('model', cstr(persona['product'])),
        ('target-type', cstr(persona['target_type'])),
        ('target-sub-type', cstr(persona['target_sub_type'])),
        ('manufacturer', cstr('Apple Inc.')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
    ], root_children)
    if eff_buttons is not False and product_props:
        apply_pixel5_buttons(root, eff_buttons if isinstance(eff_buttons, (str, dict)) else None)
    return root


def _cli_tri_flag(argv, pos_flag, neg_flag):
    if neg_flag in argv:
        return False
    if pos_flag in argv:
        return True
    return None


if __name__ == '__main__':
    adt_path = None
    if '--adt' in sys.argv:
        i = sys.argv.index('--adt')
        adt_path = sys.argv[i + 1]
    dev_name = None
    if '--device' in sys.argv:
        i = sys.argv.index('--device')
        dev_name = sys.argv[i + 1]
    gamut_arg = None
    if '--gamut' in sys.argv:
        i = sys.argv.index('--gamut')
        if i + 1 < len(sys.argv) and not sys.argv[i + 1].startswith('-'):
            gamut_arg = sys.argv[i + 1]
        else:
            gamut_arg = True
    btn_spec = None
    if '--no-buttons' in sys.argv:
        btn_spec = False
    elif '--pixel5-buttons' in sys.argv:
        i = sys.argv.index('--pixel5-buttons')
        if i + 1 < len(sys.argv) and not sys.argv[i + 1].startswith('-'):
            btn_spec = sys.argv[i + 1]
        else:
            btn_spec = True
    qemu_cpus = 4
    if '--cpus' in sys.argv:
        i = sys.argv.index('--cpus')
        qemu_cpus = int(sys.argv[i + 1])
    root = build(
        qemu='--qemu' in sys.argv,
        highmem='--highmem' in sys.argv,
        camera=_cli_tri_flag(sys.argv, '--camera', '--no-camera'),
        flash=_cli_tri_flag(sys.argv, '--flash', '--no-flash'),
        backlight=_cli_tri_flag(sys.argv, '--backlight', '--no-backlight'),
        gamut=gamut_arg,
        mesa=_cli_tri_flag(sys.argv, '--mesa', '--no-mesa'),
        haptics=_cli_tri_flag(sys.argv, '--haptics', '--no-haptics'),
        pixel5_buttons=btn_spec,
        adt_path=adt_path,
        device=dev_name,
        qemu_cpus=qemu_cpus,
    )
    if dev_name is not None:
        data = load_device_toml(codename=dev_name)
        soc = data.get('soc') or {}
        fdt_only = bool(soc.get('fdt_first'))
        board_only_addrs = soc.get('board_only_addrs') or ()
        apply_nami_board(root, codename=dev_name, device_data=data, fdt_only=fdt_only)
        validate_nami_board_node(
            root,
            load_required_board_keys(),
            fdt_only=fdt_only,
            board_only_addrs=board_only_addrs,
        )
    blob = adt.serialize(root)
    open(sys.argv[1], 'wb').write(blob)
    if '--dump' in sys.argv:
        adt.dump(adt.parse(blob)[0])
    print(f'{sys.argv[1]}: {len(blob)} bytes', file=sys.stderr)
