#!/usr/bin/env python3
"""Keep the NamiOS kernel layers separable (AGENTS.md "Keep layers separable"; task SYS-12).

  tools/layer-audit.py                 summary table and the counts of each check
  tools/layer-audit.py --check         exit 1 if anything is new since tools/layer-audit.allow
  tools/layer-audit.py --check --source-only    only the check that needs no build (hw)
  tools/layer-audit.py --check --kexts DIR [--kernel K] [--staged|--base REF]
                                       fast kext-only audit: source hw + .kext Mach-O kpi/prelink
                                       + zero qcom->periph imports (refuses base-kernel changes)
  tools/layer-audit.py --is-kext-only [--staged|--base REF]
                                       exit 0 iff changed xnu/src/ files are 100% external kext sources
  tools/layer-audit.py --list KIND     every entry of KIND now in the tree (call, kpi, hw)
  tools/layer-audit.py --prune         drop allow-list entries that are gone (it never adds any)

Three checks:
  call  general code (core/, osfmk/platform/nami, general iokit/Kernel/arm/nami/, Apple's files) uses a symbol of a
        driver in qcom/, periph/, or iokit/Kernel/arm/nami/qcom/
  kpi   a driver in qcom/, periph/, or iokit/Kernel/arm/nami/qcom/ uses an Apple symbol that no config/*.exports file
        offers to kexts (not counted: what XNU's own macros such as SYSCTL_INT and LCK_GRP_DECLARE pull in)
  hw    a hardware address or interrupt number written in a source file instead of devices/<codename>/device.toml

call and kpi read the object files of the newest local xnu build (~/redfin27-build/work/xnu-slot-*, or --slot DIR)
with llvm-nm, so they describe that build. When its nami sources differ from this checkout, they are refused
(exit 2): run `pa27 build xnu` first, or pass --stale-ok to look anyway.

The allow-list holds what was there when the rules were made. It should only shrink. A new entry is a decision: fix
the code, or add the printed line by hand with a "# why".
"""
import argparse
import collections
import concurrent.futures
import fcntl
import fnmatch
import glob
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(REPO, 'xnu/src')
ALLOW = os.path.join(REPO, 'tools/layer-audit.allow')
WORK = os.path.expanduser(os.environ.get('REDFIN27_WORK', '~/redfin27-build/work'))
DEFAULT_NODRIVERS_KERNEL = os.path.join(
    WORK, 'xnu-nodrivers', 'dst', 'System', 'Library', 'Kernels', 'kernel.development.nami'
)
EXTERNAL_KEXT_OPTIONS = ('config_nami_drivers', 'config_nami_corecrypto', 'config_nami_amfi')
LAYERS = {
    'core': 'bsd/dev/nami/core',
    'qcom': 'bsd/dev/nami/qcom',
    'periph': 'bsd/dev/nami/periph',
    'osfmk': 'osfmk/platform/nami',
    'iokit': 'iokit/Kernel/arm/nami',
    'iokit_qcom': 'iokit/Kernel/arm/nami/qcom',
}
DRIVERS = ('qcom', 'periph', 'iokit_qcom')
GENERAL = ('core', 'osfmk', 'iokit', 'ours', 'apple')
TOPS = ('bsd', 'osfmk', 'iokit', 'pexpert', 'libkern', 'security', 'libsa', 'san')
SOURCES = ('.c', '.cpp', '.s')

# Names that say "address" or "interrupt number", and a value that is a plain number.
HW_NAME = re.compile(r'(_PA|_PHYS|_BASE|_MEM|_MEMORY|_INTID)(_[A-Z0-9]+)?$')
HW_DEFINE = re.compile(r'^\s*#\s*define\s+([A-Za-z_]\w*)(?:\(\w+\))?\s+(.*)$')
HW_MAP = re.compile(r'\b(ml_io_map\w*)\s*\(\s*(?:\(\w+\)\s*)?(0x[0-9a-fA-F]+)')
NUMBER = re.compile(r'\b(0x[0-9a-fA-F]+|\d+)[uUlL]*\b')
MIN_ADDRESS = 0x100000      # smaller numbers are offsets inside a block

# Put there by XNU's own macros (SYSCTL_*, LCK_*_DECLARE, TUNABLE, kalloc, IOMallocData) because our drivers are
# compiled as part of the kernel (XNU_KERNEL_PRIVATE). The macros are fine to use: built as a kext they expand to
# exported functions (_IOMallocData_external, _kalloc_data, ...).
FROM_MACROS = {'_sysctl_register_oid_early', '_lck_grp_startup_init', '_lck_attr_startup_init', '_lck_mtx_startup_init',
               '_lck_rw_startup_init', '_lck_spin_startup_init', '_kernel_startup_tunable_init', '_kalloc_ext',
               '_kfree_ext', '_IOMalloc_internal', '___zone_site_register', '_KHEAP_DATA_PRIVATE', '_KHEAP_DEFAULT'}


def die(text, code=2):
    print(f'layer-audit: {text}', file=sys.stderr)
    sys.exit(code)


def find_nm():
    for c in (os.environ.get('LLVM_NM'), shutil.which('llvm-nm'),
              os.path.expanduser('~/.local/share/swiftly/bin/llvm-nm')):
        if c and os.path.exists(c):
            return c
    die('no llvm-nm (set LLVM_NM)')


# ---------------------------------------------------------------------------------- build objects
def pick_slot(arg):
    """The build slot to read: --slot, else the one whose objects are newest."""
    slots = [arg] if arg else glob.glob(os.path.join(WORK, 'xnu-slot-*/'))
    found = []
    for s in slots:
        for o in glob.glob(os.path.join(s, 'build/xnu.obj/*_ARM64_NAMI')):
            probe = glob.glob(os.path.join(o, 'bsd/*/nami_board.o'))
            linked = glob.glob(os.path.join(o, 'kernel.*.nami'))
            if probe and linked:
                found.append((max(map(os.path.getmtime, linked)), s.rstrip('/'), o))
    if not found:
        die('no finished NAMI kernel build found: run `pa27 build xnu` first (or use --source-only)')
    return max(found)[1:]


def lock_slot(slot):
    """Share the slot's build lock, so that a build does not replace the objects while they are read."""
    path = slot + '.lock'
    if not os.path.exists(path):
        return None
    fd = open(path)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except OSError:
        die(f'{slot} is building right now: try again when it is done')
    return fd


def stale_files(slot):
    """nami sources that differ between the build and this checkout."""
    out = []
    for d in LAYERS.values():
        a, b = os.path.join(slot, 'xnu', d), os.path.join(SRC, d)
        names = {n for x in (a, b) if os.path.isdir(x) for n in os.listdir(x)
                 if os.path.isfile(os.path.join(x, n))}
        for n in sorted(names):
            pa, pb = os.path.join(a, n), os.path.join(b, n)
            if not (os.path.isfile(pa) and os.path.isfile(pb)) or open(pa, 'rb').read() != open(pb, 'rb').read():
                out.append(f'{d}/{n}')
    return out


def added_files():
    """(top folder, stem) of every source file we added to Apple's tree: their symbols are ours."""
    r = subprocess.run(['git', '-C', SRC, 'diff', '--no-renames', '--diff-filter=A', '--name-only', '--relative',
                        'xnu-12377.121.6-base', '--', '.'], capture_output=True, text=True)
    if r.returncode:
        die('the tag xnu-12377.121.6-base is missing')
    return {(f.split('/')[0], os.path.splitext(os.path.basename(f))[0])
            for f in r.stdout.split() if f.endswith(SOURCES)}


class Build:
    def __init__(self, objdir):
        nm = find_nm()
        layer_of = {}
        for layer, d in LAYERS.items():
            for f in os.listdir(os.path.join(SRC, d)):
                if f.endswith(SOURCES):
                    layer_of[d.split('/')[0], os.path.splitext(f)[0]] = layer
        added = added_files()
        objs = []
        for top in TOPS:
            for r, _, fs in os.walk(os.path.join(objdir, top)):
                objs += [(top, os.path.splitext(f)[0], os.path.join(r, f)) for f in fs if f.endswith(('.o', '.cpo'))]

        def symbols(batch):
            """Rows of llvm-nm per object; one process reads many objects."""
            p = subprocess.run([nm, '-g', *(o[2] for o in batch)], capture_output=True, text=True)
            rows, cur = {o[2]: [] for o in batch}, batch[0][2]
            for line in p.stdout.splitlines():
                if line.endswith(':') and line[:-1] in rows:
                    cur = line[:-1]
                elif line.strip():
                    rows[cur].append(line.split())
            return [(o, rows[o[2]]) for o in batch]

        self.owner = {}                                     # symbol -> (layer, stem)
        self.uses = collections.defaultdict(set)            # (layer, stem) -> symbols it does not define
        self.apple = set()                                  # symbols that Apple's own files define
        with concurrent.futures.ThreadPoolExecutor(min(8, os.cpu_count() or 4)) as ex:
            batches = [objs[i:i + 50] for i in range(0, len(objs), 50)]
            for (top, stem, _), rows in (x for part in ex.map(symbols, batches) for x in part):
                layer = layer_of.get((top, stem)) or ('ours' if (top, stem) in added else 'apple')
                for t in rows:
                    if len(t) < 2:
                        continue
                    if t[-2] == 'U':
                        self.uses[layer, stem].add(t[-1])
                    elif layer == 'apple':
                        self.apple.add(t[-1])
                    else:
                        self.owner[t[-1]] = (layer, stem)
        self.objects = len(objs)
        seen = {k[0] for k in self.uses}
        if not set(LAYERS) <= seen or 'apple' not in seen:
            die(f'the build in {objdir} is incomplete: no objects for {sorted((set(LAYERS) | {"apple"}) - seen)}')

    def calls(self):
        return {f'call {layer}/{stem} {s} ({self.owner[s][1]})'
                for (layer, stem), used in self.uses.items() if layer in GENERAL
                for s in used if self.owner.get(s, ('',))[0] in DRIVERS}

    def kpi(self, exported):
        return {f'kpi {layer}/{stem} {s}'
                for (layer, stem), used in self.uses.items() if layer in DRIVERS
                for s in used if s in self.apple and s not in self.owner
                and s not in FROM_MACROS and not s.startswith(('_sweet', '_nami')) and not exported(s)}

    def deprecated(self, dep_syms):
        return {f'deprecated {layer}/{stem} {s}'
                for (layer, stem), used in self.uses.items() if layer in DRIVERS
                for s in used if s in dep_syms}

    def table(self):
        t = collections.defaultdict(set)
        for (layer, _), used in self.uses.items():
            for s in used:
                to = self.owner.get(s, ('',))[0]
                if to in LAYERS and to != layer:
                    t[layer, to].add(s)
        return t


def deprecated_v1_symbols(repo_root=None):
    """Return Mach-O symbol names in the `# --- DEPRECATED v1 compat` exports block and `#if NAMI_KPI_ABI_V1_COMPAT`."""
    root = repo_root or REPO
    syms = set()
    exp_path = os.path.join(root, 'tools', 'nami-core.exports')
    if os.path.isfile(exp_path):
        in_dep = False
        for ln in open(exp_path, encoding='utf-8', errors='replace'):
            if ln.strip().startswith('# --- DEPRECATED v1 compat'):
                in_dep = True
                continue
            if in_dep:
                s = ln.split('#', 1)[0].strip()
                if s:
                    syms.add(s)
    kpi_h = os.path.join(root, 'xnu', 'src', 'bsd', 'dev', 'nami', 'core', 'nami_kpi.h')
    if os.path.isfile(kpi_h):
        raw = strip_comments(open(kpi_h, encoding='utf-8', errors='replace').read())
        for m in re.finditer(
            r'NAMI_KPI_DEPRECATED\s*\(\s*"[^"]*"\s*\)\s*[A-Za-z_][A-Za-z0-9_\s\*]*?\b([a-zA-Z_][a-zA-Z0-9_]*)\s*\(',
            raw,
            flags=re.S,
        ):
            syms.add('_' + m.group(1))
    return syms


def exports():
    """A test for 'Apple exports this to kexts', from the arm64 lists in config/*.exports."""
    names, globs = set(), []
    for f in glob.glob(os.path.join(SRC, 'config/*.exports')):
        if re.search(r'\.x86_64|^Unused|^Kasan|^Kcov', os.path.basename(f)):
            continue
        for line in open(f):
            for n in line.split('#')[0].split(':'):
                n = n.strip()
                if '*' in n:
                    globs.append(n)
                elif n:
                    names.add(n)
    if len(names) < 1000:
        die('config/*.exports not found or empty')
    return lambda s: s in names or any(fnmatch.fnmatchcase(s, g) for g in globs)


# ---------------------------------------------------------------------------------- source text
def strip_comments(text):
    keep_lines = lambda m: '\n' * m.group(0).count('\n') or ' '
    return re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', keep_lines, text, flags=re.S))


def hw_in(text):
    """Names of the hardware constants in one source text (also used by the tests)."""
    out = set()
    for line in strip_comments(text).splitlines():
        m = HW_DEFINE.match(line)
        if m and HW_NAME.search(m.group(1)):
            values = [int(n, 0) if n.startswith('0x') else int(n) for n in NUMBER.findall(m.group(2))]
            intid = '_INTID' in m.group(1)
            if any(v >= (32 if intid else MIN_ADDRESS) for v in values):
                out.add(m.group(1))
        for fn, value in HW_MAP.findall(line):
            if int(value, 16) >= MIN_ADDRESS:
                out.add(f'{fn}({value.lower()})')
    return out


def hw():
    return {f'hw {layer}/{f} {name}' for layer, d in LAYERS.items()
            for f in sorted(os.listdir(os.path.join(SRC, d))) if f.endswith(SOURCES + ('.h',))
            for name in hw_in(open(os.path.join(SRC, d, f), errors='replace').read())}


# ---------------------------------------------------------------------------------- kext-only audit (SYS-39)
def _load_nami_kext_link():
    path = os.path.join(REPO, 'tools', 'nami-kext-link.py')
    spec = importlib.util.spec_from_file_location('nami_kext_link_audit', path)
    if not spec or not spec.loader:
        die(f'cannot load {path}')
    mod = importlib.util.module_from_spec(spec)
    sys.modules['nami_kext_link_audit'] = mod
    spec.loader.exec_module(mod)
    return mod


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def external_kext_sources(repo_root=None):
    """Return all repo-relative xnu/src/... paths tagged config_nami_{drivers,corecrypto,amfi}."""
    root = repo_root or REPO
    opts = set(EXTERNAL_KEXT_OPTIONS)
    out = set()
    for rel_conf in (
        'xnu/src/bsd/conf/files',
        'xnu/src/iokit/conf/files.arm64',
        'xnu/src/libkern/conf/files',
    ):
        p = os.path.join(root, rel_conf)
        if not os.path.isfile(p):
            continue
        with open(p, encoding='utf-8', errors='replace') as fh:
            for line in fh:
                s = line.strip()
                if not s or s.startswith('#'):
                    continue
                toks = s.split()
                if any(o in opts for o in toks[1:]):
                    out.add(f'xnu/src/{toks[0]}')
    return out


def changed_files_from_git(*, staged=False, base_ref=None, repo_root=None):
    """Return list of changed repo-relative paths from staged index or `base_ref...HEAD`."""
    root = repo_root or REPO
    if staged:
        cmd = ['git', '-C', root, 'diff', '--cached', '--name-only']
    elif base_ref:
        cmd = ['git', '-C', root, 'diff', '--name-only', f'{base_ref}...HEAD']
    else:
        return None
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        die(f'git diff failed: {(r.stderr or r.stdout).strip()}')
    return [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]


def classify_xnu_changes(changed_paths, ext_sources):
    """Split changed `xnu/src/` paths into `(base_kernel_files, external_kext_files)`."""
    base_files, kext_files = [], []
    for p in sorted(set(changed_paths or [])):
        if not p.startswith('xnu/src/'):
            continue
        if p in ext_sources:
            kext_files.append(p)
        else:
            base_files.append(p)
    return base_files, kext_files


def _classify_kext_layer(name, sources):
    for s in sources or ():
        if '/qcom/' in s:
            return 'qcom'
        if '/periph/' in s:
            return 'periph'
    if name.startswith('Qcom'):
        return 'qcom'
    if name in ('NamiCoreCrypto', 'NamiAMFI'):
        return 'base'
    if name.startswith('Nami'):
        return 'periph'
    return 'other'


def audit_kexts_dir(
    kexts_dir,
    *,
    kernel_path=None,
    changed_files=None,
    stale_ok=False,
    repo_root=None,
    exports_dir=None,
):
    """Audit compiled `.kext` Mach-Os in `kexts_dir` for KPI compliance, prelink, and zero qcom->periph imports."""
    root = repo_root or REPO
    exp_dir = exports_dir or os.path.join(root, 'xnu', 'src', 'config')
    nkl = _load_nami_kext_link()

    if not os.path.isdir(kexts_dir):
        die(f'--kexts directory not found: {kexts_dir}')

    if changed_files is not None:
        ext_sources = external_kext_sources(root)
        base_files, kext_files = classify_xnu_changes(changed_files, ext_sources)
        if base_files:
            shown = ', '.join(base_files[:4])
            die(
                f'--kexts cannot audit base-kernel changes ({len(base_files)} file(s): {shown}): '
                'run full `python3 tools/layer-audit.py --check` after `pa27 build xnu`',
                code=2,
            )
    else:
        kext_files = []

    try:
        kext_paths = nkl.collect_kext_paths(kext_dirs=[kexts_dir])
    except nkl.KextLinkError as exc:
        die(str(exc), code=2)
    if not kext_paths:
        die(f'no *.kext files found in {kexts_dir}', code=2)

    manifest = None
    manifest_sources_by_name = {}
    covered_sources = set()
    mpath = os.path.join(kexts_dir, 'kexts-manifest.json')
    if os.path.isfile(mpath):
        try:
            with open(mpath, encoding='utf-8') as fh:
                manifest = json.load(fh)
        except (OSError, ValueError) as exc:
            die(f'unreadable {mpath}: {exc}', code=2)
        entries = manifest.get('kext_entries') if isinstance(manifest, dict) else None
        if isinstance(entries, list):
            by_fname = {e.get('filename'): e for e in entries if isinstance(e, dict) and e.get('filename')}
            for kp in kext_paths:
                fname = os.path.basename(kp)
                ent = by_fname.get(fname)
                if ent is None:
                    continue
                want_sha = ent.get('sha256')
                if isinstance(want_sha, str) and len(want_sha) == 64:
                    got_sha = _sha256_file(kp)
                    if got_sha != want_sha:
                        die(f'{kp}: sha256 {got_sha} != {want_sha} in {mpath} (rebuild kexts)', code=2)
                srcs = [s for s in (ent.get('sources') or []) if isinstance(s, str)]
                if ent.get('name'):
                    manifest_sources_by_name[ent['name']] = srcs
                covered_sources.update(srcs)
                if not stale_ok and srcs:
                    kmtime = os.path.getmtime(kp)
                    stale_srcs = []
                    for rel in srcs:
                        sp = os.path.join(root, rel)
                        if os.path.isfile(sp) and os.path.getmtime(sp) > kmtime + 1e-6:
                            stale_srcs.append(rel)
                    if stale_srcs:
                        die(
                            f'{kp} is older than modified source(s) ({", ".join(stale_srcs[:3])}): '
                            'rebuild kexts or pass --stale-ok',
                            code=2,
                        )

    if kext_files and covered_sources:
        missing = [f for f in kext_files if f not in covered_sources]
        if missing:
            die(
                f'changed kext source(s) not covered by any .kext in {kexts_dir}: {", ".join(missing[:4])} '
                '(rebuild kexts)',
                code=2,
            )

    parsed = []
    for kp in kext_paths:
        try:
            parsed.append(nkl.parse_kext(kp))
        except nkl.KextLinkError as exc:
            die(f'failed to parse {kp}: {exc}', code=2)

    # Collect peer external definitions and periph-only external definitions directly from Mach-O symtabs.
    peer_defs = set()
    periph_defs = {}
    layers_by_name = {}
    for k in parsed:
        layer = _classify_kext_layer(k.meta_name, manifest_sources_by_name.get(k.meta_name))
        layers_by_name[k.meta_name] = layer
        for sym in k.symbols:
            if not (sym.is_ext and sym.name):
                continue
            if sym.is_defined or sym.is_common:
                peer_defs.add(sym.name)
                if layer == 'periph':
                    periph_defs[sym.name] = k.meta_name

    # 1. Zero qcom -> periph direct cross-imports
    call_entries = set()
    for k in parsed:
        if layers_by_name[k.meta_name] != 'qcom':
            continue
        for sym in k.symbols:
            if sym.is_undef and sym.name and sym.name in periph_defs:
                call_entries.add(f'call qcom/{k.meta_name} {sym.name} ({periph_defs[sym.name]})')

    # 2. Strict KPI allowlist check on all non-peer undefined symbols
    try:
        allow_fn = nkl.load_kpi_allowlist(exports_dir=exp_dir)
    except nkl.KextLinkError as exc:
        die(str(exc), code=2)
    kpi_entries = set()
    dep_entries = set()
    dep_syms = deprecated_v1_symbols(root)
    for k in parsed:
        layer = layers_by_name[k.meta_name]
        for sym in k.symbols:
            if sym.is_undef and sym.name and sym.name not in peer_defs:
                if not allow_fn(sym.name):
                    kpi_entries.add(f'kpi {layer}/{k.meta_name} {sym.name}')
                if sym.name in dep_syms:
                    dep_entries.add(f'deprecated {layer}/{k.meta_name} {sym.name}')

    # 3. Full nami-kext-link.py prelink verification when a NAMI_NO_DRIVERS=1 kernel is available
    kpath = kernel_path
    if kpath:
        kpath = os.path.expanduser(kpath)
        if not os.path.isfile(kpath):
            die(f'--kernel not found: {kpath}', code=2)
    else:
        cand = manifest.get('kernel_verified') if isinstance(manifest, dict) else None
        if isinstance(cand, str) and os.path.isfile(cand):
            kpath = cand
        elif os.path.isfile(DEFAULT_NODRIVERS_KERNEL):
            kpath = DEFAULT_NODRIVERS_KERNEL

    prelink_info = None
    prelink_error = None
    if kpath is not None:
        try:
            _, prelink_info = nkl.prelink_kexts(
                kpath,
                kext_paths,
                base_va=0xFFFFFE0008000000,
                exports_dir=exp_dir,
            )
        except nkl.KextLinkError as exc:
            prelink_error = str(exc)

    return {
        'call': call_entries,
        'kpi': kpi_entries,
        'deprecated': dep_entries,
        'kext_count': len(parsed),
        'kernel_checked': kpath,
        'prelink_info': prelink_info,
        'prelink_error': prelink_error,
    }


# ---------------------------------------------------------------------------------- allow-list
def key(entry):
    return ' '.join(entry.split('#')[0].split()[:3])


def read_allow():
    if not os.path.exists(ALLOW):
        return {}
    return {key(x): x.rstrip('\n') for x in open(ALLOW) if x.strip() and not x.startswith('#')}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--source-only', action='store_true')
    ap.add_argument('--kexts', metavar='DIR', help='audit compiled .kext Mach-Os in DIR instead of monolithic xnu-slot-*')
    ap.add_argument('--kernel', metavar='PATH', help='NAMI_NO_DRIVERS=1 base kernel for --kexts prelink validation')
    ap.add_argument('--staged', action='store_true', help='check staged git changes for kext-only scope')
    ap.add_argument('--base', metavar='REF', help='check git diff REF...HEAD for kext-only scope')
    ap.add_argument('--is-kext-only', action='store_true', help='exit 0 iff changed xnu/src/ files are 100%% external kext sources')
    ap.add_argument('--stale-ok', action='store_true')
    ap.add_argument('--list', choices=('call', 'kpi', 'hw', 'deprecated'))
    ap.add_argument('--prune', action='store_true')
    ap.add_argument('--slot', help='build slot directory (default: the newest finished NAMI build)')
    a = ap.parse_args()

    if a.staged and a.base:
        die('use either --staged or --base, not both')
    if a.source_only and a.kexts:
        die('use either --source-only or --kexts, not both')

    if a.is_kext_only:
        if not (a.staged or a.base):
            die('--is-kext-only requires --staged or --base REF')
        changed = changed_files_from_git(staged=a.staged, base_ref=a.base)
        base_files, kext_files = classify_xnu_changes(changed, external_kext_sources())
        if kext_files and not base_files:
            print(f'layer-audit: kext-only ({len(kext_files)} kext source(s), 0 base-kernel files)')
            return 0
        if base_files:
            print(f'layer-audit: includes base-kernel change(s) ({len(base_files)} base, {len(kext_files)} kext)')
        else:
            print('layer-audit: no xnu/src/ changes')
        return 1

    now, build, kext_res = {'hw': hw()}, None, None
    if a.kexts:
        changed = changed_files_from_git(staged=a.staged, base_ref=a.base) if (a.staged or a.base) else None
        kext_res = audit_kexts_dir(
            os.path.expanduser(a.kexts),
            kernel_path=a.kernel,
            changed_files=changed,
            stale_ok=a.stale_ok,
        )
        now['call'] = kext_res['call']
        now['kpi'] = kext_res['kpi']
        now['deprecated'] = kext_res['deprecated']
    elif not a.source_only:
        slot, objdir = pick_slot(a.slot)
        lock = lock_slot(slot)
        stale = stale_files(slot)
        if stale:
            text = f'the build in {slot} has other sources than this checkout ({len(stale)} files, e.g. {stale[0]})'
            if not a.stale_ok or a.prune:
                die(text + ': run `pa27 build xnu`, or use --source-only')
            print('layer-audit: WARNING: ' + text)
        build = Build(objdir)
        if lock:
            lock.close()
        now['call'], now['kpi'] = build.calls(), build.kpi(exports())
        now['deprecated'] = build.deprecated(deprecated_v1_symbols())

    if a.list:
        if a.list not in now:
            die(f'{a.list} needs a build: leave out --source-only')
        print('\n'.join(sorted(now[a.list])))
        return 0

    allow = read_allow()
    if build and not a.check:
        t, cols = build.table(), list(LAYERS)
        print(f'{build.objects} objects in {objdir}\nsymbols used across layers:')
        print('  from \\ to  ' + ''.join(f'{c:>11}' for c in cols))
        for r in [*cols, 'apple']:
            print(f'  {r:<10}  ' + ''.join(f'{"-" if r == c else len(t[r, c]):>11}' for c in cols))
    new = []
    for kind, entries in sorted(now.items()):
        fresh = sorted(e for e in entries if key(e) not in allow)
        gone = [k for k in allow if k.startswith(kind + ' ') and k not in {key(e) for e in entries}]
        names = {key(e).split()[2] for e in entries}
        print(f'{kind:<5} {len(entries)} uses of {len(names)} names; {len(fresh)} new, {len(gone)} gone from the allow-list')
        new += fresh
        if a.prune and gone:
            keep = [x for x in open(ALLOW) if x.startswith('#') or not x.strip() or key(x) not in gone]
            open(ALLOW, 'w').writelines(keep)
    if kext_res is not None:
        if kext_res['prelink_info'] is not None:
            print(
                f"kexts {kext_res['kext_count']} Mach-O(s) prelink-verified against "
                f"{os.path.basename(kext_res['kernel_checked'])}"
            )
        elif kext_res['prelink_error'] is not None:
            print(f"\nkext-prelink error: {kext_res['prelink_error']}")
        else:
            print(f"kexts {kext_res['kext_count']} Mach-O(s) checked (no NAMI_NO_DRIVERS kernel found for prelink)")
    if new:
        print('\nnew (AGENTS.md "Keep layers separable"):')
        print('\n'.join('  ' + e for e in new))
        print('\ncall: let the driver register a callback in core/. kpi: use an exported function, or go through nami_kpi in\n'
              'core/. hw: put it in devices/<codename>/device.toml. If it must stay, add the line to\n'
              'tools/layer-audit.allow with a "# why".')
        return 1 if a.check else 0
    if kext_res is not None and kext_res['prelink_error'] is not None:
        return 1 if a.check else 0
    print('layer-audit: ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
